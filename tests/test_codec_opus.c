/*
 * Standalone ASan + UBSan regression tests for codecs/codec_opus_open_source.c.
 * Includes the module source directly with minimal Asterisk runtime stubs so
 * encoder, decoder, FEC, PLC, lost-run capping, format attributes, and module
 * unload guards are exercised against real libopus without requiring a running
 * Asterisk daemon.
 */

#include <assert.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <asterisk.h>
#include <asterisk/cli.h>
#include <asterisk/codec.h>
#include <asterisk/format.h>
#include <asterisk/frame.h>
#include <asterisk/logger.h>
#include <asterisk/module.h>
#include <asterisk/opus.h>
#include <asterisk/translate.h>

/* Restore libc allocators for standalone ASan leak tracking */
#undef malloc
#undef calloc
#undef free

/* Suppress AST_MODULE_INFO linker registration inside standalone test binary */
struct ast_module *__internal_codec_opus_open_source_self(void) { return NULL; }
#undef AST_MODULE_INFO
#define AST_MODULE_INFO(...) static int __attribute__((unused)) aipbx_opus_test_module_info_placeholder

/* Minimal Asterisk globals referenced by headers/macros */
struct ast_flags ast_options = { 0 };
int option_debug = 0;
struct ast_format *ast_format_slin = NULL;
struct ast_format *ast_format_slin16 = NULL;
struct ast_format *ast_format_opus = NULL;

unsigned int ast_debug_get_by_module(const char *module)
{
	(void)module;
	return 0;
}

/* Mock format attributes queried via ast_format_attribute_get() */
struct test_opus_fmt {
	int maxbitrate;
	int maxplayrate;
	int cbr;
	int fec;
	int dtx;
};

static struct ast_codec mock_opus_codec = { .name = "opus", .sample_rate = 48000 };
static struct ast_translator *registered_translators[16];
static int registered_count = 0;

struct ast_codec *ast_codec_get(const char *name, enum ast_media_type type, unsigned int sample_rate)
{
	(void)name;
	(void)type;
	(void)sample_rate;
	return &mock_opus_codec;
}

int __ao2_ref(void *user_data, int delta, const char *tag, const char *file, int line, const char *func)
{
	(void)user_data;
	(void)delta;
	(void)tag;
	(void)file;
	(void)line;
	(void)func;
	return 1;
}

const void *ast_format_attribute_get(const struct ast_format *format, const char *name)
{
	const struct test_opus_fmt *f = (const struct test_opus_fmt *)format;
	if (!f || !name) {
		return NULL;
	}
	if (!strcasecmp(name, CODEC_OPUS_ATTR_MAX_AVERAGE_BITRATE)) {
		return &f->maxbitrate;
	}
	if (!strcasecmp(name, CODEC_OPUS_ATTR_MAX_PLAYBACK_RATE)) {
		return &f->maxplayrate;
	}
	if (!strcasecmp(name, CODEC_OPUS_ATTR_CBR)) {
		return &f->cbr;
	}
	if (!strcasecmp(name, CODEC_OPUS_ATTR_FEC)) {
		return &f->fec;
	}
	if (!strcasecmp(name, CODEC_OPUS_ATTR_DTX)) {
		return &f->dtx;
	}
	return NULL;
}

int __ast_register_translator(struct ast_translator *t, struct ast_module *mod)
{
	(void)mod;
	if (registered_count < 16) {
		registered_translators[registered_count++] = t;
	}
	return 0;
}

int ast_unregister_translator(struct ast_translator *t)
{
	(void)t;
	if (registered_count > 0) {
		registered_count--;
	}
	return 0;
}

int __ast_cli_register_multiple(struct ast_cli_entry *e, int len, struct ast_module *mod)
{
	(void)e;
	(void)len;
	(void)mod;
	return 0;
}

int ast_cli_unregister_multiple(struct ast_cli_entry *e, int len)
{
	(void)e;
	(void)len;
	return 0;
}

void ast_cli(int fd, const char *fmt, ...)
{
	(void)fd;
	(void)fmt;
}

void ast_log(int level, const char *file, int line, const char *function, const char *fmt, ...)
{
	(void)level;
	(void)file;
	(void)line;
	(void)function;
	(void)fmt;
}

void ast_debug_category(int level, unsigned int category, const char *file, int line, const char *function, const char *fmt, ...)
{
	(void)level;
	(void)category;
	(void)file;
	(void)line;
	(void)function;
	(void)fmt;
}

struct ast_frame *ast_trans_frameout(struct ast_trans_pvt *pvt, int datalen, int samples)
{
	struct ast_frame *f = calloc(1, sizeof(*f));
	assert(f != NULL);
	f->frametype = AST_FRAME_VOICE;
	f->datalen = datalen;
	f->samples = samples;
	if (datalen > 0) {
		unsigned char *copy = malloc((size_t)datalen);
		assert(copy != NULL);
		memcpy(copy, pvt->outbuf.uc, (size_t)datalen);
		f->data.ptr = copy;
	}
	return f;
}

/* Pull in module implementation */
#include "../codecs/codec_opus_open_source.c"

