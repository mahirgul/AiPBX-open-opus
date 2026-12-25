/*
 * Asterisk -- An open source telephony toolkit.
 *
 * Copyright (C) 2014, Lorenzo Miniero
 *
 * Lorenzo Miniero <lorenzo@meetecho.com>
 *
 * See http://www.asterisk.org for more information about
 * the Asterisk project. Please do not directly contact
 * any of the maintainers of this project for assistance;
 * the project provides a web site, mailing lists and IRC
 * channels for your use.
 *
 * This program is free software, distributed under the terms of
 * the GNU General Public License Version 2. See the LICENSE file
 * at the top of the source tree.
 */

/*! \file
 *
 * \brief Translate between signed linear and Opus (Open Codec)
 *
 * \author Lorenzo Miniero <lorenzo@meetecho.com>
 *
 * \note This work was motivated by Mozilla
 *
 * \ingroup codecs
 *
 * \extref http://www.opus-codec.org/docs/html_api-1.1.0/
 *
 */

/*** MODULEINFO
	 <depend>opus</depend>
	 <conflict>codec_opus</conflict>
	 <defaultenabled>yes</defaultenabled>
***/

#include "asterisk.h"

#if defined(ASTERISK_REGISTER_FILE)
ASTERISK_REGISTER_FILE()
#elif defined(ASTERISK_FILE_VERSION)
ASTERISK_FILE_VERSION(__FILE__, "$Revision: $")
#endif

#include "asterisk/astobj2.h"           /* for ao2_ref */
#include "asterisk/cli.h"               /* for ast_cli_entry, ast_cli, etc */
#include "asterisk/codec.h"             /* for ast_codec_get */
#include "asterisk/format.h"            /* for ast_format_get_attribute_data */
#include "asterisk/frame.h"             /* for ast_frame, etc */
#include "asterisk/linkedlists.h"       /* for AST_LIST_NEXT, etc */
#include "asterisk/lock.h"              /* for ast_atomic_fetchadd_int */
#include "asterisk/logger.h"            /* for ast_log, LOG_ERROR, etc */
#include "asterisk/module.h"
#include "asterisk/translate.h"         /* for ast_trans_pvt, etc */
#include "asterisk/utils.h"             /* for ARRAY_LEN */

#include <inttypes.h>
#include <opus/opus.h>

#include "asterisk/opus.h"              /* for CODEC_OPUS_DEFAULT_* */

#define	BUFFER_SAMPLES	5760
#define	MAX_CHANNELS	2
#define	OPUS_SAMPLES	960
#define	MAX_PLC_RUN	50	/* conceal at most 50 lost frames in a row */
#define	FEC_LOSS_PERC	10	/* libopus emits no FEC at all while this is 0 */

/* Sample frame data */
#include "asterisk/slin.h"
#include "ex_opus.h"

static struct codec_usage {
	uint64_t encoder_id;
	uint64_t decoder_id;
	int encoders;
	int decoders;
	int translators; /* includes decoders still waiting for their first packet */
} usage;

/*
 * Stores the function pointer 'sample_count' of the cached ast_codec
 * before this module was loaded. Allows to restore this previous
 * function pointer, when this module in unloaded.
 */
static struct ast_codec *opus_codec; /* codec of the cached format */
static int (*opus_samples_previous)(struct ast_frame *frame);

/* Private structures */
struct opus_coder_pvt {
	void *opus;	/* May be encoder or decoder */
	int sampling_rate;
	int multiplier;
	uint64_t id;
	int16_t buf[BUFFER_SAMPLES];
	int framesize;
	int inited;
	int channels;
	int decode_fec_incoming;
	int previous_lost;
	int lost_run;
};

static int opus_attr_int(const struct ast_format *format, const char *name, int fallback)
{
	const int *val;

	if (!format) {
		return fallback;
	}
	val = ast_format_attribute_get(format, name);
	return val ? *val : fallback;
}

