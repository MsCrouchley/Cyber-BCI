#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "cyber_bci/biquad_filter.hpp"
#include "cyber_bci/config.hpp"
#include "cyber_bci/packet_encoder.hpp"
#include "cyber_bci/spike_detector.hpp"

namespace cyber_bci {

/// Fixed-capacity, zero-allocation N-channel on-chip neural telemetry pipeline.
///
/// For each incoming multi-channel ADC sample:
///   1. Bandpass filter (300 - 6000 Hz)
///   2. Adaptive threshold-crossing spike detection with refractory blanking
///   3. Accumulate 4-bit saturating spike counts over a 20 ms window (400 samples)
///   4. Emit a compact, CRC-protected binary telemetry frame
template <std::size_t NumChannels>
class NeuralPipeline {
public:
    static constexpr std::size_t kNumChannels = NumChannels;
    static constexpr std::size_t kPacketSizeBytes = telemetry_packet_size(NumChannels);

    explicit NeuralPipeline(const SpikeDetectorConfig& detector_cfg = {},
                            float sample_rate_hz = ImplantConfig::kSampleRateHz,
                            std::size_t samples_per_frame = ImplantConfig::kSamplesPerFrame) noexcept
        : samples_per_frame_(samples_per_frame) {
        const BiquadCoeffs hp =
            BiquadFilter::make_highpass(sample_rate_hz, ImplantConfig::kBandpassLowHz);
        const BiquadCoeffs lp =
            BiquadFilter::make_lowpass(sample_rate_hz, ImplantConfig::kBandpassHighHz);

        for (std::size_t ch = 0; ch < NumChannels; ++ch) {
            filters_[ch] = SpikeBandpassFilter(hp, lp);
            detectors_[ch] = SpikeDetector(detector_cfg);
        }
    }

    void reset() noexcept {
        for (std::size_t ch = 0; ch < NumChannels; ++ch) {
            filters_[ch].reset();
            detectors_[ch].reset();
            bin_counts_[ch] = 0;
        }
        sample_in_frame_ = 0;
        frame_start_timestamp_us_ = 0;
        sequence_number_ = 0;
        total_spikes_detected_ = 0;
        total_frames_emitted_ = 0;
    }

    /// Process one multi-channel time-step (in microvolts).
    ///
    /// Strictly zero heap allocations. When a 20 ms frame completes, encodes the
    /// packet into `out_packet` and returns the byte count written.
    [[nodiscard]] std::optional<std::size_t> process_sample(
        std::span<const float, NumChannels> raw_sample_uv,
        std::uint32_t timestamp_us,
        std::span<std::uint8_t> out_packet) noexcept {
        if (sample_in_frame_ == 0) {
            frame_start_timestamp_us_ = timestamp_us;
        }

        for (std::size_t ch = 0; ch < NumChannels; ++ch) {
            const float filtered = filters_[ch].process(raw_sample_uv[ch]);
            if (detectors_[ch].process(filtered)) {
                ++total_spikes_detected_;
                if (bin_counts_[ch] < 15U) {
                    ++bin_counts_[ch];
                }
            }
        }

        ++sample_in_frame_;
        if (sample_in_frame_ < samples_per_frame_) {
            return std::nullopt;
        }

        TelemetryHeader header{};
        header.version = TelemetryHeader::kProtocolVersion;
        header.flags = 0;
        header.sequence_number = sequence_number_++;
        header.timestamp_us = frame_start_timestamp_us_;
        header.num_channels = static_cast<std::uint16_t>(NumChannels);

        const std::size_t bytes_written =
            encode_telemetry_packet(header, bin_counts_, out_packet);

        bin_counts_.fill(0);
        sample_in_frame_ = 0;
        ++total_frames_emitted_;

        if (bytes_written == 0) {
            return std::nullopt;
        }
        return bytes_written;
    }

    [[nodiscard]] std::uint64_t total_spikes_detected() const noexcept {
        return total_spikes_detected_;
    }

    [[nodiscard]] std::uint64_t total_frames_emitted() const noexcept {
        return total_frames_emitted_;
    }

    [[nodiscard]] float channel_noise_rms_uv(std::size_t ch) const noexcept {
        return detectors_[ch].estimated_noise_rms_uv();
    }

private:
    std::array<SpikeBandpassFilter, NumChannels> filters_{};
    std::array<SpikeDetector, NumChannels> detectors_{};
    std::array<std::uint8_t, NumChannels> bin_counts_{};

    std::size_t samples_per_frame_{ImplantConfig::kSamplesPerFrame};
    std::size_t sample_in_frame_{0};
    std::uint32_t frame_start_timestamp_us_{0};
    std::uint32_t sequence_number_{0};
    std::uint64_t total_spikes_detected_{0};
    std::uint64_t total_frames_emitted_{0};
};

}  // namespace cyber_bci