static void free_frame_list(struct ast_frame *head)
{
	while (head) {
		struct ast_frame *next = AST_LIST_NEXT(head, frame_list);
		free(head->data.ptr);
		free(head);
		head = next;
	}
}

static struct ast_trans_pvt *make_pvt(struct ast_translator *t, struct test_opus_fmt *explicit_dst)
{
	struct ast_trans_pvt *pvt = calloc(1, sizeof(*pvt));
	assert(pvt != NULL);
	pvt->t = t;
	pvt->pvt = calloc(1, t->desc_size);
	assert(pvt->pvt != NULL);
	pvt->outbuf.c = calloc(1, (size_t)t->buf_size);
	assert(pvt->outbuf.c != NULL);
	pvt->explicit_dst = (struct ast_format *)explicit_dst;
	assert(t->newpvt(pvt) == 0);
	return pvt;
}

static void destroy_pvt(struct ast_trans_pvt *pvt)
{
	pvt->t->destroy(pvt);
	free(pvt->outbuf.c);
	free(pvt->pvt);
	free(pvt);
}

static void test_encode_fec_and_510k_bitrate(void)
{
	struct test_opus_fmt fmt = {
		.maxbitrate = 510000,
		.maxplayrate = 48000,
		.cbr = 0,
		.fec = 1,
		.dtx = 0,
	};
	struct ast_trans_pvt *enc = make_pvt(&lin16toopus, &fmt);
	int16_t pcm[320];
	int i, f, lbrr_seen = 0;

	for (f = 0; f < 40; f++) {
		struct ast_frame in = { 0 };
		struct ast_frame *out;
		for (i = 0; i < 320; i++) {
			double t = (double)(f * 320 + i) / 16000.0;
			pcm[i] = (int16_t)(12000.0 * sin(2.0 * 3.14159265358979 * 440.0 * t));
		}
		in.data.ptr = pcm;
		in.samples = 320;
		in.datalen = sizeof(pcm);
		assert(lin16toopus.framein(enc, &in) == 0);
		out = lin16toopus.frameout(enc);
		assert(out != NULL);
		assert(out->datalen > 0);
		if (opus_packet_has_lbrr((const unsigned char *)out->data.ptr, out->datalen) == 1) {
			lbrr_seen++;
		}
		free_frame_list(out);
	}
	assert(lbrr_seen > 10);
	destroy_pvt(enc);
}

static void test_no_double_plc_and_fec_flip(void)
{
	struct test_opus_fmt fmt_nofec = { .maxbitrate = 24000, .maxplayrate = 16000, .fec = 0 };
	struct test_opus_fmt fmt_fec   = { .maxbitrate = 24000, .maxplayrate = 16000, .fec = 1 };
	struct ast_trans_pvt *enc = make_pvt(&lin16toopus, &fmt_fec);
	struct ast_trans_pvt *dec = make_pvt(&opustolin16, NULL);
	int16_t pcm[320];
	int i, f, total_samples = 0;

	for (f = 0; f < 100; f++) {
		struct ast_frame in = { 0 };
		struct ast_frame *pkt;
		for (i = 0; i < 320; i++) {
			double t = (double)(f * 320 + i) / 16000.0;
			pcm[i] = (int16_t)(10000.0 * sin(2.0 * 3.14159265358979 * 600.0 * t));
		}
		in.data.ptr = pcm;
		in.samples = 320;
		in.datalen = sizeof(pcm);
		assert(lin16toopus.framein(enc, &in) == 0);
		pkt = lin16toopus.frameout(enc);
		assert(pkt != NULL);

		dec->samples = 0;
		dec->datalen = 0;
		if (f > 0 && (f % 10 == 5)) {
			/* Lost packet while FEC is off */
			struct ast_frame lost = { 0 };
			lost.seqno = f + 1;
			lost.subclass.format = (struct ast_format *)&fmt_nofec;
			assert(opustolin16.framein(dec, &lost) == 0);
		} else {
			/* On frame 16, flip FEC 0 -> 1 right after lost frame 15 to verify no double PLC */
			pkt->subclass.format = (struct ast_format *)(f == 16 ? &fmt_fec : &fmt_nofec);
			pkt->seqno = f + 1;
			assert(opustolin16.framein(dec, pkt) == 0);
		}
		total_samples += dec->samples;
		free_frame_list(pkt);
	}
	/* 100 * 320 = 32000 exact samples (no +320 sample drift per lost packet) */
	assert(total_samples == 32000);
	destroy_pvt(dec);
	destroy_pvt(enc);
}

