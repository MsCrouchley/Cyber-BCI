# Architecture & Technical Notes

This document explains the signal-processing math, binary telemetry wire format, real-time constraints, and planned security/decoding extensions in **Cyber-BCI**.

---

## 1. Signal Chain Design (On-Chip DSP)

Extracellular intracortical electrodes capture a superposition of:

1. **Slow electrode drift & Local Field Potentials (LFPs):** 0.1–200 Hz, often 50–500 µV.
2. **Background neural & thermal noise:** broadband, typically 8–15 µV RMS.
3. **Single-/multi-unit action potentials (spikes):** sharp biphasic waveforms lasting ~1 ms, concentrated in the **300 Hz – 6,000 Hz** band, with negative depolarization peaks typically between -50 µV and -150 µV.

### Bandpass Filter (`biquad_filter.hpp`)
- Implemented as a cascade of a **2nd-order Butterworth high-pass (300 Hz)** and a **2nd-order Butterworth low-pass (6,000 Hz)** at `fs = 20 kHz`.
- Uses **Transposed Direct Form II (TDF-II)** for improved numerical stability in single-precision float with only 2 state registers (`z1`, `z2`) per biquad.
- **Embedded optimization note (Phase 4):** Because all channels share identical filter coefficients, storing one shared `BiquadCoeffs` pair and keeping only 4 floats (or Q15 fixed-point integers) of state per channel cuts filter SRAM by >60% on bare-metal microcontrollers.

### Adaptive Spike Detector (`spike_detector.hpp`)
- Estimates background noise variance $\sigma^2$ online with an exponential moving average (EMA) after a 10 ms (`200`-sample) warmup window.
- Triggers a spike event when $x[n] < -4.5\sigma$, immediately entering a **1.5 ms (`30`-sample) refractory blanking period** to prevent double-counting the trough or positive rebound of a single action potential.
- Samples exceeding $3\sigma$ are excluded from variance updates so high-rate neuronal bursts do not artificially raise the noise floor.

---

## 2. Telemetry Wire Protocol (`packet_encoder.hpp`)

Every **20 ms** (`400` samples @ 20 kHz -> `50` frames/sec), accumulated spike counts are serialized into a fixed-length, little-endian binary frame:

| Byte Offset | Field | Type | Description |
| --- | --- | --- | --- |
| `0..1` | `magic` | `uint8[2]` | Fixed sync bytes `0xCB, 0x01` |
| `2` | `version` | `uint8` | Protocol version (`1`) |
| `3` | `flags` | `uint8` | Bit 0 (`0x01`) reserved for Phase 2 AEAD encryption |
| `4..7` | `sequence_number` | `uint32 LE` | Monotonic frame counter (replay-protection nonce input) |
| `8..11` | `timestamp_us` | `uint32 LE` | Microsecond timestamp at frame start |
| `12..13` | `num_channels` | `uint16 LE` | Number of encoded channels ($N$) |
| `14 .. 14+ceil(N/2)-1` | `payload` | `uint8[]` | Two 4-bit saturating spike counts `[0..15]` per byte |
| `last 2 bytes` | `crc16` | `uint16 LE` | CRC-16/CCITT-FALSE over header + payload |

### Why 4-Bit Saturating Spike Counts?
With a 1.5 ms refractory period, a single neuron channel can physically emit at most ~13 spikes in a 20 ms bin. Packing counts into **4 bits (`0..15`)** preserves virtually all biological firing-rate information while slashing 1,024-channel payload size to **512 bytes/frame** (**211.2 kbps total** vs. **204.8 Mbps raw**, a **~970x reduction**).

---

## 3. Planned Phase 2 Security Hooks (Cybersecurity)

The Phase 1 wire header intentionally prepares for Phase 2 without breaking framing:
- **Confidentiality & Integrity (AEAD):** Setting `flags |= 0x01` will authenticate the plaintext header as Associated Data (AAD) and encrypt the `payload` with **ChaCha20-Poly1305** or **ASCON-128** (replacing or augmenting the 2-byte CRC with a 16-byte authentication tag, adding only +5.6 kbps at 50 Hz).
- **Replay Protection:** The host receiver tracks `last_valid_sequence_number` and rejects any packet with `sequence_number <= last_valid_sequence_number`.
- **Threat Model:** Phase 2 will add `docs/THREAT_MODEL.md` covering STRIDE analysis for wireless implant telemetry (eavesdropping on motor intent, packet injection/spoofing, denial-of-sleep battery drain, and firmware downgrade attacks) referencing FDA premarket cybersecurity guidance.

---

## 4. Planned Phase 3 Decoding Bridge (ML / Neuroscience)

Because each 20 ms telemetry frame directly yields an $N$-dimensional binned firing-rate vector $\mathbf{r}_t \in \{0..15\}^N$, the decrypted host output plugs straight into standard closed-loop BCI motor decoders:
- **Baseline:** Linear Wiener / Ridge regression mapping recent firing-rate history to 2D cursor velocity $(v_x, v_y)$.
- **Classic Gold Standard:** Steady-state **Kalman Filter** smoothing kinematic cursor state from noisy neural observations.
- **Validation Datasets:** Public intracortical motor-cortex recordings such as `MC_Maze` (Neural Latents Benchmark / DANDI Archive).
