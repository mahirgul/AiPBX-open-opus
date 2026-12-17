# AiPBX-open-opus

Open-source **Opus** transcoder module (`codec_opus_open_source.so`) for **Asterisk 18 / 20 / 22** on Ubuntu & Debian, derived from [`traud/asterisk-opus`](https://github.com/traud/asterisk-opus) (GPL-2.0) by Lorenzo Miniero & Alexander Traud.

## Why this repository exists

Ubuntu/Debian ships `codec_opus_open_source.so` from the older `asterisk-13.7` branch of `traud/asterisk-opus`. On Asterisk 18–22 with modern WebRTC (Chrome) and SIP desk phones (e.g. Snom D865), transcoding Opus to G.722/G.711 triggers four defects that drop audio and flood `/var/log/asterisk/messages.log`:

1. **Signed/unsigned `struct opus_attr` mismatch with Asterisk 22 `res_format_attr_opus.c`:**
   - `CODEC_OPUS_DEFAULT_BITRATE` is `-1000` (`OPUS_AUTO`), which was read as `unsigned int` (`4294966296`) and passed to `OPUS_SET_BITRATE()`, failing with `OPUS_BAD_ARG`.
   - `struct opus_attr` now uses signed `int` fields and includes `ptime`, `maxptime`, and `void *data`.
2. **Negative return values in `opus_samples()`:**
   - `opus_packet_get_nb_samples()` returns negative Opus error codes on empty/DTX/PLC frames (`frame->datalen == 0`), causing Asterisk `codec.c` to spam `Codec opus returned invalid number of samples.` every 20 ms.
3. **Uninitialized/zero `OPUS_GET_LAST_PACKET_DURATION` & buffer overflow guard:**
   - When the first packet is lost or corrupted, `OPUS_GET_LAST_PACKET_DURATION` returns `0`, causing `opus_decode()` to fail with `invalid argument`. Added a 20 ms fallback (`sampling_rate / 50`) and strict output-buffer bounds clamping.
4. **Graceful PLC fallback on corrupted/non-Opus frames:**
   - Instead of returning zero samples (`no samples for opustolin48`) and flooding `ERROR: corrupted stream`, falls back to native Opus PLC (`opus_decode(..., NULL, 0, ...)`) and logs at `ast_debug(1)`.
5. **Heap buffer overflow guard in `lintoopus_framein()`:**
   - Validates `f->data.ptr`, `f->datalen`, and `pvt->samples + f->samples <= BUFFER_SAMPLES` before `memcpy()`.
6. **Mono `slin` encoder safety (fixes `stereo=1` out-of-bounds read):**
   - Asterisk `slin` frames are always 1-channel mono; previously, offering `stereo=1` in SDP created a 2-channel Opus encoder that read past `opvt->buf` and corrupted audio.
7. **Null-pointer guard on decoder init failure & per-rate output buffer bounds:**
   - Only sets `opvt->inited = 1` after `opus_decoder_construct()` succeeds, and uses `pvt->t->buffer_samples` (exact per-sample-rate capacity for 8/12/16/24/48 kHz).

## Build & Install (Ubuntu / Debian)

```bash
sudo apt-get install -y build-essential asterisk-dev libopus-dev
make
sudo make install
sudo asterisk -rx "module reload codec_opus_open_source.so"
```

## License

GNU General Public License Version 2 (`GPL-2.0`), matching Asterisk and [`traud/asterisk-opus`](https://github.com/traud/asterisk-opus).
