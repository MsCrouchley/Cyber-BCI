#pragma once

#include <cstddef>
#include <cstdint>

namespace cyber_bci {

/// Hardware and signal-processing constants modeled after an intracortical BCI
/// implant (e.g., Neuralink N1 class: ~20 kHz sampling, 10-bit ADC, 20 ms
/// closed-loop decoding frames).
struct ImplantConfig {
    static constexpr float kSampleRateHz = 20000.0f;
    static constexpr std::size_t kAdcBits = 10;

    // 20 ms binning window = 400 samples @ 20 kHz (50 telemetry frames/sec)
    static constexpr std::size_t kFrameDurationMs = 20;
    static constexpr std::size_t kSamplesPerFrame =
        static_cast<std::size_t>(kSampleRateHz * kFrameDurationMs / 1000.0f);
    static constexpr std::uint32_t kFrameDeadlineUs =
        static_cast<std::uint32_t>(kFrameDurationMs * 1000);

    // Extracellular action-potential passband (rejects LFP <300 Hz & high-freq noise >6 kHz)
    static constexpr float kBandpassLowHz = 300.0f;
    static constexpr float kBandpassHighHz = 6000.0f;

    // Spike detector defaults
    static constexpr float kDefaultThresholdSigma = 4.5f;
    static constexpr std::uint16_t kRefractorySamples = 30;  // 1.5 ms @ 20 kHz
    static constexpr std::uint16_t kWarmupSamples = 200;     // 10.0 ms @ 20 kHz

    // Practical BLE 5.x throughput budget (~1 Mbps effective payload)
    static constexpr double kBlePracticalBudgetBps = 1'000'000.0;
};

/// Compute uncompressed raw ADC stream bitrate in bits per second.
constexpr double raw_bitrate_bps(std::size_t num_channels,
                                 float sample_rate_hz = ImplantConfig::kSampleRateHz,
                                 std::size_t adc_bits = ImplantConfig::kAdcBits) noexcept {
    return static_cast<double>(num_channels) * static_cast<double>(sample_rate_hz) *
           static_cast<double>(adc_bits);
}

}  // namespace cyber_bci
