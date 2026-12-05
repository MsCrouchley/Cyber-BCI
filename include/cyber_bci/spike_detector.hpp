#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "cyber_bci/config.hpp"

namespace cyber_bci {

struct SpikeDetectorConfig {
    float threshold_sigma{ImplantConfig::kDefaultThresholdSigma};
    std::uint16_t refractory_samples{ImplantConfig::kRefractorySamples};
    std::uint16_t warmup_samples{ImplantConfig::kWarmupSamples};
    float rms_alpha{0.005f};
    float min_noise_rms_uv{2.0f};
};

/// Per-channel adaptive negative-threshold spike detector.
///
/// Tracks background noise RMS online in O(1) time and O(1) memory without
/// sorting or heap allocations. Excludes detected spikes and large excursions
/// from the variance estimator so high firing rates do not mask subsequent spikes.
class SpikeDetector {
public:
    SpikeDetector() noexcept = default;
    explicit SpikeDetector(const SpikeDetectorConfig& cfg) noexcept : cfg_(cfg) {}

    void reset() noexcept {
        var_est_ = 0.0f;
        warmup_sum_sq_ = 0.0f;
        warmup_count_ = 0;
        refractory_remaining_ = 0;
    }

    /// Feed one bandpass-filtered sample (in microvolts).
    /// Returns true on the leading threshold crossing of an action potential.
    [[nodiscard]] bool process(float filtered_uv) noexcept {
        // Warmup window: estimate initial background variance while filter settles.
        if (warmup_count_ < cfg_.warmup_samples) {
            warmup_sum_sq_ += filtered_uv * filtered_uv;
            ++warmup_count_;
            if (warmup_count_ == cfg_.warmup_samples) {
                var_est_ = warmup_sum_sq_ / static_cast<float>(cfg_.warmup_samples);
            }
            return false;
        }

        // Enforce biological/waveform refractory period to avoid double-counting.
        if (refractory_remaining_ > 0) {
            --refractory_remaining_;
            return false;
        }

        const float noise_rms = std::max(std::sqrt(var_est_), cfg_.min_noise_rms_uv);
        const float neg_threshold = -cfg_.threshold_sigma * noise_rms;

        if (filtered_uv < neg_threshold) {
            refractory_remaining_ = cfg_.refractory_samples;
            return true;
        }

        // Update background noise estimate only on non-outlier samples.
        if (std::abs(filtered_uv) < 3.0f * noise_rms) {
            const float sq = filtered_uv * filtered_uv;
            var_est_ += cfg_.rms_alpha * (sq - var_est_);
        }

        return false;
    }

    [[nodiscard]] float estimated_noise_rms_uv() const noexcept {
        if (warmup_count_ < cfg_.warmup_samples) {
            if (warmup_count_ == 0) {
                return 0.0f;
            }
            return std::sqrt(warmup_sum_sq_ / static_cast<float>(warmup_count_));
        }
        return std::max(std::sqrt(var_est_), cfg_.min_noise_rms_uv);
    }

    [[nodiscard]] bool is_warmed_up() const noexcept {
        return warmup_count_ >= cfg_.warmup_samples;
    }

private:
    SpikeDetectorConfig cfg_{};
    float var_est_{0.0f};
    float warmup_sum_sq_{0.0f};
    std::uint16_t warmup_count_{0};
    std::uint16_t refractory_remaining_{0};
};

}  // namespace cyber_bci
