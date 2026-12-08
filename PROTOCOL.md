# `simple-audio-chat` Protocol Specification (`SAC-MFSK16-FD v1`)

This document specifies the complete acoustic physical layer (PHY), forward error correction (FEC), data-link framing, medium access control (MAC), and full-duplex echo cancellation architecture used by **`simple-audio-chat`**.

---

## 1. Design Goals

1. **Inaudibility to Adult Humans**: Default operation occupies **18,000 Hz – 19,500 Hz** (near-ultrasonic), above the typical adult hearing roll-off (~16–17 kHz) while remaining safely below the ~20 kHz hardware anti-aliasing / DAC reconstruction cutoff of standard 44.1 kHz and 48 kHz PC audio devices.
2. **Zero Audible Clicks or Intermodulation Distortion (IMD)**:
   - **Single-tone constant-envelope 16-FSK**: Only one carrier tone is emitted at any instant (0 dB PAPR). Unlike multi-tone / OFDM schemes, a single ultrasonic tone through a nonlinear laptop speaker produces only ultrasonic harmonics ($2f \ge 36\text{ kHz}$), never audible difference-tone intermodulation products ($f_2 - f_1$).
   - **Smooth raised-cosine (Tukey) symbol windowing**: Every chirp and symbol fades smoothly from 0 → 1 → 0 with a 4–6 ms raised-cosine ramp, keeping spectral leakage across the entire audible band (100 Hz – 15.5 kHz) below **-115 dB** relative to the ultrasonic carrier.
3. **Office-Room Acoustic Reliability**:
   - **Non-coherent orthogonal MFSK**: Immune to arbitrary acoustic carrier phase and small movements (at 18.75 kHz, $\lambda \approx 1.83\text{ cm}$).
   - **Multipath guard intervals** (5–10 ms per symbol) absorb typical room wall/desk reflections.
   - **Cyclic Gray-coded pseudo-random tone hopping** spreads every codeword across all 16 frequencies, defeating standing-wave spatial notches.
4. **Heavy Concatenated Error Correction**:
   - PHY Header: **2 × Extended Binary Golay(24, 12)** ($d_{\min} = 8$) with exact Soft-Decision Maximum Likelihood decoding + CRC-8.
   - Payload: **Reed-Solomon over $GF(2^8)$** outer code + **Constraint-length $K=7$ Convolutional** inner code with **64-state Soft-Decision Viterbi** decoding + **Bit-Level Block Interleaving** + **CRC-16/CCITT-FALSE**.
5. **Multi-User & Full Duplex**:
   - Simultaneous continuous WASAPI Shared-Mode capture and render.
   - Adaptive baseband **NLMS Acoustic Echo Cancellation (AEC)** enables simultaneous TX and RX.
   - **CSMA/CA (Carrier Sense Multiple Access with random backoff)** + unique `(node_id, msg_id, frag_index)` deduplication enables clean open chat rooms among multiple computers.

---

## 2. Physical Layer (PHY)

### 2.1 Frequency Band Presets

All bands use **16 orthogonal tones spaced by $\Delta f = 100\text{ Hz}$**, spanning a total bandwidth of $B = 1,500\text{ Hz}$ centered at $f_c$:

$$f_k = f_{\text{start}} + 100 \cdot k \quad \text{Hz}, \quad k \in \{0, 1, \dots, 15\}$$

| ID | Preset Name | $f_{\text{start}}$ | $f_c$ | $f_{\text{end}}$ | Notes |
|----|-------------|--------------------|-------|------------------|-------|
| `0` | **Near-Ultrasonic** *(default)* | 18,000 Hz | 18,750 Hz | 19,500 Hz | Virtually inaudible to adults; works on 44.1 kHz & 48 kHz devices |
| `1` | **High Ultrasonic** | 18,700 Hz | 19,450 Hz | 20,200 Hz | Higher margin above young adult hearing; best on 48 kHz hardware |
| `2` | **Compat High** | 16,500 Hz | 17,250 Hz | 18,000 Hz | Fallback for older/cheap speakers with early HF roll-off |
| `3` | **Audible Test** | 2,000 Hz | 2,750 Hz | 3,500 Hz | Audible debugging or narrowband (e.g. 16 kHz Bluetooth HFP) mics |

All peers in a room must select the same **Frequency Band**. Peers do **not** need to match sample rates (e.g. 44.1 kHz, 48 kHz, and 96 kHz PCs interoperate seamlessly) or TX FEC profiles (receivers auto-detect all FEC profiles per packet).

### 2.2 Complex Baseband Processing

