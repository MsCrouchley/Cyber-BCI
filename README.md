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
- **Grok-powered fault triage (host side):** `--inject-faults` simulates broken, noisy, and artifact-prone electrodes plus corrupted, dropped, and replayed radio packets; [`tools/grok_triage.py`](tools/grok_triage.py) has the xAI Grok API diagnose them from aggregate health metrics and scores the diagnosis against hidden ground truth. [Details below](#grok-telemetry-triage-host-side-diagnostics).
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

<!-- Paste the output of `make triage` from your first live run here as a sample report. -->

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