/* Helper methods */
static int opus_encoder_construct(struct ast_trans_pvt *pvt, int sampling_rate)
{
	struct opus_coder_pvt *opvt = pvt->pvt;
	const struct ast_format *fmt = pvt->explicit_dst;
	const opus_int32 bitrate = opus_attr_int(fmt, CODEC_OPUS_ATTR_MAX_AVERAGE_BITRATE, CODEC_OPUS_DEFAULT_BITRATE);
	const int raw_playrate   = opus_attr_int(fmt, CODEC_OPUS_ATTR_MAX_PLAYBACK_RATE, CODEC_OPUS_DEFAULT_MAX_PLAYBACK_RATE);
	const int maxplayrate    = raw_playrate > 0 ? raw_playrate : CODEC_OPUS_DEFAULT_MAX_PLAYBACK_RATE;
	/* Asterisk slin frames are always single-channel (mono). Creating a 2-channel
	 * encoder when remote SDP offers stereo=1 reads past opvt->buf and halves pitch/speed. */
	const int channels       = 1;
	const opus_int32 vbr     = opus_attr_int(fmt, CODEC_OPUS_ATTR_CBR, CODEC_OPUS_DEFAULT_CBR) > 0 ? 0 : 1;
	const opus_int32 fec     = opus_attr_int(fmt, CODEC_OPUS_ATTR_FEC, CODEC_OPUS_DEFAULT_FEC) > 0 ? 1 : 0;
	const opus_int32 dtx     = opus_attr_int(fmt, CODEC_OPUS_ATTR_DTX, CODEC_OPUS_DEFAULT_DTX) > 0 ? 1 : 0;
	const int application    = OPUS_APPLICATION_VOIP;
	int status = 0;

	opvt->opus = opus_encoder_create(sampling_rate, channels, application, &status);

	if (status != OPUS_OK || !opvt->opus) {
		ast_log(LOG_ERROR, "Error creating the Opus encoder: %s\n", opus_strerror(status));
		opvt->opus = NULL;
		return -1;
	}

	if (sampling_rate <= 8000 || maxplayrate <= 8000) {
		status = opus_encoder_ctl(opvt->opus, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_NARROWBAND));
	} else if (sampling_rate <= 12000 || maxplayrate <= 12000) {
		status = opus_encoder_ctl(opvt->opus, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_MEDIUMBAND));
	} else if (sampling_rate <= 16000 || maxplayrate <= 16000) {
		status = opus_encoder_ctl(opvt->opus, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_WIDEBAND));
	} else if (sampling_rate <= 24000 || maxplayrate <= 24000) {
		status = opus_encoder_ctl(opvt->opus, OPUS_SET_MAX_BANDWIDTH(OPUS_BANDWIDTH_SUPERWIDEBAND));
	} /* else we use the default: OPUS_BANDWIDTH_FULLBAND */
	if (status != OPUS_OK) {
		ast_log(LOG_WARNING, "Failed to set Opus encoder max bandwidth: %s\n", opus_strerror(status));
	}

	if (bitrate >= 500 && bitrate <= 512000) {
		status = opus_encoder_ctl(opvt->opus, OPUS_SET_BITRATE(bitrate));
		if (status != OPUS_OK) {
			ast_log(LOG_WARNING, "Failed to set Opus encoder bitrate (%d): %s\n", (int) bitrate, opus_strerror(status));
		}
	} /* else we use the default: OPUS_AUTO */
	status = opus_encoder_ctl(opvt->opus, OPUS_SET_VBR(vbr));
	if (status != OPUS_OK) {
		ast_log(LOG_WARNING, "Failed to set Opus encoder VBR (%d): %s\n", (int) vbr, opus_strerror(status));
	}
	status = opus_encoder_ctl(opvt->opus, OPUS_SET_INBAND_FEC(fec));
	if (status != OPUS_OK) {
		ast_log(LOG_WARNING, "Failed to set Opus encoder FEC (%d): %s\n", (int) fec, opus_strerror(status));
	}
	if (fec) {
		status = opus_encoder_ctl(opvt->opus, OPUS_SET_PACKET_LOSS_PERC(FEC_LOSS_PERC));
		if (status != OPUS_OK) {
			ast_log(LOG_WARNING, "Failed to set Opus encoder expected loss: %s\n", opus_strerror(status));
		}
	}
	status = opus_encoder_ctl(opvt->opus, OPUS_SET_DTX(dtx));
	if (status != OPUS_OK) {
		ast_log(LOG_WARNING, "Failed to set Opus encoder DTX (%d): %s\n", (int) dtx, opus_strerror(status));
	}

	opvt->sampling_rate = sampling_rate;
	opvt->multiplier = 48000 / sampling_rate;
	opvt->framesize = sampling_rate / 50;
	opvt->id = __atomic_fetch_add(&usage.encoder_id, 1, __ATOMIC_RELAXED) + 1;

	ast_atomic_fetchadd_int(&usage.encoders, +1);

	ast_debug(3, "Created encoder #%" PRIu64 " (%d -> opus)\n", opvt->id, sampling_rate);

	return 0;
}

