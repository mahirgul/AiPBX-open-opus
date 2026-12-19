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

## How Opus works

Opus (**IETF RFC 6716**, RTP payload format **RFC 7587**) is a royalty-free,
low-latency audio codec that dynamically spans **6 kbit/s to 510 kbit/s**,
frame durations from **2.5 ms to 60 ms**, and five audio bandwidths from
narrowband speech (`4 kHz`) to fullband audio (`20 kHz`). Internally it fuses
two complementary coding engines — **SILK** (linear-prediction speech coding)
and **CELT** (MDCT transform coding) — behind a single range coder.

### Asterisk multi-rate translation architecture

`codec_opus_open_source.so` registers **five bidirectional translator pairs**
(`slin` 8 / 12 / 16 / 24 / 48 kHz ↔ `opus@48000`, `OPUS_APPLICATION_VOIP`,
mono `channels = 1`, `BUFFER_SAMPLES = 5760`, `native_plc = 1`) so Asterisk can
bridge WebRTC (`48 kHz`), HD SIP phones (`G.722` `16 kHz`), and PSTN trunks
(`G.711`/`G.729` `8 kHz`) in a single translation step:

```mermaid
flowchart LR
    subgraph Sources["Asterisk Internal Signed Linear (Mono PCM)"]
        S8["slin (8 kHz -> NB 4 kHz BW)"]
        S12["slin12 (12 kHz -> MB 6 kHz BW)"]
        S16["slin16 (16 kHz -> WB 8 kHz BW)"]
        S24["slin24 (24 kHz -> SWB 12 kHz BW)"]
        S48["slin48 (48 kHz -> FB 20 kHz BW)"]
    end

    MOD["codec_opus_open_source.so (libopus, VOIP mode, VBR/CBR, FEC, DTX, PLC)"]
    RTP["Opus RTP Stream (RFC 7587, fixed 48 kHz RTP clock)"]

    S8 <--> MOD
    S12 <--> MOD
    S16 <--> MOD
    S24 <--> MOD
    S48 <--> MOD
    MOD <--> RTP
```

### Hybrid SILK + CELT codec pipeline

```mermaid
flowchart TD
    subgraph Enc["Opus Encoder (OPUS_APPLICATION_VOIP)"]
        IN["Mono PCM Frame (2.5 - 60 ms)"] --> MODE["Mode & Bandwidth Selector (SILK / Hybrid / CELT)"]
        MODE -->|"0 - 8 kHz (NB/MB/WB & Hybrid low band)"| SILK["SILK Layer: LPC + 5-Tap LTP Pitch + Noise Shaping + LBRR FEC"]
        MODE -->|"8 - 20 kHz (Hybrid high band) or Full-Band CELT"| CELT["CELT Layer: MDCT + Bark Band Energies + PVQ Shape Coding"]
        SILK --> RC["Arithmetic Range Encoder"]
        CELT --> RC
        RC --> PKT["TOC Byte + Compressed Opus Packet (or 1-2 B DTX)"]
    end

    subgraph Dec["Opus Decoder (with FEC & Native PLC)"]
        PKT_IN["Incoming RTP Packet (or 0 B / Corrupt Frame)"] --> CHK{"Packet valid?"}
        CHK -->|"Yes, prev lost + LBRR FEC present"| FEC["Decode In-Band FEC First (decode_fec = 1) + Current Frame"]
        CHK -->|"Yes, normal"| NORM["Range Decode -> SILK + CELT Synthesis"]
        CHK -->|"No (lost or corrupt)"| PLC["Native Opus PLC: opus_decode(NULL, 0) with last-duration / 20 ms fallback"]
        FEC --> OUT["Mono PCM Output (8 / 12 / 16 / 24 / 48 kHz)"]
        NORM --> OUT
        PLC --> OUT
    end
```

### Bandwidth & sample-rate mapping

