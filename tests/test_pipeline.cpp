#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <numbers>
#include <optional>
#include <span>
#include <vector>

#include "cyber_bci/biquad_filter.hpp"
#include "cyber_bci/config.hpp"
#include "cyber_bci/fault_injector.hpp"
#include "cyber_bci/link_monitor.hpp"
#include "cyber_bci/neural_simulator.hpp"
#include "cyber_bci/packet_encoder.hpp"
#include "cyber_bci/pipeline.hpp"
#include "cyber_bci/spike_detector.hpp"

namespace {

int g_failures = 0;

#define CHECK(expr)                                                                         \
    do {                                                                                    \
        if (!(expr)) {                                                                      \
            std::cerr << "  [FAIL] " << __func__ << ":" << __LINE__ << " -> " #expr << "\n"; \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (false)

float measure_sine_gain(cyber_bci::SpikeBandpassFilter filter, float freq_hz, float fs_hz) {
    filter.reset();
    float peak_out = 0.0f;
    constexpr int kTotalSamples = 4000;
    constexpr int kMeasureStart = 2000;  // measure steady-state amplitude
    for (int n = 0; n < kTotalSamples; ++n) {
        const float x = std::sin(2.0f * std::numbers::pi_v<float> * freq_hz *
                                 static_cast<float>(n) / fs_hz);
        const float y = filter.process(x);
        if (n >= kMeasureStart) {
            peak_out = std::max(peak_out, std::abs(y));
        }
    }
    return peak_out;
}

void test_bandpass_frequency_response() {
    cyber_bci::SpikeBandpassFilter filter(cyber_bci::ImplantConfig::kSampleRateHz,
                                          cyber_bci::ImplantConfig::kBandpassLowHz,
                                          cyber_bci::ImplantConfig::kBandpassHighHz);

    const float gain_lfp_10hz =
        measure_sine_gain(filter, 10.0f, cyber_bci::ImplantConfig::kSampleRateHz);
    const float gain_passband_1500hz =
        measure_sine_gain(filter, 1500.0f, cyber_bci::ImplantConfig::kSampleRateHz);
    const float gain_high_9000hz =
        measure_sine_gain(filter, 9000.0f, cyber_bci::ImplantConfig::kSampleRateHz);

    CHECK(gain_lfp_10hz < 0.01f);        // >40 dB rejection of 10 Hz LFP drift
    CHECK(gain_passband_1500hz > 0.90f); // passband action potential frequencies preserved
    CHECK(gain_high_9000hz < 0.15f);     // strong attenuation near Nyquist
}

void test_spike_detector_threshold_and_refractory() {
    cyber_bci::SpikeDetectorConfig cfg{};
    cfg.threshold_sigma = 4.5f;
    cfg.warmup_samples = 100;
    cfg.refractory_samples = 30;
    cyber_bci::SpikeDetector det(cfg);

    // Feed steady +/-10 uV square-wave background during warmup -> RMS = 10 uV
    for (int i = 0; i < 100; ++i) {
        const float v = (i % 2 == 0) ? 10.0f : -10.0f;
        CHECK(!det.process(v));
    }
    CHECK(det.is_warmed_up());
    CHECK(std::abs(det.estimated_noise_rms_uv() - 10.0f) < 0.5f);

    // Sub-threshold deflection (-30 uV > -45 uV) should not trigger
    CHECK(!det.process(-30.0f));

    // Suprathreshold negative spike (-90 uV < -45 uV) triggers exactly once
    CHECK(det.process(-90.0f));
    // Immediate consecutive samples within 30-sample refractory must be blanked
    for (int i = 0; i < 30; ++i) {
        CHECK(!det.process(-95.0f));
    }
    // After refractory expires, next spike should detect again
    CHECK(det.process(-90.0f));
}

void test_packet_roundtrip_and_saturation() {
    constexpr std::size_t kChannels = 15;  // odd channel count tests nibble padding
    std::array<std::uint8_t, kChannels> counts{0, 1, 2, 3, 4, 5, 14, 15, 22, 99, 0, 7, 8, 12, 16};

    cyber_bci::TelemetryHeader tx{};
    tx.version = cyber_bci::TelemetryHeader::kProtocolVersion;
    tx.flags = 0;
    tx.sequence_number = 0x12345678U;
    tx.timestamp_us = 0x00ABCDEFU;
    tx.num_channels = kChannels;

    std::array<std::uint8_t, cyber_bci::telemetry_packet_size(kChannels)> buf{};
    const std::size_t written = cyber_bci::encode_telemetry_packet(tx, counts, buf);
    CHECK(written == buf.size());

    cyber_bci::TelemetryHeader rx{};
    std::array<std::uint8_t, kChannels> decoded{};
    const auto err = cyber_bci::decode_telemetry_packet(buf, rx, decoded);
    CHECK(err == cyber_bci::DecodeError::kOk);
    CHECK(rx.sequence_number == tx.sequence_number);
    CHECK(rx.timestamp_us == tx.timestamp_us);
    CHECK(rx.num_channels == kChannels);

    for (std::size_t i = 0; i < kChannels; ++i) {
        const std::uint8_t expected = std::min<std::uint8_t>(counts[i], 15U);
        CHECK(decoded[i] == expected);
    }
}

void test_packet_crc_detects_corruption() {
    constexpr std::size_t kChannels = 64;
    std::array<std::uint8_t, kChannels> counts{};
    counts[5] = 3;
    counts[42] = 9;

    cyber_bci::TelemetryHeader tx{};
    tx.sequence_number = 7;
    tx.timestamp_us = 140'000;
    tx.num_channels = kChannels;

    std::array<std::uint8_t, cyber_bci::telemetry_packet_size(kChannels)> buf{};
    CHECK(cyber_bci::encode_telemetry_packet(tx, counts, buf) == buf.size());

    // Corrupt 1 bit in the payload and verify CRC rejection
    auto tampered = buf;
    tampered[cyber_bci::TelemetryHeader::kHeaderSize + 3] ^= 0x04U;
    cyber_bci::TelemetryHeader rx{};
    std::array<std::uint8_t, kChannels> decoded{};
    CHECK(cyber_bci::decode_telemetry_packet(tampered, rx, decoded) ==
          cyber_bci::DecodeError::kCrcMismatch);

    // Corrupt magic byte and verify magic rejection
    auto bad_magic = buf;
    bad_magic[0] ^= 0xFFU;
    CHECK(cyber_bci::decode_telemetry_packet(bad_magic, rx, decoded) ==
          cyber_bci::DecodeError::kBadMagic);
}

void test_end_to_end_pipeline() {
    constexpr std::size_t kChannels = 32;
    constexpr std::size_t kFrames = 50;  // 1.0 second @ 20 ms/frame

    auto pipeline = std::make_unique<cyber_bci::NeuralPipeline<kChannels>>();
    auto simulator = std::make_unique<cyber_bci::NeuralSignalSimulator<kChannels>>();

    std::array<float, kChannels> sample{};
    std::array<std::uint8_t, cyber_bci::NeuralPipeline<kChannels>::kPacketSizeBytes> packet{};
    std::array<std::uint8_t, kChannels> decoded_counts{};

    std::uint64_t gt_spikes = 0;
    std::uint64_t decoded_total_spikes = 0;
    std::uint64_t sample_idx = 0;

    for (std::size_t f = 0; f < kFrames; ++f) {
        std::optional<std::size_t> pkt_len;
        for (std::size_t s = 0; s < cyber_bci::ImplantConfig::kSamplesPerFrame; ++s) {
            const std::size_t started = simulator->next_sample(sample);
            if (sample_idx >= cyber_bci::ImplantConfig::kWarmupSamples) {
                gt_spikes += started;
            }
            const std::uint32_t ts_us = static_cast<std::uint32_t>(
                (sample_idx * 1'000'000ULL) /
                static_cast<std::uint64_t>(cyber_bci::ImplantConfig::kSampleRateHz));
            auto res = pipeline->process_sample(sample, ts_us, packet);
            if (res.has_value()) {
                pkt_len = res;
            }
            ++sample_idx;
        }

        CHECK(pkt_len.has_value());
        CHECK(*pkt_len == packet.size());

        cyber_bci::TelemetryHeader hdr{};
        const auto err = cyber_bci::decode_telemetry_packet(packet, hdr, decoded_counts);
        CHECK(err == cyber_bci::DecodeError::kOk);
        CHECK(hdr.sequence_number == f);
        CHECK(hdr.num_channels == kChannels);

        for (std::uint8_t c : decoded_counts) {
            decoded_total_spikes += c;
        }
    }

    CHECK(pipeline->total_frames_emitted() == kFrames);
    CHECK(decoded_total_spikes == pipeline->total_spikes_detected());

    // Detection count should closely track ground truth on synthetic spikes
    CHECK(gt_spikes > 400);
    const double ratio =
        static_cast<double>(pipeline->total_spikes_detected()) / static_cast<double>(gt_spikes);
    CHECK(ratio > 0.85 && ratio < 1.15);

    // Compression ratio check (raw 10-bit @ 20 kHz vs 4-bit binned telemetry)
    const double raw_bps = cyber_bci::raw_bitrate_bps(kChannels);
    const double compressed_bps = static_cast<double>(packet.size() * 8 * kFrames);
    CHECK((raw_bps / compressed_bps) > 400.0);
}


// Builds a valid 8-channel packet with the given sequence number.
std::array<std::uint8_t, cyber_bci::telemetry_packet_size(8)> make_packet(std::uint32_t seq) {
    std::array<std::uint8_t, 8> counts{1, 0, 2, 0, 0, 3, 0, 1};
    cyber_bci::TelemetryHeader hdr{};
    hdr.sequence_number = seq;
    hdr.timestamp_us = seq * 20'000U;
    std::array<std::uint8_t, cyber_bci::telemetry_packet_size(8)> buf{};
    (void)cyber_bci::encode_telemetry_packet(hdr, counts, buf);
    return buf;
}

void test_link_monitor_replay_and_gaps() {
    using cyber_bci::LinkVerdict;
    cyber_bci::LinkMonitor monitor;
    cyber_bci::TelemetryHeader hdr{};
    std::array<std::uint8_t, 8> counts{};

    CHECK(monitor.on_packet(make_packet(0), hdr, counts) == LinkVerdict::kAccepted);
    CHECK(monitor.on_packet(make_packet(1), hdr, counts) == LinkVerdict::kAccepted);
    // Frames 2 and 3 never arrive -> one gap event, two missing frames.
    CHECK(monitor.on_packet(make_packet(4), hdr, counts) == LinkVerdict::kAccepted);
    // Late or replayed frames (older or equal sequence number) are rejected.
    CHECK(monitor.on_packet(make_packet(3), hdr, counts) == LinkVerdict::kRejectedReplay);
    CHECK(monitor.on_packet(make_packet(4), hdr, counts) == LinkVerdict::kRejectedReplay);
    // A bit flip is caught by CRC before the sequence check runs.
    auto corrupted = make_packet(5);
    corrupted[cyber_bci::TelemetryHeader::kHeaderSize] ^= 0x10U;
    CHECK(monitor.on_packet(corrupted, hdr, counts) == LinkVerdict::kRejectedIntegrity);
    CHECK(monitor.on_packet(make_packet(5), hdr, counts) == LinkVerdict::kAccepted);
    CHECK(hdr.sequence_number == 5);

    const auto& st = monitor.stats();
    CHECK(st.packets_received == 7);
    CHECK(st.packets_accepted == 4);
    CHECK(st.replay_rejections == 2);
    CHECK(st.crc_failures == 1);
    CHECK(st.other_decode_errors == 0);
    CHECK(st.sequence_gaps == 1);
    CHECK(st.frames_missing == 2);
}

void test_link_fault_corrupt_flips_one_bit() {
    cyber_bci::LinkFaultInjector link(99);
    for (int trial = 0; trial < 20; ++trial) {
        const auto original = make_packet(static_cast<std::uint32_t>(trial));
        auto tampered = original;
        link.corrupt(tampered);
        int flipped_bits = 0;
        for (std::size_t i = 0; i < original.size(); ++i) {
            flipped_bits += std::popcount(static_cast<unsigned>(original[i] ^ tampered[i]));
        }
        CHECK(flipped_bits == 1);
        cyber_bci::TelemetryHeader hdr{};
        std::array<std::uint8_t, 8> counts{};
        CHECK(cyber_bci::decode_telemetry_packet(tampered, hdr, counts) !=
              cyber_bci::DecodeError::kOk);
    }
}

void test_fault_assignment_is_portable_and_deterministic() {
    using cyber_bci::ElectrodeFault;
    cyber_bci::ElectrodeFaultInjector<64> a;
    cyber_bci::ElectrodeFaultInjector<64> b;
    a.assign_demo_faults(1337);
    b.assign_demo_faults(1337);

    std::size_t open = 0;
    std::size_t noisy = 0;
    std::size_t artifact = 0;
    for (std::size_t ch = 0; ch < 64; ++ch) {
        CHECK(a.fault(ch) == b.fault(ch));
        open += (a.fault(ch) == ElectrodeFault::kOpenCircuit) ? 1U : 0U;
        noisy += (a.fault(ch) == ElectrodeFault::kHighNoise) ? 1U : 0U;
        artifact += (a.fault(ch) == ElectrodeFault::kArtifact) ? 1U : 0U;
    }
    CHECK(open == 2);
    CHECK(noisy == 1);
    CHECK(artifact == 1);

    // std::mt19937 output is fixed by the standard, so this exact layout must
    // hold on libc++ (macOS) and libstdc++ (Linux) alike. CI runs both.
    CHECK(a.fault(3) == ElectrodeFault::kOpenCircuit);
    CHECK(a.fault(51) == ElectrodeFault::kOpenCircuit);
    CHECK(a.fault(4) == ElectrodeFault::kHighNoise);
    CHECK(a.fault(47) == ElectrodeFault::kArtifact);
}

struct FaultScenarioResult {
    static constexpr std::size_t kChannels = 64;
    std::array<float, kChannels> noise_rms_uv{};
    std::array<std::uint64_t, kChannels> spikes{};
    std::size_t decode_failures{0};
};

// Runs 1 s of signal through the pipeline with ch0 open-circuit, ch1 high-noise,
// and ch2 artifact faults, and returns what the host would see per channel.
//
// This deliberately reuses the 64-channel template instantiations that
// src/main.cpp also compiles, in a separate function from the assertions. A
// 16-channel version with everything inlined into one test body crashed
// GCC 15.2.0 on GitHub's ubuntu-26.04 runner (internal compiler error in the
// RTL "expand" pass at -O3), though stock Ubuntu gcc-15 builds did not crash.
// Re-check Linux CI before reshaping this.
FaultScenarioResult run_fault_scenario() {
    constexpr std::size_t kChannels = FaultScenarioResult::kChannels;
    constexpr std::size_t kFrames = 50;
    using cyber_bci::ElectrodeFault;

    auto pipeline = std::make_unique<cyber_bci::NeuralPipeline<kChannels>>();
    auto simulator = std::make_unique<cyber_bci::NeuralSignalSimulator<kChannels>>();
    auto faults = std::make_unique<cyber_bci::ElectrodeFaultInjector<kChannels>>(5);
    faults->set_fault(0, ElectrodeFault::kOpenCircuit);
    faults->set_fault(1, ElectrodeFault::kHighNoise);
    faults->set_fault(2, ElectrodeFault::kArtifact);

    std::vector<std::array<float, kChannels>> frame(cyber_bci::ImplantConfig::kSamplesPerFrame);
    std::array<std::uint8_t, cyber_bci::NeuralPipeline<kChannels>::kPacketSizeBytes> packet{};
    std::array<std::uint8_t, kChannels> counts{};
    FaultScenarioResult result;
    std::uint64_t idx = 0;

    for (std::size_t f = 0; f < kFrames; ++f) {
        for (std::size_t s = 0; s < frame.size(); ++s) {
            (void)simulator->next_sample(frame[s]);
            faults->apply(frame[s], idx + s);
        }
        std::optional<std::size_t> emitted;
        for (std::size_t s = 0; s < frame.size(); ++s) {
            const auto ts = static_cast<std::uint32_t>((idx + s) * 50U);
            auto res = pipeline->process_sample(frame[s], ts, packet);
            if (res.has_value()) {
                emitted = res;
            }
        }
        idx += frame.size();

        cyber_bci::TelemetryHeader hdr{};
        if (!emitted.has_value() ||
            cyber_bci::decode_telemetry_packet(packet, hdr, counts) != cyber_bci::DecodeError::kOk) {
            ++result.decode_failures;
            continue;
        }
        for (std::size_t ch = 0; ch < kChannels; ++ch) {
            result.spikes[ch] += counts[ch];
        }
    }

    for (std::size_t ch = 0; ch < kChannels; ++ch) {
        result.noise_rms_uv[ch] = pipeline->channel_noise_rms_uv(ch);
    }
    return result;
}

void test_electrode_fault_signatures() {
    // Each fault type should leave a distinct fingerprint in the two numbers the
    // host can see per channel: on-chip noise estimate and decoded spike count.
    const FaultScenarioResult r = run_fault_scenario();
    CHECK(r.decode_failures == 0);

    std::vector<float> healthy_noise(r.noise_rms_uv.begin() + 3, r.noise_rms_uv.end());
    std::vector<std::uint64_t> healthy_spikes(r.spikes.begin() + 3, r.spikes.end());
    std::sort(healthy_noise.begin(), healthy_noise.end());
    std::sort(healthy_spikes.begin(), healthy_spikes.end());
    const float median_noise = healthy_noise[healthy_noise.size() / 2];
    const std::uint64_t median_spikes = healthy_spikes[healthy_spikes.size() / 2];
    CHECK(median_spikes > 10);

    // Open circuit: noise estimate pinned at the 2.0 uV clamp, no spikes.
    CHECK(r.noise_rms_uv[0] < 2.5f);
    CHECK(r.spikes[0] == 0);
    // High noise: floor >2.5x healthy, so the adaptive threshold buries spikes.
    CHECK(r.noise_rms_uv[1] > 2.5f * median_noise);
    CHECK(r.spikes[1] * 4 < median_spikes);
    // Artifact: far more threshold crossings than any biological channel.
    CHECK(r.spikes[2] > 8 * median_spikes);
}

}  // namespace

int main() {
    std::cout << "Running Cyber-BCI unit tests...\n";

    test_bandpass_frequency_response();
    test_spike_detector_threshold_and_refractory();
    test_packet_roundtrip_and_saturation();
    test_packet_crc_detects_corruption();
    test_end_to_end_pipeline();
    test_link_monitor_replay_and_gaps();
    test_link_fault_corrupt_flips_one_bit();
    test_fault_assignment_is_portable_and_deterministic();
    test_electrode_fault_signatures();

    if (g_failures == 0) {
        std::cout << "All unit tests PASSED.\n";
        return 0;
    }

    std::cerr << g_failures << " assertion(s) FAILED.\n";
    return 1;
}