static int opus_decoder_construct(struct ast_trans_pvt *pvt, struct ast_frame *f)
{
	struct opus_coder_pvt *opvt = pvt->pvt;
	/* struct opus_attr *attr = ast_format_get_attribute_data(f->subclass.format); */
	int error = 0;

	(void) f;

	opvt->sampling_rate = pvt->t->dst_codec.sample_rate;
	opvt->multiplier = 48000 / opvt->sampling_rate;
	opvt->channels = /* attr ? attr->spropstereo + 1 :*/ 1; /* FIXME */

	opvt->opus = opus_decoder_create(opvt->sampling_rate, opvt->channels, &error);

	if (error != OPUS_OK || !opvt->opus) {
		ast_log(LOG_ERROR, "Error creating the Opus decoder: %s\n", opus_strerror(error));
		opvt->opus = NULL;
		return -1;
	}

	opvt->id = __atomic_fetch_add(&usage.decoder_id, 1, __ATOMIC_RELAXED) + 1;

	ast_atomic_fetchadd_int(&usage.decoders, +1);

	ast_debug(3, "Created decoder #%" PRIu64 " (opus -> %d)\n", opvt->id, opvt->sampling_rate);

	return 0;
}

/* Translator callbacks */
static int lintoopus_new(struct ast_trans_pvt *pvt)
{
	__atomic_fetch_add(&usage.translators, 1, __ATOMIC_SEQ_CST);
	if (opus_encoder_construct(pvt, pvt->t->src_codec.sample_rate)) {
		__atomic_fetch_sub(&usage.translators, 1, __ATOMIC_SEQ_CST);
		return -1;
	}

	return 0;
}

static int opustolin_new(struct ast_trans_pvt *pvt)
{
	struct opus_coder_pvt *opvt = pvt->pvt;

	opvt->previous_lost = 0; /* we are new and have not lost anything */
	opvt->lost_run = 0;
	opvt->inited = 0; /* we do not know the "sprop" values, yet */
	__atomic_fetch_add(&usage.translators, 1, __ATOMIC_SEQ_CST);

	return 0;
}

static int lintoopus_framein(struct ast_trans_pvt *pvt, struct ast_frame *f)
{
	struct opus_coder_pvt *opvt;

	if (!pvt || !pvt->pvt || !f) {
		return -1;
	}
	opvt = pvt->pvt;

	if (!f->data.ptr || f->datalen <= 0 || f->samples <= 0) {
		return 0;
	}
	if (pvt->samples < 0 || pvt->samples > BUFFER_SAMPLES ||
		f->samples > BUFFER_SAMPLES - pvt->samples ||
		f->datalen != (int) ((size_t) f->samples * sizeof(int16_t))) {
		ast_log(LOG_WARNING, "Opus encoder input buffer overflow or invalid frame (%d + %d > %d, datalen=%d), dropping frame\n",
			pvt->samples, f->samples, BUFFER_SAMPLES, f->datalen);
		return 0;
	}

	memcpy(opvt->buf + pvt->samples, f->data.ptr, f->datalen);
	pvt->samples += f->samples;

	return 0;
}

static struct ast_frame *lintoopus_frameout(struct ast_trans_pvt *pvt)
{
	struct opus_coder_pvt *opvt;
	struct ast_frame *result = NULL;
	struct ast_frame *last = NULL;
	int samples = 0; /* output samples */

	if (!pvt || !pvt->pvt) {
		return NULL;
	}
	opvt = pvt->pvt;
	if (!opvt->opus || opvt->framesize <= 0) {
		return NULL;
	}

	while (pvt->samples >= opvt->framesize) {
		/* status is either error or output bytes */
		const int status = opus_encode(opvt->opus,
			opvt->buf + samples,
			opvt->framesize,
			pvt->outbuf.uc,
			BUFFER_SAMPLES);

		samples += opvt->framesize;
		pvt->samples -= opvt->framesize;

		if (status < 0) {
			ast_log(LOG_ERROR, "Error encoding the Opus frame: %s\n", opus_strerror(status));
		} else {
			struct ast_frame *current = ast_trans_frameout(pvt,
				status,
				OPUS_SAMPLES);

			if (!current) {
				continue;
			} else if (last) {
				AST_LIST_NEXT(last, frame_list) = current;
			} else {
				result = current;
			}
			last = current;
		}
	}

	/* Move the data at the end of the buffer to the front */
	if (samples && pvt->samples > 0) {
		memmove(opvt->buf, opvt->buf + samples, (size_t) pvt->samples * sizeof(int16_t));
	}

	return result;
}

