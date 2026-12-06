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
- **Replay Protection:** The host receiver rejects any packet whose `sequence_number` is not newer than the last accepted one. This check already runs on the host in `link_monitor.hpp` (see §5), but until Phase 2 authenticates the header an attacker can forge a valid CRC with a future sequence number, so today it only stops naive replays.
- **Threat Model:** Phase 2 will add `docs/THREAT_MODEL.md` covering STRIDE analysis for wireless implant telemetry (eavesdropping on motor intent, packet injection/spoofing, denial-of-sleep battery drain, and firmware downgrade attacks) referencing FDA premarket cybersecurity guidance.

---

## 4. Planned Phase 3 Decoding Bridge (ML / Neuroscience)

Because each 20 ms telemetry frame directly yields an $N$-dimensional binned firing-rate vector $\mathbf{r}_t \in \{0..15\}^N$, the decrypted host output plugs straight into standard closed-loop BCI motor decoders:
- **Baseline:** Linear Wiener / Ridge regression mapping recent firing-rate history to 2D cursor velocity $(v_x, v_y)$.
- **Classic Gold Standard:** Steady-state **Kalman Filter** smoothing kinematic cursor state from noisy neural observations.
- **Validation Datasets:** Public intracortical motor-cortex recordings such as `MC_Maze` (Neural Latents Benchmark / DANDI Archive).

---

## 5. Host-Side Diagnostics: Fault Injection, Link Monitor & Grok Triage

A chronic implant fails in the field in ways a benchmark never shows: electrodes break or scar over, the radio link drops and corrupts frames, and someone nearby may be recording and replaying traffic. This layer simulates those failures and diagnoses them on the host, **without adding anything to the firmware hot loop.**

```text
cyber_bci_sim --inject-faults --json
┌────────────────────────────────────────────────────────┐
│ NeuralSignalSimulator                                  │
│   ├─► ElectrodeFaultInjector   test bench only         │
│   ├─► NeuralPipeline           firmware: timed, pure   │
│   ├─► LinkFaultInjector        corrupt / drop / replay │
│   └─► LinkMonitor              host: CRC, replay, gaps │
└────────────────────────────┬───────────────────────────┘
                             │ JSON (cyber-bci.telemetry.v1)
                             ▼
tools/grok_triage.py
┌────────────────────────────────────────────────────────┐
│ 1. Strip ground_truth            blind evaluation      │
│ 2. Median/MAD outlier screen     deterministic         │
│ 3. Grok: likely cause, link risk, next steps           │
│    (strict JSON-schema output)                         │
│ 4. Score the diagnosis against ground truth            │
└────────────────────────────────────────────────────────┘
```

### Fault model (`fault_injector.hpp`, test bench only)

| Fault | Physical cause it models | Fingerprint the host sees |
| --- | --- | --- |
| `open_circuit` | Broken lead or delaminated electrode site | Noise estimate pinned at the 2.0 µV clamp, 0 Hz firing |
| `high_noise` | Impedance rise or electromagnetic pickup (+45 µV RMS) | Noise floor ~3.5–4x the array median, firing collapses because the adaptive threshold rises with it |
| `artifact` | Movement, stimulation, or crosstalk (400 Hz pulse train starting at 100 ms) | Firing rate ~16x the array median (~370 Hz), noise moderately elevated |
| Link: corrupt | RF bit error (one bit flipped) | CRC failure, then a sequence gap |
| Link: drop | Interference or out of range | Sequence gap with no CRC failure |
| Link: replay | Eavesdropper re-sends an earlier captured frame | Replay rejection (stale sequence number) |

The fault mix scales with array size (N/32 open-circuit, N/64 high-noise, N/64 artifact). Channels are chosen with a hand-written Fisher-Yates shuffle over raw `std::mt19937` output, because `std::shuffle` and the `<random>` distributions are implementation-defined. The same `--fault-seed` therefore produces the same scenario on macOS (libc++) and Linux (libstdc++), and a unit test checks this on both CI runners.

### Link monitor (`link_monitor.hpp`, host side)

Every arriving frame is decoded and CRC-checked, then its sequence number is compared with the next expected one: older or equal is rejected as a replay, and newer opens a gap that counts the missing frames. A CRC-failed frame also produces a gap, so the host cannot tell a drop from a corruption by gaps alone. It has to combine `frames_missing` with `crc_failures`, which is exactly the kind of reasoning the triage step is asked to do.

### Why Grok sits where it does

- **Firmware stays deterministic and offline.** No network or LLM code exists anywhere near `pipeline.hpp`. The triage tool reads JSON after the run.
- **Code detects, the model diagnoses.** A median/MAD modified z-score (|z| > 3.5, or firing below 20% of the median, or any saturated bins) picks the suspicious channels. Grok receives those channels' numbers plus link, latency, and bandwidth metrics, and explains the likely physical cause of each anomaly, separates accidental corruption from possible adversarial activity, and recommends next steps.
- **Structured output.** The request uses Chat Completions with `response_format: json_schema` (`strict: true`), so the answer is machine-checkable: every flagged channel must get exactly one label from a fixed set.
- **Blind, scored evaluation.** The simulator's `ground_truth` block is removed before the request is built, then used afterwards to report how many faulty channels Grok classified correctly, misclassified, or missed, plus any false alarms.
- **Data minimization.** Only aggregate device-health metrics leave the machine (about 7 KB for 64 channels, 24 KB for 1,024): no raw samples, spike trains, or per-frame data. Neural data is sensitive even in simulation, so the habit matters.

### Known limitation found while building this

The spike detector's 10 ms warmup estimates the initial noise floor **without outlier rejection**. When the artifact pulse train was present from t = 0, it inflated that first estimate to ~109 µV, the 3σ gate then let the pulses keep the estimate high, and the channel looked like a *high-noise* channel instead of a hyperactive one. Starting artifacts at 100 ms models realistic onset, but a hardened detector should use a robust warmup estimate (median absolute deviation over the warmup window) so a channel that is faulty at power-on is still classified correctly.

### JSON telemetry format (`cyber-bci.telemetry.v1`)

`cyber_bci_sim --json` prints one document with `implant_config` and a `runs` array. Each run has `firmware`, `realtime`, `bandwidth`, `link`, `spikes`, per-channel `channels` arrays (`noise_rms_uv`, `spike_rate_hz` from accepted frames, `saturated_bins`), and a simulation-only `ground_truth` object (`spikes_injected`, `fault_injection`). Per-channel noise is read from the detectors at the end of the run; on a real implant it would arrive in a low-rate housekeeping frame.
