#pragma once

/// TEST-BENCH ONLY. Models hardware and wireless-link failures so host-side
/// diagnostics have realistic anomalies to find. Nothing in this header is part
/// of the on-chip firmware pipeline (`pipeline.hpp`), and it is never in the
/// timed hot loop.
///
/// All randomness comes straight from `std::mt19937`, whose output sequence is
/// fixed by the C++ standard. (`std::shuffle` and the `<random>` distributions
/// are implementation-defined, so they would pick different channels on
/// libc++ vs. libstdc++.) The same seed selects the same faulty channels and
/// the same link events on every platform.

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <random>
#include <span>
#include <string_view>

namespace cyber_bci {

enum class ElectrodeFault : std::uint8_t {
    kNone = 0,
    kOpenCircuit,  ///< Broken lead / delaminated site: neural signal lost, only amplifier noise left.
    kHighNoise,    ///< Impedance rise or EMI pickup: broadband noise floor rises, burying spikes.
    kArtifact,     ///< Motion, stimulation, or crosstalk: periodic large non-neural transients.
};

constexpr std::string_view to_string(ElectrodeFault fault) noexcept {
    switch (fault) {
        case ElectrodeFault::kNone:
            return "none";
        case ElectrodeFault::kOpenCircuit:
            return "open_circuit";
        case ElectrodeFault::kHighNoise:
            return "high_noise";
        case ElectrodeFault::kArtifact:
            return "artifact";
    }
    return "unknown";
}

struct ElectrodeFaultParams {
    float open_circuit_residual_uv{1.0f};       ///< Amplifier noise RMS left on an open input
    float high_noise_extra_rms_uv{45.0f};       ///< Extra broadband noise RMS (~4x normal floor)
    float artifact_amplitude_uv{-350.0f};       ///< Transient pulse amplitude
    std::uint32_t artifact_period_samples{50};  ///< 2.5 ms @ 20 kHz -> 400 Hz pulse train
    std::uint32_t artifact_width_samples{8};    ///< 0.4 ms pulse width
    /// Artifact begins 100 ms in (e.g., patient movement or stimulation onset).
    /// Starting it after the detector's 10 ms warmup matters: if the pulses are
    /// present during warmup, they inflate the initial noise estimate and the
    /// channel looks like a high-noise channel instead of a hyperactive one.
    std::uint64_t artifact_onset_samples{2000};
};

/// Portable uniform draw in [0, 1) from raw mt19937 output.
inline double uniform01(std::mt19937& rng) noexcept {
    return static_cast<double>(rng()) / 4294967296.0;
}

/// Portable Gaussian draw (Box-Muller) from raw mt19937 output.
inline float standard_normal(std::mt19937& rng) noexcept {
    constexpr double kTwoPi = 6.283185307179586;
    const double u1 = 1.0 - uniform01(rng);  // (0, 1] so log() is finite
    const double u2 = uniform01(rng);
    return static_cast<float>(std::sqrt(-2.0 * std::log(u1)) * std::cos(kTwoPi * u2));
}

/// Applies per-electrode faults to raw ADC samples before they reach the pipeline.
template <std::size_t NumChannels>
class ElectrodeFaultInjector {
public:
    explicit ElectrodeFaultInjector(std::uint32_t seed = 1337,
                                    const ElectrodeFaultParams& params = {}) noexcept
        : params_(params), rng_(seed) {
        faults_.fill(ElectrodeFault::kNone);
    }

    void set_fault(std::size_t ch, ElectrodeFault fault) noexcept {
        if (ch < NumChannels) {
            faults_[ch] = fault;
        }
    }

    [[nodiscard]] ElectrodeFault fault(std::size_t ch) const noexcept {
        return (ch < NumChannels) ? faults_[ch] : ElectrodeFault::kNone;
    }

    /// Picks distinct channels with a portable Fisher-Yates shuffle and assigns
    /// a fault mix that scales with array size: N/32 open-circuit, N/64
    /// high-noise, and N/64 artifact channels (at least one of each).
    void assign_demo_faults(std::uint32_t seed) noexcept {
        faults_.fill(ElectrodeFault::kNone);
        if constexpr (NumChannels >= 3) {
            assign_demo_faults_impl(seed);
        }
    }