On the receiver, incoming mono audio at arbitrary native sample rate $F_s$ is:
1. Downconverted by $2 e^{-j 2\pi f_c t}$ to complex I/Q baseband.
2. Low-pass filtered via a **4th-order Butterworth IIR filter** ($f_{\text{cut}} = 1,050\text{ Hz}$, two cascaded biquads).
3. Fractionally decimated to an exact fixed baseband sample rate of **$F_{bb} = 4,000\text{ Hz}$**.

All 16 tones map to exact baseband frequencies $f_{bb,k} = -750 + 100k\text{ Hz}$, independent of the selected frequency band and sound card sample rate.

### 2.3 Dual-Chirp LFM Synchronization Preamble

Every packet begins with a **280 ms dual Linear Frequency Modulated (LFM) chirp preamble**:

```
|<-- 120 ms Chirp 1 -->|<-- 20 ms Gap -->|<-- 120 ms Chirp 2 -->|<-- 20 ms Gap -->| Symbol 0 ...
  Up: fc-750 -> fc+750      Silence        Down (Std) / Up (Ultra)    Silence
```

- Chirp sweep rate: $\mu = B / T = 1500 / 0.120 = 12,500\text{ Hz/s}$, time-bandwidth product $BT = 180$ (**+22.5 dB pulse-compression gain**).
- Both chirps apply a 5 ms raised-cosine fade-in/out envelope.
- **Mode Signaling via Chirp 2 Direction**:
  - **Up-Chirp + Down-Chirp**: Standard symbol timing ($T_{\text{sym}} = 20\text{ ms}$, used by `Max FEC` and `Fast FEC`).
  - **Up-Chirp + Up-Chirp**: Ultra Long-Range symbol timing ($T_{\text{sym}} = 40\text{ ms}$, used by `Ultra Long-Range`).
- **CFAR Detection & Frequency-Offset Estimation**:
  - The receiver correlates incoming baseband samples against unit-energy complex conjugate chirp templates over 480 samples (120 ms), normalized by local window energy (Constant False Alarm Rate).
  - For an Up + Down chirp pair with peak baseband indices $n_1, n_2$ (nominal spacing $D = 560$ samples = 140 ms), a carrier frequency offset $\Delta f$ shifts $n_1$ by $-\frac{\Delta f}{\mu} F_{bb}$ and $n_2$ by $+\frac{\Delta f}{\mu} F_{bb}$:
    - Exact frequency-offset-compensated preamble start: $n_{1,\text{true}} = \frac{n_1 + (n_2 - 560)}{2}$
    - Measured frequency offset: $\Delta f = \frac{n_2 - n_1 - 560}{2 F_{bb}} \cdot \mu$
  - This automatically compensates for PC crystal tolerances ($\pm 150\text{ ppm}$ at 19 kHz $\approx \pm 3\text{ Hz}$) and slight motion Doppler, while an early/late symbol-center tracker corrects sample-rate clock drift across long packets.

### 2.4 Symbol Timing & Orthogonal Windows

| Symbol Mode | $T_{\text{sym}}$ | TX Raised-Cosine Ramp | TX Flat Region | RX Integration Window | Raw Bit Rate |
|-------------|------------------|-----------------------|----------------|-----------------------|--------------|
| Standard (`Max`, `Fast`) | 20 ms (80 bb samples) | 4 ms rise / 4 ms fall | 12 ms | 10 ms (40 bb samples, 1 cycle of 100 Hz) | 200 bps (50 sym/s) |
| Ultra Long-Range | 40 ms (160 bb samples) | 6 ms rise / 6 ms fall | 28 ms | 20 ms (80 bb samples, 2 cycles of 100 Hz) | 100 bps (25 sym/s) |

Because the integration window is an exact integer multiple of $1 / \Delta f = 10\text{ ms}$, all 16 tones are mathematically orthogonal ($-\infty\text{ dB}$ inter-tone leakage).

### 2.5 Cyclic Gray Coding & Tone Hopping

Each 4-bit nibble $v \in \{0..15\}$ at symbol index $s$ (starting at $s=0$ for the first PHY header symbol) is mapped to tone index $k$:

$$k = \left(\text{Gray}_4(v) + H(s)\right) \bmod 16$$

where $\text{Gray}_4(v) = v \oplus (v \gg 1)$ and $H(s) \in \{0..15\}$ is a deterministic SplitMix64-based pseudorandom nibble sequence indexed by $s$. Because 4-bit Gray code is cyclic ($\text{Gray}_4(0) = \text{0000}$ and $\text{Gray}_4(15) = \text{1000}$ differ by 1 bit), cyclic shifting preserves 1-bit adjacency across all tone boundaries while whitening the spectrum and preventing constant-tone repetition.

### 2.6 Soft-Decision LLR Extraction

