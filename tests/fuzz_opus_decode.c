/*
 * libFuzzer harness for codecs/codec_opus_open_source.c (decode + PLC + FEC + opus_samples)
 * across all 5 supported sample rates (8, 12, 16, 24, 48 kHz).
 *
 * Build & run:
 *   make fuzz
 *   ./fuzz_opus_decode -max_total_time=60 -max_len=1500
 */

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

#undef malloc
#undef calloc
#undef free

struct ast_module *__internal_codec_opus_open_source_self(void) { return NULL; }
#undef AST_MODULE_INFO
#define AST_MODULE_INFO(...) static int __attribute__((unused)) aipbx_opus_fuzz_placeholder

struct ast_flags ast_options = { 0 };
int option_debug = 0;
struct ast_format *ast_format_slin = NULL;
struct ast_format *ast_format_slin16 = NULL;
struct ast_format *ast_format_opus = NULL;

unsigned int ast_debug_get_by_module(const char *module) { (void)module; return 0; }
struct ast_codec *ast_codec_get(const char *name, enum ast_media_type type, unsigned int sr) { (void)name; (void)type; (void)sr; return NULL; }
int __ao2_ref(void *p, int d, const char *t, const char *f, int l, const char *fn) { (void)p; (void)d; (void)t; (void)f; (void)l; (void)fn; return 1; }
int __ast_register_translator(struct ast_translator *t, struct ast_module *m) { (void)t; (void)m; return 0; }
int ast_unregister_translator(struct ast_translator *t) { (void)t; return 0; }
int ast_cli_register_multiple(struct ast_cli_entry *e, int len) { (void)e; (void)len; return 0; }
int ast_cli_unregister_multiple(struct ast_cli_entry *e, int len) { (void)e; (void)len; return 0; }
void ast_cli(int fd, const char *fmt, ...) { (void)fd; (void)fmt; }
void ast_log(int level, const char *file, int line, const char *function, const char *fmt, ...) { (void)level; (void)file; (void)line; (void)function; (void)fmt; }
struct ast_frame *ast_trans_frameout(struct ast_trans_pvt *pvt, int datalen, int samples) { (void)pvt; (void)datalen; (void)samples; return NULL; }

struct fuzz_opus_fmt {
	int fec;
};

const void *ast_format_attribute_get(const struct ast_format *format, const char *name)
{
	const struct fuzz_opus_fmt *f = (const struct fuzz_opus_fmt *)format;
	if (f && name && !strcasecmp(name, CODEC_OPUS_ATTR_FEC)) {
		return &f->fec;
	}
	return NULL;
}

#include "../codecs/codec_opus_open_source.c"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	static struct ast_translator * const decoders[5] = {
		&opustolin, &opustolin12, &opustolin16, &opustolin24, &opustolin48
	};
	struct ast_translator *t;
	struct ast_trans_pvt pvt;
	struct opus_coder_pvt opvt;
	int16_t outbuf[BUFFER_SAMPLES * MAX_CHANNELS * 2];
	struct fuzz_opus_fmt fmt;
	size_t pos = 1;
	unsigned int seq = 1;

	if (size < 2) {
		return 0;
	}

	t = decoders[data[0] % 5];
	fmt.fec = (data[0] & 0x08) ? 1 : 0;

	memset(&pvt, 0, sizeof(pvt));
	memset(&opvt, 0, sizeof(opvt));
	pvt.t = t;
	pvt.pvt = &opvt;
	pvt.outbuf.i16 = outbuf;

	if (t->newpvt(&pvt) != 0) {
		return 0;
	}

	while (pos < size) {
		uint8_t tag = data[pos++];
		struct ast_frame f;
		memset(&f, 0, sizeof(f));
		f.frametype = AST_FRAME_VOICE;
		f.subclass.format = (struct ast_format *)&fmt;
		f.seqno = (tag & 0x80) ? seq++ : 0;

		if (tag & 0x40) {
			/* Lost frame / PLC */
			f.data.ptr = NULL;
			f.datalen = 0;
		} else {
			size_t pkt_len = (size_t)(tag & 0x3f);
			if (pkt_len > size - pos) {
				pkt_len = size - pos;
			}
			f.data.ptr = (void *)(data + pos);
			f.datalen = (int)pkt_len;
			pos += pkt_len;
			(void)opus_samples(&f);
		}
		pvt.samples = 0;
		pvt.datalen = 0;
		(void)t->framein(&pvt, &f);
	}

	t->destroy(&pvt);
	return 0;
}