| Asterisk Translator | Internal `slin` Rate ($f_s$) | `OPUS_SET_MAX_BANDWIDTH` | Audio Cutoff | Typical Opus Mode (VoIP) |
|---|---:|---|---:|---|
| `lintoopus` / `opustolin` | 8 kHz | `OPUS_BANDWIDTH_NARROWBAND` | 4 kHz | SILK |
| `lin12toopus` / `opustolin12` | 12 kHz | `OPUS_BANDWIDTH_MEDIUMBAND` | 6 kHz | SILK |
| `lin16toopus` / `opustolin16` | 16 kHz | `OPUS_BANDWIDTH_WIDEBAND` | 8 kHz | SILK |
| `lin24toopus` / `opustolin24` | 24 kHz | `OPUS_BANDWIDTH_SUPERWIDEBAND` | 12 kHz | Hybrid (SILK + CELT) |
| `lin48toopus` / `opustolin48` | 48 kHz | `OPUS_BANDWIDTH_FULLBAND` | 20 kHz | Hybrid (SILK + CELT) / CELT |

### Mathematical model

**1. SILK speech layer (LPC + 5-tap Long-Term Pitch Prediction)**

For voiced speech up to 8 kHz, SILK removes short-term spectral envelope
correlation via a $p$-th order LPC filter ($p = 10$ for NB/MB, $p = 16$ for WB)
and pitch periodicity via a 5-tap long-term predictor at pitch lag $T$:

$$e(n) = x(n) - \sum_{i=1}^{p} a_i \, x(n - i), \qquad \hat{r}(n) = \sum_{j=-2}^{2} b_j \, r(n - T - j)$$

LPC coefficients are transformed to Line Spectral Frequencies (LSFs) for stable
quantization and smooth frame-to-frame interpolation.

**2. CELT layer (MDCT + Pyramid Vector Quantization)**

Above 8 kHz in hybrid mode (or across the full spectrum in CELT-only mode),
overlapping windowed frames of length $2N$ are mapped into $N$ frequency bins
via the Modified Discrete Cosine Transform (MDCT):

$$X(k) = \sum_{n=0}^{2N-1} w(n) \, x(n) \cos\!\left[\frac{\pi}{N}\left(n + \frac{1}{2} + \frac{N}{2}\right)\left(k + \frac{1}{2}\right)\right], \qquad k = 0, \dots, N-1$$

Bins are grouped into psychoacoustic Bark-scale bands. Each band $b$ encodes its
log-energy $E_b = \log_2 \|\mathbf{X}_b\|_2$ separately from its normalized
spectral shape, which is quantized onto the $L_1$-norm **Pyramid Vector
Quantization (PVQ)** lattice of radius $K$:

$$\mathbf{y} \in \mathbb{Z}^{n_b}, \qquad \sum_{i=1}^{n_b} |y_i| = K, \qquad \hat{\mathbf{X}}_b = 2^{\hat{E}_b} \frac{\mathbf{y}}{\|\mathbf{y}\|_2}$$

**3. Arithmetic range coding (RFC 6716 §4.1)**

Both SILK and CELT symbols share a single range coder that partitions a
32-bit interval $[L, L + R)$ according to each symbol's cumulative frequency
range $[l_s, h_s)$ out of total $T$:

$$R' = \left\lfloor \frac{R \cdot (h_s - l_s)}{T} \right\rfloor, \qquad L' = L + \left\lfloor \frac{R \cdot l_s}{T} \right\rfloor$$

**4. RTP timestamp scaling & In-Band FEC buffering (RFC 7587)**

Opus RTP timestamps always run at a fixed **48 kHz** clock regardless of the
encoder/decoder `slin` sample rate $f_s$:

$$N_{\text{RTP}} = 48\,000 \cdot T_{\text{frame}} \quad (\text{e.g. } 960 \text{ ticks per } 20\text{ ms}), \qquad N_{\text{slin}} = f_s \cdot T_{\text{frame}}$$

Because a single packet following a loss can carry **LBRR In-Band FEC** for the
previous frame plus its own payload, each `opustolin*` translator allocates
`2x` output sample capacity (`(BUFFER_SAMPLES / (48000 / f_s)) * 2`) to decode
both the recovered frame and the current frame safely without overflowing.

## Build & Install (Ubuntu / Debian)

```bash
sudo apt-get install -y build-essential asterisk-dev libopus-dev
make
sudo make install
sudo asterisk -rx "module reload codec_opus_open_source.so"
```

## License

GNU General Public License Version 2 (`GPL-2.0`), matching Asterisk and [`traud/asterisk-opus`](https://github.com/traud/asterisk-opus).
