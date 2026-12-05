#pragma once

#include <cmath>
#include <numbers>

namespace cyber_bci {

/// Normalized 2nd-order IIR biquad filter coefficients.
struct BiquadCoeffs {
    float b0{1.0f};
    float b1{0.0f};
    float b2{0.0f};
    float a1{0.0f};
    float a2{0.0f};
};

/// Zero-allocation 2nd-order IIR biquad using Transposed Direct Form II.
/// Only 2 floats of runtime state per section.
class BiquadFilter {
public:
    BiquadFilter() noexcept = default;
    explicit BiquadFilter(const BiquadCoeffs& coeffs) noexcept : coeffs_(coeffs) {}

    static BiquadCoeffs make_highpass(float sample_rate_hz,
                                      float cutoff_hz,
                                      float q = 0.70710678f) noexcept {
        const float omega = 2.0f * std::numbers::pi_v<float> * cutoff_hz / sample_rate_hz;
        const float cos_w = std::cos(omega);
        const float sin_w = std::sin(omega);
        const float alpha = sin_w / (2.0f * q);

        const float b0 = (1.0f + cos_w) * 0.5f;
        const float b1 = -(1.0f + cos_w);
        const float b2 = (1.0f + cos_w) * 0.5f;
        const float a0 = 1.0f + alpha;
        const float a1 = -2.0f * cos_w;
        const float a2 = 1.0f - alpha;

        return BiquadCoeffs{b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
    }

    static BiquadCoeffs make_lowpass(float sample_rate_hz,
                                     float cutoff_hz,
                                     float q = 0.70710678f) noexcept {
        const float omega = 2.0f * std::numbers::pi_v<float> * cutoff_hz / sample_rate_hz;
        const float cos_w = std::cos(omega);
        const float sin_w = std::sin(omega);
        const float alpha = sin_w / (2.0f * q);

        const float b0 = (1.0f - cos_w) * 0.5f;
        const float b1 = 1.0f - cos_w;
        const float b2 = (1.0f - cos_w) * 0.5f;
        const float a0 = 1.0f + alpha;
        const float a1 = -2.0f * cos_w;
        const float a2 = 1.0f - alpha;

        return BiquadCoeffs{b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
    }

    void reset() noexcept {
        z1_ = 0.0f;
        z2_ = 0.0f;
    }

    [[nodiscard]] float process(float x) noexcept {
        const float y = coeffs_.b0 * x + z1_;
        z1_ = coeffs_.b1 * x - coeffs_.a1 * y + z2_;
        z2_ = coeffs_.b2 * x - coeffs_.a2 * y;
        return y;
    }

private:
    BiquadCoeffs coeffs_{};
    float z1_{0.0f};
    float z2_{0.0f};
};

/// Cascaded 2nd-order high-pass + 2nd-order low-pass filter for extracellular
/// action potential isolation (default 300 Hz - 6000 Hz @ 20 kHz).
class SpikeBandpassFilter {
public:
    SpikeBandpassFilter() noexcept = default;

    SpikeBandpassFilter(float sample_rate_hz, float low_cut_hz, float high_cut_hz) noexcept
        : hp_(BiquadFilter::make_highpass(sample_rate_hz, low_cut_hz)),
          lp_(BiquadFilter::make_lowpass(sample_rate_hz, high_cut_hz)) {}

    SpikeBandpassFilter(const BiquadCoeffs& hp_coeffs, const BiquadCoeffs& lp_coeffs) noexcept
        : hp_(hp_coeffs), lp_(lp_coeffs) {}

    void reset() noexcept {
        hp_.reset();
        lp_.reset();
    }

    [[nodiscard]] float process(float sample_uv) noexcept {
        return lp_.process(hp_.process(sample_uv));
    }

private:
    BiquadFilter hp_{};
    BiquadFilter lp_{};
};

}  // namespace cyber_bci
