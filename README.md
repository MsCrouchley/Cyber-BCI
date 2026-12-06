# Cyber-BCI: Implant-to-Cursor Neural Telemetry Simulator (C++20)

[![C++ CI](https://github.com/MsCrouchley/Cyber-BCI/actions/workflows/ci.yml/badge.svg)](https://github.com/MsCrouchley/Cyber-BCI/actions/workflows/ci.yml)

A deterministic, zero-allocation **C++20** simulation of an intracortical Brain-Computer Interface (BCI) on-chip signal-processing and telemetry pipeline—modeled on the real engineering constraints of high-channel-count wireless implants like **Neuralink's N1**.

> **Why this project exists:** An N1-class implant samples **1,024 electrodes at ~20 kHz (10-bit ADC)**—generating **204.8 Mbps** of raw neural data. Bluetooth Low Energy (BLE) only offers ~1–2 Mbps practical throughput, and transmitting raw waveforms would rapidly drain battery and heat cortical tissue. Real implantable BCIs solve this with **on-chip DSP, spike detection, and bit-packed compression** inside strict real-time latency and SRAM budgets.

---

## Architecture

```text
Raw Multi-Channel ADC Stream (20 kHz, 10-bit, up to 1,024 ch = 204.8 Mbps)
        │
        ▼
┌────────────────────────────────────────────────────────────────────┐
│  PHASE 1 — ON-CHIP FIRMWARE PIPELINE (C++20, Zero Heap Allocs)     │
│   1. Cascaded 2nd-order IIR Biquad Bandpass (300 Hz – 6,000 Hz)    │
│   2. Online Adaptive RMS Noise Floor + Negative-Threshold Detector │
│   3. 20 ms Binned 4-Bit Saturating Spike Packing + CRC-16 Frame    │
└──────────────────────────────────┬─────────────────────────────────┘
                                   │  211.2 kbps (~970x compression)
                                   │  [Phase 2: AEAD + authenticated sequence numbers]
                                   ▼
┌────────────────────────────────────────────────────────────────────┐
│  HOST RECEIVER — LinkMonitor (C++20)                               │
│   CRC check -> replay rejection -> sequence-gap / loss accounting  │
└────────────────┬───────────────────────────────────┬───────────────┘
                 ▼                                   ▼
┌────────────────────────────────┐  ┌────────────────────────────────┐
│ HOST DIAGNOSTICS (tools/)      │  │ PHASE 3 (Planned) — DECODER    │
│  Median/MAD electrode screen   │  │  Unpack spike frames ->        │
│  -> xAI Grok triage report     │  │  Kalman / Ridge velocity       │
│  (fault cause, link risk)      │  │  decoder -> 2D cursor          │
└────────────────────────────────┘  └────────────────────────────────┘
```

---

## Key Engineering Highlights

- **Zero heap allocations in the real-time hot path:** `NeuralPipeline<NumChannels>` stores all filter states, noise estimators, and frame accumulators in fixed-capacity `std::array` containers (`85 KB` total RAM for 1,024 channels).
- **Realistic extracellular signal chain:** Rejects slow local field potentials (<300 Hz) and high-frequency thermal noise (>6 kHz) via Transposed Direct Form II biquad filters, then detects negative-going action potentials using an outlier-resistant online RMS estimator with 1.5 ms refractory blanking.
- **BLE-ready binary telemetry protocol:** Packs two 4-bit saturating spike counts `[0..15]` per byte per 20 ms bin (50 Hz decoding frames), framed with a little-endian header, monotonic sequence number (Phase 2 replay-protection hook), and CRC-16/CCITT-FALSE integrity check.
- **Grok-powered fault triage (host side):** `--inject-faults` simulates broken, noisy, and artifact-prone electrodes plus corrupted, dropped, and replayed radio packets; [`tools/grok_triage.py`](tools/grok_triage.py) has the xAI Grok API diagnose them from aggregate health metrics and scores the diagnosis against hidden ground truth. On the first live run, Grok classified all 4 faulty channels correctly with no false alarms. [Details below](#grok-telemetry-triage-host-side-diagnostics).
- **Verified with unit tests & CI:** C++ tests cover frequency response, refractory blanking, nibble packing, CRC bit-flip detection, end-to-end spike recall, replay rejection, fault fingerprints, and cross-platform fault determinism; offline Python tests cover the triage tool with the API mocked. GitHub Actions runs both on Linux and macOS.

---

## Sample Benchmark Output

Measured on Apple Silicon (clang++ `-O2`, single core, 1.0 s simulated @ 20 kHz):

| Configuration | Firmware RAM | Raw 10-bit Bitrate | Compressed Telemetry | Compression | BLE (1 Mbps) Usage | Mean 20 ms Frame Latency |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| **64-ch Prototype** | 5.35 KB | 12.80 Mbps | 19.20 kbps | **666.7x** | 1.92% | ~56 µs (358x real-time) |
| **1,024-ch N1 Scale** | 85.04 KB | 204.80 Mbps | 211.20 kbps | **969.7x** | 21.12% | ~1.04 ms (19.3x real-time) |

---

## Grok Telemetry Triage (Host-Side Diagnostics)

A real implant fails in ways a benchmark never shows: electrodes break or scar over, the radio link corrupts and drops frames, and anyone nearby can record and replay traffic. This layer simulates those failures, then uses the **xAI Grok API** on the host to diagnose them.

```bash
export XAI_API_KEY="..."   # create one at console.x.ai
make triage                # 64-ch run with faults -> Grok report

# Same thing, spelled out:
./bin/cyber_bci_sim --ch64-only --json --inject-faults | python3 tools/grok_triage.py

# No key? Print the exact request body without sending anything:
make triage-dry-run
```

**How it is designed**

- **Firmware stays offline.** No network or LLM code exists anywhere near the real-time pipeline. The simulator prints JSON after the run; the triage tool reads it on the host.
- **Code detects, Grok diagnoses.** A median/MAD outlier screen picks suspicious electrodes. Grok gets their numbers plus link, latency, and bandwidth metrics, then explains the likely physical cause of each anomaly, separates accidental corruption from possible attacks, and recommends next steps.
- **Structured, checkable output.** Requests use `response_format: json_schema` with `strict: true`, so every flagged channel gets exactly one label from a fixed set (`open_circuit`, `high_noise`, `artifact`, `normal_variation`, `unknown`).
- **Blind and scored.** The simulator's ground truth is stripped before the request is built, then used afterwards to report how many faulty channels Grok classified correctly.
- **Data minimization.** Only aggregate device-health metrics leave the machine (about 7 KB for 64 channels): no raw samples or spike trains. The tool uses only the Python standard library.

**What the default fault scenario looks like** (`--fault-seed 1337`, 64 channels, measured on Apple Silicon):

| Channel | Noise RMS (µV) | Spike rate (Hz) | Injected fault (hidden from Grok) |
| --- | ---: | ---: | --- |
| 3, 51 | 2.00 | 0.0 | `open_circuit`: noise pinned at the detector's 2.0 µV clamp |
| 4 | 35.42 | 1.1 | `high_noise`: threshold rises with the noise, burying spikes |
| 47 | 23.41 | 366.3 | `artifact`: 400 Hz non-neural pulse train |
| *array median* | *8.83* | *22.8* | |

On the link, 4 of 50 frames fail CRC and 2 replayed frames are rejected by the host's sequence check. The outlier screen flags exactly the faulty channels here (4 of 64) and on the 1,024-channel run (64 of 1,024), with no false positives.

**Live result** (`make triage` with `grok-4.7`, run on 2026-12-06):

- **Diagnosis: 4/4 faulty channels classified correctly** (open_circuit 2/2, high_noise 1/1, artifact 1/1), with 0 misclassified, 0 missed, and 0 false alarms. Grok never saw the injected faults; the tool scored its answer afterwards.
- **Link reasoning:** Grok reconciled the counters on its own (52 received = 46 accepted + 4 CRC failures + 2 replay rejections), attributed the missing frames to bit errors rather than tampering, and pointed out that the sequence check, not the CRC, stopped the replays, and that CRC-16 cannot stop a forged frame with a fresh sequence number.
- **Cost:** one request, 3,096 prompt + 1,218 completion tokens.

This is a single run. Model output can vary between runs, which is why the tool scores every run against ground truth.

<details>
<summary>Full live report</summary>

```text
Cyber-BCI Grok Triage: Standard Implant Prototype (64 ch, 1.00 s)
=================================================================
Status: DEGRADED    Model: grok-4.7    Flagged channels: 4/64

Four of 64 channels were flagged and the link accepted 46 of 50 frames, so status is
degraded. Channels 3 and 51 sit on the 2.0 uV clamp with zero spikes, channel 4 has a
35.42 uV floor and a 1.1 Hz rate, and channel 47 combines 23.41 uV noise with a 366.3 Hz
rate. Realtime headroom and BLE use remain nominal; CRC-16 alone cannot authenticate or
encrypt the link.

Electrode findings
  [HIGH] open_circuit: ch 3, 51
      Evidence: Channels 3 and 51 both report noise_rms_uv 2.0, equal to
      noise_floor_clamp_uv, with noise_robust_z -10.4 against a median of 8.83 uV (MAD
      0.28). Both have spike_rate_hz 0.0 (rate_robust_z -2.8) and saturated_bins 0, and
      both were screened for noise_low and rate_low. That is the open-lead pattern:
      input at or below amplifier noise, clamped, and no threshold crossings.
      Action:   Exclude channels 3 and 51 from rate and noise summaries in this
      simulator run until a connection check is recorded.
  [HIGH] high_noise: ch 4
      Evidence: Channel 4 noise_rms_uv is 35.42 (noise_robust_z 40.6) versus median 8.83
      uV, while spike_rate_hz is 1.1 (rate_robust_z -2.7) with saturated_bins 0. Screen
      reasons are noise_high and rate_low. A 4.5-sigma threshold tracking that elevated
      RMS would suppress ordinary spikes, which fits a raised broadband floor rather
      than extra transient crossings.
      Action:   Hold channel 4 out of neural rate estimates and check the simulator
      impedance and EMI model for this site.
  [HIGH] artifact: ch 47
      Evidence: Channel 47 combines noise_rms_uv 23.41 (noise_robust_z 22.3) with
      spike_rate_hz 366.3 (rate_robust_z 42.1) versus a median rate of 22.8 Hz (p90
      35.9). saturated_bins is 0, so 366.3 Hz is below the 15-count frame cap and the
      1.5 ms refractory ceiling. The rate rose sharply despite an adaptive threshold,
      which indicates non-neural transients rather than a high-impedance floor.
      Action:   Mark channel 47 as artifact for this 1.0 s window and align its
      crossings with simulated motion, stimulation, or crosstalk before further use.

Link & security findings
  [WARNING] Accidental frame corruption and loss
      Evidence: Of 50 expected frames, 46 were accepted, crc_failures is 4, and
      frames_missing is 4, so the CRC losses account for every missing frame.
      sequence_gaps is 3, so at least one gap covers more than one frame, and
      other_decode_errors is 0. On-chip detections were 1795 versus 1655 decoded from
      accepted frames.
      Security: CRC-16/CCITT-FALSE can detect these accidental bit errors, subject to
      rare collisions, but it cannot authenticate the sender, provide confidentiality,
      or detect an intentional edit that recomputes a valid CRC. Matching CRC-failure
      and missing-frame counts fit corruption, not proof of tampering.
      Action:   Log the rejected frames in the simulator and do not treat CRC passage as
      proof a frame is genuine.
  [WARNING] Duplicate or replayed sequence numbers
      Evidence: packets_received is 52 against 50 expected frames, and replay_rejections
      is 2, which accounts for the excess after 4 CRC failures (52 - 4 - 2 = 46
      accepted). Those two packets were rejected because their sequence numbers were not
      newer than the last accepted frame.
      Security: The monotonic sequence check, not CRC, stopped these duplicates. CRC-
      only protection cannot tell a benign retransmission from a replay, and it cannot
      stop a forged frame that carries a fresh sequence number and a recomputed CRC.
      Action:   Record the rejected sequence numbers and add authentication before
      relying on this link outside the educational simulator.

Real-time budget
  Mean latency is 50.2 us, with p99 and max both 59.1 us, against a 20000 us deadline,
  headroom 398.2x, and deadline_misses 0. The realtime path is nominal.
Bandwidth
  Telemetry is 19200 bps against 12800000 raw bps (compression 666.7x), using 1.92% of
  the 1000000 bps BLE budget. Firmware reports 48-byte packets and 0 heap allocations in
  the hot loop. Bandwidth is not limiting.

Next steps
  1. Drop channels 3 and 51 from aggregate neural metrics until an open-circuit check is
  recorded in the simulator.
  2. Review channel 4 as a high-noise site and channel 47 as an artifact source using
  only this telemetry.
  3. Reconcile the 4 CRC failures, 3 sequence gaps, and 140 undecoded spikes (1795 on-
  chip versus 1655 accepted).
  4. Investigate the 2 replay rejections as possible duplicates or replays, and do not
  rely on CRC-16 for authentication or confidentiality.

Ground-truth check (simulation only; hidden from Grok)
  4/4 faulty channels classified correctly, 0 flagged with the wrong type, 0 missed, 0
  false alarms.
  By type: open_circuit 2/2, high_noise 1/1, artifact 1/1

Tokens: prompt 3096, completion 1218

Educational simulation only. Not for clinical or diagnostic use.
```

</details>

| Option | Purpose |
| --- | --- |
| `--model ID` / `XAI_MODEL` | Grok model (default `grok-4.7`) |
| `--run N` | Triage only run N (default: every run in the input) |
| `--format json` | Machine-readable output: Grok's findings, token usage, and ground-truth score |
| `--dry-run` | Print the request body and endpoint, send nothing, need no key |
| `--fault-seed N` (simulator) | Generate a different but reproducible fault scenario |

See [docs/ARCHITECTURE.md §5](docs/ARCHITECTURE.md#5-host-side-diagnostics-fault-injection-link-monitor--grok-triage) for the fault model, link monitor, and a detector weakness this work uncovered.

---

## Quick Start

### Build & Run with `make` (Zero External Dependencies)

```bash
make all
make test
make run
```

Or run targeted benchmarks:

```bash
./bin/cyber_bci_sim --ch64-only --duration 2.0
./bin/cyber_bci_sim --n1-only --duration 1.0
./bin/cyber_bci_sim --ch64-only --inject-faults        # simulate implant & link faults
./bin/cyber_bci_sim --json --inject-faults             # machine-readable telemetry
```

### Build & Test with CMake

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
./build/cyber_bci_sim
```

---

## Project Layout

```text
.
├── CMakeLists.txt                       # C++20 CMake + CTest build
├── Makefile                             # Zero-dependency local build
├── .github/workflows/ci.yml             # Cross-platform CI (Linux + macOS)
├── docs/
│   └── ARCHITECTURE.md                  # DSP design, wire format, diagnostics, Phase 2/3
├── include/cyber_bci/
│   ├── config.hpp                       # Implant hardware & timing constants
│   ├── biquad_filter.hpp                # Zero-alloc TDF-II biquad bandpass filter
│   ├── spike_detector.hpp               # Adaptive RMS threshold + refractory detector
│   ├── packet_encoder.hpp               # 4-bit bit-packed telemetry + CRC-16
│   ├── neural_simulator.hpp             # Synthetic LFP + noise + biphasic spike generator
│   ├── pipeline.hpp                     # Fixed-capacity N-channel real-time pipeline
│   ├── fault_injector.hpp               # Test bench: electrode & radio-link fault models
│   └── link_monitor.hpp                 # Host receiver: CRC, replay rejection, gap counting
├── src/
│   └── main.cpp                         # CLI benchmark, ASCII raster, --json, --inject-faults
├── tests/
│   └── test_pipeline.cpp                # Unit & end-to-end verification suite
└── tools/
    ├── grok_triage.py                   # Host-side Grok API fault triage (stdlib only)
    └── test_grok_triage.py              # Offline tests with the API mocked
```

---

## Roadmap

- [x] **Phase 1 — On-Chip DSP & Compression (Current):** Zero-allocation 300–6000 Hz bandpass filter, adaptive spike detector, 4-bit packed binary telemetry + CRC-16, 64-ch & 1,024-ch benchmarks, unit tests, and CI.
- [x] **Host Diagnostics & Grok Triage:** Electrode and radio-link fault injection, a host link monitor with replay rejection and loss accounting, JSON telemetry output, and an xAI Grok triage tool with blind ground-truth scoring.
- [ ] **Phase 2 — Embedded Security Layer:** Add lightweight AEAD encryption (ChaCha20-Poly1305 or ASCON) using header `flags` bit 0 and monotonic `sequence_number` for replay defense, benchmark encryption overhead on the 20 ms budget, and write a STRIDE threat model aligned with FDA medical device cybersecurity guidance.
- [ ] **Phase 3 — Neural Decoder Bridge:** Stream decrypted spike packets over a local socket to a Ridge / Kalman filter cursor decoder trained on public intracortical motor-cortex datasets (e.g., `MC_Maze` / DANDI Archive) with live 2D cursor visualization.
- [ ] **Phase 4 — Bare-Metal Hardware Port:** Port the core DSP + packetizer headers onto an ESP32 / RP2040 / STM32 microcontroller using fixed-point arithmetic and shared filter coefficients.

---

## What I Learned

- **Why on-chip spike detection is mandatory:** Even before considering power and thermal limits, raw 1,024-channel waveforms exceed BLE bandwidth by ~200x; binning 4-bit spike counts over 20 ms windows cuts bitrate by ~970x while preserving full firing-rate fidelity for motor decoding.
- **Outlier-resistant noise estimation matters:** Updating a naive RMS estimator on raw spike peaks inflates the noise threshold and causes missed detections during bursts; gating variance updates with a refractory window keeps recall near 100%.
- **Deterministic memory layout:** Avoiding dynamic allocation inside the sample loop makes execution predictable and directly portable to embedded MCUs.

---

## License & Disclaimer

Licensed under the [MIT License](LICENSE). This project is an educational firmware and signal-processing simulation only and is **not** intended for clinical, diagnostic, or medical use.