static int opustolin_framein(struct ast_trans_pvt *pvt, struct ast_frame *f)
{
	struct opus_coder_pvt *opvt;
	int frame_lost;
	int decode_fec;
	int frame_size;
	opus_int16 *dst;
	opus_int32 len;
	unsigned char *src;
	int status;

	if (!pvt || !pvt->pvt || !pvt->t || !f) {
		return -1;
	}
	opvt = pvt->pvt;
	frame_lost = (f->datalen <= 0 || !f->data.ptr);

	if (!opvt->inited && frame_lost) {
		return 0; /* we cannot start without data */
	} else if (!opvt->inited) { /* !frame_lost */
		status = opus_decoder_construct(pvt, f);
		if (status) {
			return status;
		}
		opvt->inited = 1;
	}
	if (!opvt->opus) {
		return -1;
	}

	/*
	 * When we get a frame indicator (ast_null_frame), format is NULL. Because FEC
	 * status can change any time (SDP re-negotiation), we save again and again.
	 */
	if (f->subclass.format) {
		const int *fec_attr = ast_format_attribute_get(f->subclass.format, CODEC_OPUS_ATTR_FEC);

		if (fec_attr) {
			opvt->decode_fec_incoming = (*fec_attr > 0) ? 1 : 0;
		}
	}
	decode_fec = opvt->decode_fec_incoming;

	/*
	 * The Opus Codec, actually its library allows
	 * - Forward-Error Correction (FEC), and
	 * - native Packet-Loss Concealment (PLC).
	 * The sender might include FEC. If there is no FEC, because it was not send
	 * or the FEC data got lost, the API of the Opus library does PLC instead.
	 * Therefore we have three boolean variables:
	 * - current frame got lost: f->datalen == 0,
	 * - previous frame got lost: opvt->previous_lost, and
	 * - FEC negotiated on SDP layer: decode_fec.
	 * Now, we go through all cases. Because some cases use the same source code
	 * we have less than 8 (2^3) cases.
	 *
	 * Some notes on the coding style of this section:
	 * This code section is passed for each incoming frame, normally every
	 * 20 milliseconds. For each channel, this code is passed individually.
	 * Therefore, this code should be as performant as possible. On the other
	 * hand, PLC plus FEC is complicated. Therefore, code readability is one
	 * prerequisite to understand, debug, and review this code section. Because
	 * we do have optimising compilers, we are able to sacrify optimised code
	 * for code readability. If you find an error or unnecessary calculation
	 * which is not optimised = removed by your compiler, please, create an
	 * issue on <https://github.com/traud/asterisk-opus/issues>. I am just
	 * a human and human do mistakes. However, humans love to learn.
	 *
	 * Source-code examples are
	 * - <https://git.xiph.org/?p=opus.git;a=history;f=src/opus_demo.c>,
	 * - <https://freeswitch.org/stash/projects/FS/repos/freeswitch/browse/src/mod/codecs/mod_opus/mod_opus.c>
	 * and the official mailing list itself:
	 * <https://www.google.de/search?q=site:lists.xiph.org+opus>.
	 */

	/* Helper: safe last-packet duration for PLC/FEC, never <=0, >60 ms, or > remaining buffer */
	const int max_out_samples = pvt->t->buffer_samples;
	if (pvt->samples < 0 || pvt->samples > max_out_samples) {
		return -1;
	}
	#define SAFE_LAST_DURATION(opvt_p, pvt_p, out_var) do { \
		int _rem = max_out_samples - (pvt_p)->samples; \
		int _def = (opvt_p)->sampling_rate / 50; \
		int _cap = _def * 3; /* cap PLC/FEC synthesis to 60 ms per frame */ \
		(out_var) = 0; \
		if (opus_decoder_ctl((opvt_p)->opus, OPUS_GET_LAST_PACKET_DURATION(&(out_var))) != OPUS_OK || (out_var) <= 0) { \
			(out_var) = _def; \
		} \
		if ((out_var) > _cap) { \
			(out_var) = _cap; \
		} \
		if ((out_var) > _rem) { \
			(out_var) = _rem; \
		} \
	} while (0)

	/*
	 * Debian/Ubuntu Asterisk (2016_opus_plc.patch) asks for one lost frame per
	 * missing RTP sequence number, so a jump to a new stream can request up to
	 * 32767 of them at once. Jitter buffer interpolation frames have no sequence
	 * number, are paced in real time, and must keep comfort noise going.
	 */
	if (!frame_lost) {
		opvt->lost_run = 0;
	} else if (f->seqno) {
		if (opvt->lost_run >= MAX_PLC_RUN) {
			return 0;
		}
		opvt->lost_run++;
	}

	/* Case 1 and 2 */
	if (frame_lost && opvt->previous_lost) {
		decode_fec = 0; /* = do PLC */
		SAFE_LAST_DURATION(opvt, pvt, frame_size);
		if (frame_size <= 0) {
			opvt->previous_lost = 1;
			return 0;
		}
		dst = pvt->outbuf.i16 + (pvt->samples * opvt->channels);
		len = 0;
		src = NULL;
		status = opus_decode(opvt->opus, src, len, dst, frame_size, decode_fec);
		if (status < 0) {
			ast_debug(1, "Opus PLC decode error: %s\n", opus_strerror(status));
		} else {
			pvt->samples += status;
			pvt->datalen += status * opvt->channels * sizeof(int16_t);
		}
		opvt->previous_lost = (frame_lost || status < 0);
		return 0;
	}

	/* Case 3 */
	if (frame_lost && !decode_fec) { /* !opvt->previous_lost */
		decode_fec = 0;
		SAFE_LAST_DURATION(opvt, pvt, frame_size);
		if (frame_size <= 0) {
			opvt->previous_lost = 0;
			return 0;
		}
		dst = pvt->outbuf.i16 + (pvt->samples * opvt->channels);
		len = 0;
		src = NULL;
		status = opus_decode(opvt->opus, src, len, dst, frame_size, decode_fec);
		if (status < 0) {
			ast_debug(1, "Opus PLC decode error: %s\n", opus_strerror(status));
		} else {
			pvt->samples += status;
			pvt->datalen += status * opvt->channels * sizeof(int16_t);
		}
		/* Already concealed immediately; clear previous_lost so a mid-call
		 * SDP switch enabling FEC on the next packet will not conceal twice. */
		opvt->previous_lost = 0;
		return 0;
	}

	/* Case 4 */
	if (frame_lost) { /* decode_fec && !opvt->previous_lost */
		opvt->previous_lost = 1;
		return 0;
	}

	/* Case 5, 6 and 7: without FEC a lost frame was already concealed when it was reported */
	if (!opvt->previous_lost || !decode_fec) { /* !frame_lost */
		int remaining = max_out_samples - pvt->samples;
		decode_fec = 0;
		frame_size = BUFFER_SAMPLES / opvt->multiplier; /* parse everything */
		if (frame_size > remaining) {
			frame_size = remaining;
		}
		if (frame_size <= 0) {
			return 0;
		}
		dst = pvt->outbuf.i16 + (pvt->samples * opvt->channels);
		len = f->datalen;
		src = f->data.ptr;
		status = opus_decode(opvt->opus, src, len, dst, frame_size, decode_fec);
		if (status < 0) {
			/* Corrupted/non-Opus packet (e.g. DTX/CNG): conceal with PLC instead of dropping to silence */
			ast_debug(1, "Opus decode failed (%s), falling back to PLC\n", opus_strerror(status));
			SAFE_LAST_DURATION(opvt, pvt, frame_size);
			if (frame_size > 0) {
				status = opus_decode(opvt->opus, NULL, 0, dst, frame_size, 0);
				if (status > 0) {
					pvt->samples += status;
					pvt->datalen += status * opvt->channels * sizeof(int16_t);
				}
			}
			opvt->previous_lost = 0; /* already concealed */
		} else {
			pvt->samples += status;
			pvt->datalen += status * opvt->channels * sizeof(int16_t);
			opvt->previous_lost = 0;
		}
		return 0;
	}

	/* Case 8; Last Case */
	{ /* 0 < f->datalen && opvt->previous_lost && decode_fec */
		int remaining;
		SAFE_LAST_DURATION(opvt, pvt, frame_size);
		if (frame_size > 0) {
			dst = pvt->outbuf.i16 + (pvt->samples * opvt->channels);
			status = opus_decode(opvt->opus, f->data.ptr, f->datalen, dst, frame_size, 1);
			if (status < 0) {
				/* Packet had no valid FEC; fall back to PLC */
				status = opus_decode(opvt->opus, NULL, 0, dst, frame_size, 0);
			}
			if (status > 0) {
				pvt->samples += status;
				pvt->datalen += status * opvt->channels * sizeof(int16_t);
			}
		}
		remaining = max_out_samples - pvt->samples;
		frame_size = BUFFER_SAMPLES / opvt->multiplier;
		if (frame_size > remaining) {
			frame_size = remaining;
		}
		if (frame_size <= 0) {
			opvt->previous_lost = 0;
			return 0;
		}
		dst = pvt->outbuf.i16 + (pvt->samples * opvt->channels);
		status = opus_decode(opvt->opus, f->data.ptr, f->datalen, dst, frame_size, 0);
		if (status < 0) {
			ast_debug(1, "Opus decode error after FEC: %s\n", opus_strerror(status));
		} else {
			pvt->samples += status;
			pvt->datalen += status * opvt->channels * sizeof(int16_t);
		}
		opvt->previous_lost = (status < 0);
		#undef SAFE_LAST_DURATION
		return 0;
	}
}