For each symbol $s$, the receiver evaluates coherent matched magnitudes $A_k$ at all 16 frequency-offset-corrected tones, un-hops and un-Grays to normalized amplitudes $\tilde{M}[v]$, and computes max-log-MAP bit Log-Likelihood Ratios for each bit $b \in \{3, 2, 1, 0\}$:

$$\text{LLR}_b = \max_{v : \text{bit}_b(v)=1} \tilde{M}[v] - \max_{v : \text{bit}_b(v)=0} \tilde{M}[v]$$

---

## 3. Forward Error Correction (FEC)

### 3.1 PHY Header (Always 12 Symbols)

Immediately following the preamble, a fixed 3-byte (24-bit) PHY Header describes the upcoming payload:

| Byte | Bits | Field | Description |
|------|------|-------|-------------|
| 0 | `[7:0]` | `payload_len` | Unencoded application frame length in bytes (`10..215`) |
| 1 | `[7:4]` | `version` | Protocol version (`1`) |
| 1 | `[3:2]` | `fec_profile` | `0` = Max FEC, `1` = Fast FEC, `2` = Ultra Long-Range |
| 1 | `[1:0]` | `reserved` | `0` |
| 2 | `[7:0]` | `hdr_crc8` | CRC-8/SMBUS (poly `0x07`, init `0x00`) over bytes 0..1 |

**Header Protection**:
- The 24 header bits are split into two 12-bit words and encoded using **Extended Binary Golay(24, 12)** (cyclic generator $g(x) = x^{11}+x^9+x^7+x^6+x^5+x+1 = \text{0xAE3}$ plus 1 overall even parity bit; verified exact $d_{\min} = 8$).
- The resulting 48 coded bits are matrix-interleaved ($4 \times 12$) across 12 symbols so any single erased symbol affects at most 1 bit per 12-bit quarter.
- At the receiver, each 24-bit word is decoded via **exact Soft-Decision Maximum Likelihood** search over all 4,096 codewords, then verified by `hdr_crc8`.

### 3.2 Payload Concatenated FEC Profiles

| Profile ID | Name | Outer FEC (Reed-Solomon) | Inner FEC ($K=7$ Conv) | Symbol Duration | Approx. Code Rate |
|------------|------|--------------------------|------------------------|-----------------|-------------------|
| `0` *(default)* | **Max FEC (Reliable)** | $RS(K+16, K)$ — fixes up to **8 byte errors** | Rate 1/2 Soft-Viterbi | 20 ms | ~0.31 – 0.42 |
| `1` | **Fast FEC** | $RS(K+12, K)$ — fixes up to **6 byte errors** | Rate 2/3 Punctured Soft-Viterbi | 20 ms | ~0.45 – 0.56 |
| `2` | **Ultra Long-Range** | $RS(K+32, K)$ — fixes up to **16 byte errors** | Rate 1/2 Soft-Viterbi | 40 ms | ~0.25 – 0.38 |

**Payload Encoding Pipeline**:
1. **Outer Reed-Solomon over $GF(2^8)$**: Primitive polynomial $p(x) = x^8 + x^4 + x^3 + x^2 + 1$ (`0x11D`), narrow-sense generator $g(x) = \prod_{i=0}^{P-1}(x - \alpha^i)$. Systematic encoding appends $P$ parity bytes ($K + P \le 255$). Decoded using **Berlekamp-Massey + Chien Search + Forney Algorithm** with full syndrome re-verification.
2. **Inner Convolutional Code ($K=7$, 64 states)**: Standard NASA/IEEE 802.11 polynomials $G_0 = 171_8$ (`0x79`) and $G_1 = 133_8$ (`0x5B`), $d_{\text{free}} = 10$, zero-terminated with 6 flush bits. Fast mode applies Rate-2/3 puncturing mask `[1, 1, 1, 0]`. Decoded with **Soft-Decision 64-State Viterbi** (traceback from state 0).
3. **Bit-Level Matrix Block Interleaver**: Coded bits (zero-padded to a multiple of 4) are written row-wise into an $R \times C$ matrix ($R = \max(8, \lceil \sqrt{N} \rceil)$) and read column-wise. This disperses both 4-bit symbol errors and multi-symbol acoustic burst noise (claps, coughs, keyboard strikes) well beyond the Viterbi constraint length $K=7$.

---

## 4. Application Frame Format (Data-Link Layer)

All multi-byte integers are **big-endian** (network byte order). Text fields are **UTF-8**.

```
+----------+----------+----------+-----------+----------+---------------+----------+---------------+---------+
| ver_type | node_id  |  msg_id  | frag_info | nick_len |  nick (UTF-8) | body_len |  body (UTF-8) |  crc16  |
|  1 byte  | 2 bytes  | 2 bytes  |  1 byte   |  1 byte  |  0..24 bytes  |  1 byte  | 0..160 bytes  | 2 bytes |
+----------+----------+----------+-----------+----------+---------------+----------+---------------+---------+
```