static void test_plc_run_cap_and_corrupt_packet(void)
{
	struct test_opus_fmt fmt = { .maxbitrate = 24000, .maxplayrate = 16000, .fec = 0 };
	struct ast_trans_pvt *enc = make_pvt(&lin16toopus, &fmt);
	struct ast_trans_pvt *dec = make_pvt(&opustolin16, NULL);
	int16_t pcm[320] = { 0 };
	struct ast_frame in = { .data.ptr = pcm, .samples = 320, .datalen = sizeof(pcm) };
	struct ast_frame *pkt;
	unsigned char garbage[8] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	struct ast_frame bad = { .data.ptr = garbage, .datalen = sizeof(garbage), .subclass.format = (struct ast_format *)&fmt };
	int i, concealed = 0;

	/* Prime decoder with one valid packet */
	assert(lin16toopus.framein(enc, &in) == 0);
	pkt = lin16toopus.frameout(enc);
	assert(pkt != NULL);
	pkt->subclass.format = (struct ast_format *)&fmt;
	assert(opustolin16.framein(dec, pkt) == 0);

	/* Corrupt packet returns OPUS_SAMPLES (960) from opus_samples() and conceals once */
	assert(opus_samples(&bad) == OPUS_SAMPLES);
	dec->samples = 0;
	dec->datalen = 0;
	assert(opustolin16.framein(dec, &bad) == 0);
	assert(dec->samples == 320);

	/* 500 consecutive seqno-driven lost packets must cap at MAX_PLC_RUN (50) */
	for (i = 1; i <= 500; i++) {
		struct ast_frame lost = { 0 };
		lost.seqno = i + 10;
		dec->samples = 0;
		dec->datalen = 0;
		assert(opustolin16.framein(dec, &lost) == 0);
		if (dec->samples > 0) {
			concealed++;
		}
	}
	assert(concealed == MAX_PLC_RUN);

	/* Next valid packet resets lost_run */
	dec->samples = 0;
	dec->datalen = 0;
	assert(opustolin16.framein(dec, pkt) == 0);
	assert(dec->samples == 320);

	free_frame_list(pkt);
	destroy_pvt(dec);
	destroy_pvt(enc);
}

static void test_unload_refused_while_active(void)
{
	struct ast_trans_pvt *enc;
	struct ast_trans_pvt *dec_uninit;

	assert(load_module() == AST_MODULE_LOAD_SUCCESS);
	enc = make_pvt(&lin48toopus, NULL);
	dec_uninit = make_pvt(&opustolin48, NULL); /* never fed a packet: opvt->opus == NULL */

	assert(__atomic_load_n(&usage.translators, __ATOMIC_SEQ_CST) == 2);
	assert(unload_module() != 0);

	destroy_pvt(enc);
	assert(__atomic_load_n(&usage.translators, __ATOMIC_SEQ_CST) == 1);
	assert(unload_module() != 0);

	destroy_pvt(dec_uninit);
	assert(__atomic_load_n(&usage.translators, __ATOMIC_SEQ_CST) == 0);
	assert(unload_module() == 0);
}

static void test_multirate_8_to_48khz_roundtrip_and_guards(void)
{
	struct {
		struct ast_translator *enc;
		struct ast_translator *dec;
		int rate;
	} pairs[5] = {
		{ &lintoopus,   &opustolin,   8000  },
		{ &lin12toopus, &opustolin12, 12000 },
		{ &lin16toopus, &opustolin16, 16000 },
		{ &lin24toopus, &opustolin24, 24000 },
		{ &lin48toopus, &opustolin48, 48000 },
	};
	struct test_opus_fmt fmt = { .maxbitrate = 64000, .maxplayrate = 48000, .cbr = 0, .fec = 1, .dtx = 1 };
	size_t p;

	for (p = 0; p < 5; p++) {
		int n = pairs[p].rate / 50;
		int16_t pcm[960];
		struct ast_frame in = { 0 };
		struct ast_frame *pkt;
		struct ast_trans_pvt *enc = make_pvt(pairs[p].enc, &fmt);
		struct ast_trans_pvt *dec = make_pvt(pairs[p].dec, &fmt);
		int k;

		for (k = 0; k < n; k++) {
			pcm[k] = (int16_t)(10000.0 * sin(2.0 * 3.14159265358979323846 * 440.0 * (double)k / (double)pairs[p].rate));
		}
		in.frametype = AST_FRAME_VOICE;
		in.data.ptr = pcm;
		in.samples = n;
		in.datalen = n * (int)sizeof(int16_t);

		assert(pairs[p].enc->framein(enc, &in) == 0);
		pkt = pairs[p].enc->frameout(enc);
		assert(pkt != NULL && pkt->datalen > 0);
		pkt->subclass.format = (struct ast_format *)&fmt;

		dec->samples = 0;
		dec->datalen = 0;
		assert(pairs[p].dec->framein(dec, pkt) == 0);
		assert(dec->samples == n);

		/* Defensive NULL & negative pvt->samples guards must fail safely without OOB */
		assert(pairs[p].enc->framein(NULL, &in) == -1);
		assert(pairs[p].dec->framein(NULL, pkt) == -1);
		dec->samples = -1;
		assert(pairs[p].dec->framein(dec, pkt) == -1);
		dec->samples = 0;

		free_frame_list(pkt);
		destroy_pvt(dec);
		destroy_pvt(enc);
	}
}

int main(void)
{
	test_encode_fec_and_510k_bitrate();
	test_no_double_plc_and_fec_flip();
	test_plc_run_cap_and_corrupt_packet();
	test_multirate_8_to_48khz_roundtrip_and_guards();
	test_unload_refused_while_active();
	printf("All AiPBX-open-opus ASan+UBSan tests passed.\n");
	return 0;
}