static void lintoopus_destroy(struct ast_trans_pvt *arg)
{
	struct opus_coder_pvt *opvt = arg->pvt;

	if (opvt && opvt->opus) {
		opus_encoder_destroy(opvt->opus);
		opvt->opus = NULL;

		ast_atomic_fetchadd_int(&usage.encoders, -1);

		ast_debug(3, "Destroyed encoder #%" PRIu64 " (%d->opus)\n", opvt->id, opvt->sampling_rate);
	}

	/* Decrement last with seq-cst ordering so unload_module() cannot return
	 * and trigger dlclose() while this thread is still running inside destroy(). */
	__atomic_fetch_sub(&usage.translators, 1, __ATOMIC_SEQ_CST);
}

static void opustolin_destroy(struct ast_trans_pvt *arg)
{
	struct opus_coder_pvt *opvt = arg->pvt;

	if (opvt && opvt->opus) {
		opus_decoder_destroy(opvt->opus);
		opvt->opus = NULL;

		ast_atomic_fetchadd_int(&usage.decoders, -1);

		ast_debug(3, "Destroyed decoder #%" PRIu64 " (opus->%d)\n", opvt->id, opvt->sampling_rate);
	}

	__atomic_fetch_sub(&usage.translators, 1, __ATOMIC_SEQ_CST);
}

