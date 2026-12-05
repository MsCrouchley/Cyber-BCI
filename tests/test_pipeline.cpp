#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <numbers>
#include <span>

#include "cyber_bci/biquad_filter.hpp"
#include "cyber_bci/config.hpp"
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

}  // namespace

int main() {
    std::cout << "Running Cyber-BCI Phase 1 unit tests...\n";

    test_bandpass_frequency_response();
    test_spike_detector_threshold_and_refractory();
    test_packet_roundtrip_and_saturation();
    test_packet_crc_detects_corruption();
    test_end_to_end_pipeline();

    if (g_failures == 0) {
        std::cout << "All unit tests PASSED.\n";
        return 0;
    }

    std::cerr << g_failures << " assertion(s) FAILED.\n";
    return 1;
}