- **`ver_type`**: High nibble = protocol version (`1`); Low nibble = `PacketType`:
  - `1` (`CHAT`): Broadcast text message.
  - `2` (`PRESENCE`): Periodic room presence beacon (`body_len = 0`).
  - `3` (`LEAVE`): Graceful room departure notice.
  - `4` (`PING`): Room reachability probe (peers reply with `PONG` after random CSMA backoff).
  - `5` (`PONG`): Reply to `PING`.
- **`node_id`**: Random 16-bit session identifier (`0x1000..0xFFFE`) distinguishing peers even if nicknames collide.
- **`msg_id`**: 16-bit per-node message counter (seeded randomly at startup).
- **`frag_info`**: High nibble = `frag_index` (`0..15`); Low nibble = `frag_total - 1` (`0..15`). Messages exceeding 160 UTF-8 bytes are automatically split on UTF-8 codepoint / word boundaries into up to 16 sequential packets.
- **`crc16`**: **CRC-16/CCITT-FALSE** (polynomial `0x1021`, init `0xFFFF`) computed over all preceding bytes of the frame. No frame is ever displayed unless Reed-Solomon AND CRC-16 both pass.

---

## 5. Multi-User MAC & Full-Duplex Architecture

### 5.1 CSMA/CA (Listen-Before-Talk)
- The receiver continuously monitors ultrasonic band energy against an adaptive noise-floor estimator and active demodulator state.
- The acoustic channel is declared **BUSY** whenever a packet is being received or in-band ultrasonic SNR exceeds **+8 dB** (with 250 ms hangover).
- Before transmitting a queued packet, a client verifies the channel is idle. If busy, it waits until clear plus a uniform random backoff of **250 – 850 ms** (and 350 – 1,400 ms for auto-replies like `PONG` / `PRESENCE`) to prevent simultaneous collisions among multiple computers.

### 5.2 Full-Duplex Adaptive Echo Cancellation (NLMS AEC)
- Both Windows WASAPI Render (speakers) and Capture (microphone) streams remain open continuously.
- Samples sent to the speaker are downconverted into a complex baseband reference ring buffer (`4,000 Hz`).
- When a node transmits, the receiver automatically estimates the acoustic + OS round-trip echo delay (0 – 200 ms, refined to 0.25 ms accuracy) via normalized cross-correlation, initializes a broadband complex echo gain in one shot, and runs a focused **5-tap fractional-delay complex NLMS adaptive filter** with double-talk freeze protection to subtract its own linear speaker echo (~30+ dB ERLE in simulation), allowing reception of remote peers even while transmitting.
- Independently of AEC, every node maintains a 256-entry deduplication ring buffer keyed by `(node_id, msg_id, frag_index)` so self-echoes and re-hears are never printed twice (unless **Loopback Self-Test** mode is enabled for single-PC testing).

---

## 6. Verified Simulation Performance

Automated test results (`build/modem_tests.exe`, 48 kHz / 44.1 kHz):

| Test Scenario | Result |
|---------------|--------|
| Golay(24, 12) minimum Hamming distance | Exact $d_{\min} = 8$ across all 4,095 non-zero codewords |
| Reed-Solomon GF(256) parity 12 / 16 / 32 | Corrects exact max 6 / 8 / 16 random byte errors |
| Concatenated Interleaver + Rate-1/2 Viterbi + RS-16 | 100% recovery at ~12% raw channel BER |
| Clean loopback across all 4 bands × 3 FEC profiles | 12 / 12 pass |
| Cross-sample-rate interoperability (44.1 kHz ↔ 48 kHz) | Pass both directions |
| Heavy AWGN (`-10 dB` fullband SNR, Max FEC) | Pass (0 residual errors) |
| Extreme AWGN (`-14 dB` fullband SNR, Ultra Long-Range) | Pass (0 residual errors) |
| Office room multipath reverb (5-tap, 19 ms echo tail) + `-4 dB` AWGN | Pass |
| Standing-wave fading (3 deep ultrasonic notches) + `-4 dB` AWGN | Pass |
| Loud impulse burst noise (150 ms, +12 dB clap mid-packet) | Pass |
| PC crystal clock drift (+150 ppm) + `-4 dB` AWGN | Pass |
| Audible band leakage (100 Hz – 15.5 kHz) | **-115.3 dB** below ultrasonic carrier |
| Full-duplex simultaneous TX + RX with NLMS AEC | **37.6 dB peak ERLE**; quieter remote peer decoded cleanly (`SNR 53.4 dB`) |