static char *handle_cli_opus_show(struct ast_cli_entry *e, int cmd, struct ast_cli_args *a)
{
	int encoders;
	int decoders;

	switch (cmd) {
	case CLI_INIT:
		e->command = "opus show";
		e->usage =
			"Usage: opus show\n"
			"       Displays Opus encoder/decoder utilization.\n";
		return NULL;
	case CLI_GENERATE:
		return NULL;
	}

	if (a->argc != 2) {
		return CLI_SHOWUSAGE;
	}

	encoders = ast_atomic_fetchadd_int(&usage.encoders, 0);
	decoders = ast_atomic_fetchadd_int(&usage.decoders, 0);

	ast_cli(a->fd, "%d/%d encoders/decoders are in use.\n", encoders, decoders);

	return CLI_SUCCESS;
}

/* Translators */
static struct ast_translator opustolin = {
        .table_cost = AST_TRANS_COST_LY_LL_ORIGSAMP,
        .name = "opustolin",
        .src_codec = {
                .name = "opus",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .dst_codec = {
                .name = "slin",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 8000,
        },
        .format = "slin",
        .newpvt = opustolin_new,
        .framein = opustolin_framein,
        .destroy = opustolin_destroy,
        .sample = opus_sample,
        .desc_size = sizeof(struct opus_coder_pvt),
        .buffer_samples = (BUFFER_SAMPLES / (48000 / 8000)) * 2, /* because of possible FEC */
        .buf_size = (BUFFER_SAMPLES / (48000 / 8000)) * MAX_CHANNELS * sizeof(opus_int16) * 2,
        .native_plc = 1,
};

static struct ast_translator lintoopus = {
        .table_cost = AST_TRANS_COST_LL_LY_ORIGSAMP,
        .name = "lintoopus",
        .src_codec = {
                .name = "slin",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 8000,
        },
        .dst_codec = {
                .name = "opus",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .format = "opus",
        .newpvt = lintoopus_new,
        .framein = lintoopus_framein,
        .frameout = lintoopus_frameout,
        .destroy = lintoopus_destroy,
        .sample = slin8_sample,
        .desc_size = sizeof(struct opus_coder_pvt),
        .buffer_samples = BUFFER_SAMPLES,
        .buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator opustolin12 = {
        .table_cost = AST_TRANS_COST_LY_LL_ORIGSAMP - 1,
        .name = "opustolin12",
        .src_codec = {
                .name = "opus",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .dst_codec = {
                .name = "slin",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 12000,
        },
        .format = "slin12",
        .newpvt = opustolin_new,
        .framein = opustolin_framein,
        .destroy = opustolin_destroy,
        .sample = opus_sample,
        .desc_size = sizeof(struct opus_coder_pvt),
        .buffer_samples = (BUFFER_SAMPLES / (48000 / 12000)) * 2, /* because of possible FEC */
        .buf_size = (BUFFER_SAMPLES / (48000 / 12000)) * MAX_CHANNELS * sizeof(opus_int16) * 2,
        .native_plc = 1,
};

static struct ast_translator lin12toopus = {
        .table_cost = AST_TRANS_COST_LL_LY_ORIGSAMP - 1,
        .name = "lin12toopus",
        .src_codec = {
                .name = "slin",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 12000,
        },
        .dst_codec = {
                .name = "opus",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .format = "opus",
        .newpvt = lintoopus_new,
        .framein = lintoopus_framein,
        .frameout = lintoopus_frameout,
        .destroy = lintoopus_destroy,
        .desc_size = sizeof(struct opus_coder_pvt),
        .buffer_samples = BUFFER_SAMPLES,
        .buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator opustolin16 = {
        .table_cost = AST_TRANS_COST_LY_LL_ORIGSAMP - 2,
        .name = "opustolin16",
        .src_codec = {
                .name = "opus",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .dst_codec = {
                .name = "slin",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 16000,
        },
        .format = "slin16",
        .newpvt = opustolin_new,
        .framein = opustolin_framein,
        .destroy = opustolin_destroy,
        .sample = opus_sample,
        .desc_size = sizeof(struct opus_coder_pvt),
        .buffer_samples = (BUFFER_SAMPLES / (48000 / 16000)) * 2, /* because of possible FEC */
        .buf_size = (BUFFER_SAMPLES / (48000 / 16000)) * MAX_CHANNELS * sizeof(opus_int16) * 2,
        .native_plc = 1,
};

static struct ast_translator lin16toopus = {
        .table_cost = AST_TRANS_COST_LL_LY_ORIGSAMP - 2,
        .name = "lin16toopus",
        .src_codec = {
                .name = "slin",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 16000,
        },
        .dst_codec = {
                .name = "opus",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .format = "opus",
        .newpvt = lintoopus_new,
        .framein = lintoopus_framein,
        .frameout = lintoopus_frameout,
        .destroy = lintoopus_destroy,
        .sample = slin16_sample,
        .desc_size = sizeof(struct opus_coder_pvt),
        .buffer_samples = BUFFER_SAMPLES,
        .buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator opustolin24 = {
        .table_cost = AST_TRANS_COST_LY_LL_ORIGSAMP - 4,
        .name = "opustolin24",
        .src_codec = {
                .name = "opus",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .dst_codec = {
                .name = "slin",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 24000,
        },
        .format = "slin24",
        .newpvt = opustolin_new,
        .framein = opustolin_framein,
        .destroy = opustolin_destroy,
        .sample = opus_sample,
        .desc_size = sizeof(struct opus_coder_pvt),
        .buffer_samples = (BUFFER_SAMPLES / (48000 / 24000)) * 2, /* because of possible FEC */
        .buf_size = (BUFFER_SAMPLES / (48000 / 24000)) * MAX_CHANNELS * sizeof(opus_int16) * 2,
        .native_plc = 1,
};

static struct ast_translator lin24toopus = {
        .table_cost = AST_TRANS_COST_LL_LY_ORIGSAMP - 4,
        .name = "lin24toopus",
        .src_codec = {
                .name = "slin",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 24000,
        },
        .dst_codec = {
                .name = "opus",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .format = "opus",
        .newpvt = lintoopus_new,
        .framein = lintoopus_framein,
        .frameout = lintoopus_frameout,
        .destroy = lintoopus_destroy,
        .desc_size = sizeof(struct opus_coder_pvt),
        .buffer_samples = BUFFER_SAMPLES,
        .buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_translator opustolin48 = {
        .table_cost = AST_TRANS_COST_LY_LL_ORIGSAMP - 8,
        .name = "opustolin48",
        .src_codec = {
                .name = "opus",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .dst_codec = {
                .name = "slin",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .format = "slin48",
        .newpvt = opustolin_new,
        .framein = opustolin_framein,
        .destroy = opustolin_destroy,
        .sample = opus_sample,
        .desc_size = sizeof(struct opus_coder_pvt),
        .buffer_samples = BUFFER_SAMPLES * 2, /* twice, because of possible FEC */
        .buf_size = BUFFER_SAMPLES * MAX_CHANNELS * sizeof(opus_int16) * 2,
        .native_plc = 1,
};

static struct ast_translator lin48toopus = {
        .table_cost = AST_TRANS_COST_LL_LY_ORIGSAMP - 8,
        .name = "lin48toopus",
        .src_codec = {
                .name = "slin",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .dst_codec = {
                .name = "opus",
                .type = AST_MEDIA_TYPE_AUDIO,
                .sample_rate = 48000,
        },
        .format = "opus",
        .newpvt = lintoopus_new,
        .framein = lintoopus_framein,
        .frameout = lintoopus_frameout,
        .destroy = lintoopus_destroy,
        .desc_size = sizeof(struct opus_coder_pvt),
        .buffer_samples = BUFFER_SAMPLES,
        .buf_size = BUFFER_SAMPLES * 2,
};

static struct ast_cli_entry cli[] = {
	AST_CLI_DEFINE(handle_cli_opus_show, "Display Opus codec utilization.")
};

static int opus_samples(struct ast_frame *frame)
{
	opus_int32 sampling_rate = 48000;
	int samples;

	if (!frame || !frame->data.ptr || frame->datalen <= 0) {
		return 0;
	}

	samples = opus_packet_get_nb_samples(frame->data.ptr, frame->datalen, sampling_rate);
	/* Unparsable packet: report 20 ms, so the core does not log a warning per packet */
	return samples > 0 ? samples : OPUS_SAMPLES;
}

static int reload(void)
{
	/* Reload does nothing */
	return AST_MODULE_LOAD_SUCCESS;
}

static struct ast_translator * const opus_translators[] = {
	&opustolin,
	&lintoopus,
	&opustolin12,
	&lin12toopus,
	&opustolin16,
	&lin16toopus,
	&opustolin24,
	&lin24toopus,
	&opustolin48,
	&lin48toopus,
};

static int unload_module(void)
{
	int res = 0;
	int active;
	size_t i;

	/*
	 * "module unload -f" ignores the module use count. Refuse here, so that the
	 * core does not unmap code that active calls are still running.
	 */
	active = __atomic_load_n(&usage.translators, __ATOMIC_SEQ_CST);
	if (active > 0) {
		ast_log(LOG_WARNING, "Refusing to unload: %d Opus translators are in use\n", active);
		return -1;
	}

	for (i = 0; i < ARRAY_LEN(opus_translators); i++) {
		res |= ast_unregister_translator(opus_translators[i]);
	}

	/* No new translator can start now; check for one that started meanwhile */
	active = __atomic_load_n(&usage.translators, __ATOMIC_SEQ_CST);
	if (active > 0) {
		ast_log(LOG_WARNING, "Aborting unload: %d Opus translators started meanwhile\n", active);
		for (i = 0; i < ARRAY_LEN(opus_translators); i++) {
			if (ast_register_translator(opus_translators[i])) {
				ast_log(LOG_ERROR, "Failed to register translator '%s' again\n", opus_translators[i]->name);
			}
		}
		return -1;
	}

	ast_cli_unregister_multiple(cli, ARRAY_LEN(cli));

	if (opus_codec) {
		__atomic_store_n(&opus_codec->samples_count, opus_samples_previous, __ATOMIC_RELEASE);
		ao2_ref(opus_codec, -1);
		opus_codec = NULL;
	}

	return res;
}

static int load_module(void)
{
	size_t i;
	size_t registered = 0;

	opus_codec = ast_codec_get("opus", AST_MEDIA_TYPE_AUDIO, 48000);
	if (!opus_codec) {
		ast_log(LOG_ERROR, "Failed to look up Opus codec descriptor\n");
		return AST_MODULE_LOAD_DECLINE;
	}
	opus_samples_previous = __atomic_load_n(&opus_codec->samples_count, __ATOMIC_ACQUIRE);
	__atomic_store_n(&opus_codec->samples_count, opus_samples, __ATOMIC_RELEASE);

	for (i = 0; i < ARRAY_LEN(opus_translators); i++) {
		if (ast_register_translator(opus_translators[i])) {
			ast_log(LOG_ERROR, "Failed to register translator '%s'\n", opus_translators[i]->name);
			goto rollback;
		}
		registered++;
	}

	if (ast_cli_register_multiple(cli, ARRAY_LEN(cli))) {
		ast_log(LOG_ERROR, "Failed to register Opus CLI commands\n");
		goto rollback;
	}

	return AST_MODULE_LOAD_SUCCESS;

rollback:
	for (i = registered; i > 0; i--) {
		ast_unregister_translator(opus_translators[i - 1]);
	}
	if (opus_codec) {
		__atomic_store_n(&opus_codec->samples_count, opus_samples_previous, __ATOMIC_RELEASE);
		ao2_ref(opus_codec, -1);
		opus_codec = NULL;
	}
	return AST_MODULE_LOAD_DECLINE;
}

AST_MODULE_INFO(ASTERISK_GPL_KEY, AST_MODFLAG_DEFAULT, "Opus Coder/Decoder",
	.load = load_module,
	.unload = unload_module,
	.reload = reload,
	.requires = "res_format_attr_opus",
	);
