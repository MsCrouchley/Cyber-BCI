#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <random>
#include <span>

#include "cyber_bci/config.hpp"

namespace cyber_bci {

struct SimulatorConfig {
    float sample_rate_hz{ImplantConfig::kSampleRateHz};
    float noise_rms_uv{12.0f};
    float lfp_amplitude_uv{60.0f};
    float mean_firing_rate_hz{25.0f};
    float spike_amplitude_uv{110.0f};
    std::uint16_t refractory_samples{40};  // 2.0 ms biological refractory
    std::uint32_t seed{42};
};

/// Deterministic synthetic multi-channel intracortical neural signal generator.
///
/// Combines:
///   - Slow local field potential (LFP) drift (10-20 Hz sine waves)
///   - Additive white Gaussian background noise (~12 uV RMS)
///   - Realistic biphasic extracellular action potentials (fast negative
///     depolarization trough + slower positive afterhyperpolarization)
template <std::size_t NumChannels>
class NeuralSignalSimulator {
public:
    static constexpr std::size_t kTemplateLen = 24;  // 1.2 ms @ 20 kHz

    explicit NeuralSignalSimulator(const SimulatorConfig& cfg = {})
        : cfg_(cfg), rng_(cfg.seed), noise_dist_(0.0f, cfg.noise_rms_uv) {
        // Build normalized biphasic extracellular spike template (min = -1.0).
        for (std::size_t i = 0; i < kTemplateLen; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kTemplateLen - 1);
            const float neg_peak = -std::exp(-std::pow((t - 0.22f) / 0.11f, 2.0f));
            const float pos_ahp = 0.34f * std::exp(-std::pow((t - 0.56f) / 0.18f, 2.0f));
            spike_template_[i] = neg_peak + pos_ahp;
        }

        // Mark all channels as idle (no active spike waveform at t = 0).
        active_spike_pos_.fill(kTemplateLen);

        // Assign slightly varied firing rates & LFP phases per channel.
        std::uniform_real_distribution<float> rate_scale(0.6f, 1.4f);
        std::uniform_real_distribution<float> phase_dist(0.0f, 2.0f * std::numbers::pi_v<float>);
        for (std::size_t ch = 0; ch < NumChannels; ++ch) {
            const float ch_rate = cfg_.mean_firing_rate_hz * rate_scale(rng_);
            spike_prob_per_sample_[ch] = ch_rate / cfg_.sample_rate_hz;
            lfp_phase_[ch] = phase_dist(rng_);
        }
    }

    /// Generate one multi-channel sample (in microvolts) into `out_sample_uv`.
    /// Returns the number of ground-truth spikes newly initiated at this sample.
    std::size_t next_sample(std::span<float, NumChannels> out_sample_uv) {
        std::size_t spikes_started = 0;
        const float t_sec = static_cast<float>(sample_index_) / cfg_.sample_rate_hz;
        const float lfp_base_angle = 2.0f * std::numbers::pi_v<float> * 12.0f * t_sec;

        for (std::size_t ch = 0; ch < NumChannels; ++ch) {
            // Low-frequency LFP + thermal/background Gaussian noise
            float v = cfg_.lfp_amplitude_uv * std::sin(lfp_base_angle + lfp_phase_[ch]) +
                      noise_dist_(rng_);

            // Trigger new action potential if outside refractory window
            if (refractory_remaining_[ch] > 0) {
                --refractory_remaining_[ch];
            } else if (uniform_(rng_) < spike_prob_per_sample_[ch]) {
                active_spike_pos_[ch] = 0;
                active_spike_amp_[ch] =
                    cfg_.spike_amplitude_uv * (0.85f + 0.30f * uniform_(rng_));
                refractory_remaining_[ch] = cfg_.refractory_samples;
                ++spikes_started;
            }

            // Superimpose active biphasic waveform
            if (active_spike_pos_[ch] < kTemplateLen) {
                v += active_spike_amp_[ch] * spike_template_[active_spike_pos_[ch]];
                ++active_spike_pos_[ch];
            }

            out_sample_uv[ch] = v;
        }

        ++sample_index_;
        return spikes_started;
    }

    [[nodiscard]] std::uint64_t sample_index() const noexcept { return sample_index_; }

private:
    SimulatorConfig cfg_{};
    std::mt19937 rng_;
    std::normal_distribution<float> noise_dist_;
    std::uniform_real_distribution<float> uniform_{0.0f, 1.0f};

    std::array<float, kTemplateLen> spike_template_{};
    std::array<float, NumChannels> spike_prob_per_sample_{};
    std::array<float, NumChannels> lfp_phase_{};
    std::array<std::uint16_t, NumChannels> refractory_remaining_{};
    std::array<std::uint8_t, NumChannels> active_spike_pos_{};
    std::array<float, NumChannels> active_spike_amp_{};
    std::uint64_t sample_index_{0};
};

}  // namespace cyber_bci