    /// Corrupts one multi-channel sample in place (microvolts).
    void apply(std::span<float, NumChannels> sample_uv, std::uint64_t sample_index) noexcept {
        for (std::size_t ch = 0; ch < NumChannels; ++ch) {
            switch (faults_[ch]) {
                case ElectrodeFault::kNone:
                    break;
                case ElectrodeFault::kOpenCircuit:
                    sample_uv[ch] = params_.open_circuit_residual_uv * standard_normal(rng_);
                    break;
                case ElectrodeFault::kHighNoise:
                    sample_uv[ch] += params_.high_noise_extra_rms_uv * standard_normal(rng_);
                    break;
                case ElectrodeFault::kArtifact: {
                    // Stagger phase per channel so artifact channels are not identical.
                    const std::uint64_t phase = (sample_index + ch * 7U) %
                                                params_.artifact_period_samples;
                    if (sample_index >= params_.artifact_onset_samples &&
                        phase < params_.artifact_width_samples) {
                        sample_uv[ch] += params_.artifact_amplitude_uv;
                    }
                    break;
                }
            }
        }
    }

private:
    void assign_demo_faults_impl(std::uint32_t seed) noexcept {
        std::array<std::uint16_t, NumChannels> order{};
        for (std::size_t i = 0; i < NumChannels; ++i) {
            order[i] = static_cast<std::uint16_t>(i);
        }
        std::mt19937 pick_rng(seed);
        for (std::size_t i = NumChannels - 1; i > 0; --i) {
            const std::size_t j = static_cast<std::size_t>(pick_rng() % (i + 1));
            const std::uint16_t tmp = order[i];
            order[i] = order[j];
            order[j] = tmp;
        }

        constexpr std::size_t kOpen = (NumChannels / 32 > 0) ? NumChannels / 32 : 1;
        constexpr std::size_t kNoisy = (NumChannels / 64 > 0) ? NumChannels / 64 : 1;
        constexpr std::size_t kArtifact = (NumChannels / 64 > 0) ? NumChannels / 64 : 1;

        std::size_t idx = 0;
        for (std::size_t n = 0; n < kOpen; ++n) {
            faults_[order[idx++]] = ElectrodeFault::kOpenCircuit;
        }
        for (std::size_t n = 0; n < kNoisy; ++n) {
            faults_[order[idx++]] = ElectrodeFault::kHighNoise;
        }
        for (std::size_t n = 0; n < kArtifact; ++n) {
            faults_[order[idx++]] = ElectrodeFault::kArtifact;
        }
    }

    ElectrodeFaultParams params_{};
    std::mt19937 rng_;
    std::array<ElectrodeFault, NumChannels> faults_{};
};

enum class LinkFault : std::uint8_t {
    kNone = 0,
    kCorrupt,  ///< RF bit error: one bit flipped in flight
    kDrop,     ///< Packet lost entirely (interference, out of range)
    kReplay,   ///< Attacker re-transmits a previously captured valid packet
};

struct LinkFaultParams {
    double corrupt_prob{0.04};
    double drop_prob{0.03};
    double replay_prob{0.03};
};

/// Decides the fate of each transmitted packet over a simulated wireless link.
class LinkFaultInjector {
public:
    explicit LinkFaultInjector(std::uint32_t seed = 7331,
                               const LinkFaultParams& params = {}) noexcept
        : params_(params), rng_(seed) {}

    [[nodiscard]] LinkFault next() noexcept {
        const double u = uniform01(rng_);
        if (u < params_.corrupt_prob) {
            return LinkFault::kCorrupt;
        }
        if (u < params_.corrupt_prob + params_.drop_prob) {
            return LinkFault::kDrop;
        }
        if (u < params_.corrupt_prob + params_.drop_prob + params_.replay_prob) {
            return LinkFault::kReplay;
        }
        return LinkFault::kNone;
    }

    /// Flips one random bit anywhere in the packet.
    void corrupt(std::span<std::uint8_t> packet) noexcept {
        if (packet.empty()) {
            return;
        }
        const std::size_t bit = static_cast<std::size_t>(rng_() % (packet.size() * 8U));
        packet[bit / 8U] ^= static_cast<std::uint8_t>(1U << (bit % 8U));
    }

private:
    LinkFaultParams params_{};
    std::mt19937 rng_;
};

}  // namespace cyber_bci
