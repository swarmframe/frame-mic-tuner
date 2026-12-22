// SPDX-License-Identifier: MIT
#include "spectral_denoiser.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace {
constexpr float kPowerFloor = 1e-12f;
constexpr float kNoMinimum = std::numeric_limits<float>::max();

int frameForRate(unsigned long rate) {
    // Keep the original 1024/512 at 48 kHz and select the nearest power of two
    // to the same time window at other rates.
    const double target = rate * (1024.0 / 48000);
    int frame = 128;
    while (frame < 4096 && target > frame * 1.41421356237) frame *= 2;
    return frame;
}

float step(double hopTime, double seconds) {
    return static_cast<float>(-std::expm1(-hopTime / seconds));
}

float confidence(float ratio, float low, float high) {
    return std::clamp((ratio - low) / (high - low), 0.0f, 1.0f);
}
}  // namespace

SpectralDenoiserV2::SpectralDenoiserV2(unsigned long sampleRate) noexcept
    : frame_(frameForRate(sampleRate)), hop_(frame_ / 2), bins_(hop_ + 1) {
    const double time = static_cast<double>(hop_) / std::max(1UL, sampleRate);
    blockHops_ = std::max(2, static_cast<int>(std::round(0.12 / time)));
    startupHops_ = std::max(1, static_cast<int>(std::round(0.20 / time)));
    silenceHops_ = std::max(1, static_cast<int>(std::round(0.25 / time)));
    smoothStep_ = step(time, 0.075);
    openStep_ = step(time, 0.010);
    closeStep_ = step(time, 0.060);
    broadbandStep_ = step(time, 0.40);
    slowRise_ = static_cast<float>(std::pow(10.0, 0.3 * time));
    fastRise_ = static_cast<float>(std::pow(10.0, 1.8 * time));

    constexpr double kPi = 3.14159265358979323846;
    for (int i = 0; i < frame_; ++i) {
        window_[i] = static_cast<float>(std::sqrt(0.5 - 0.5 * std::cos(2 * kPi * i / frame_)));
    }
    for (int i = 0; i < hop_; ++i) {
        const double angle = -2 * kPi * i / frame_;
        twiddle_[i] = {static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
    }
    bitReverse_[0] = 0;
    for (int i = 1; i < frame_; ++i) {
        bitReverse_[i] = (bitReverse_[i / 2] / 2) + (i % 2) * hop_;
    }
    reset();
}

void SpectralDenoiserV2::reset() noexcept {
    input_.fill(0);
    accum_.fill(0);
    ready_.fill(0);
    gain_.fill(1);
    silent_ = 0;
    age_ = 0;
    block_ = 0;
    blockAge_ = 0;
    position_ = 0;
}

void SpectralDenoiserV2::setStrengthDb(float db) noexcept {
    floorGain_ = std::pow(10.0f, -std::clamp(std::isfinite(db) ? db : 0.0f, 0.0f, 40.0f) / 20.0f);
}

void SpectralDenoiserV2::process(const float* input, float* output, std::size_t count) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        const float sample = input[i];
        input_[hop_ + position_] = std::isfinite(sample) ? std::clamp(sample, -16.0f, 16.0f) : 0.0f;
        output[i] = ready_[position_];
        if (++position_ == hop_) {
            processFrame();
            position_ = 0;
        }
    }
}

void SpectralDenoiserV2::processFrame() noexcept {
    float energy = 0;
    for (int i = 0; i < frame_; ++i) {
        spectrum_[i] = {input_[i] * window_[i], 0};
        energy += input_[i] * input_[i];
    }
    fft(false);

    Bins power;
    for (int k = 0; k < bins_; ++k) power[k] = std::norm(spectrum_[k]);

    if (energy < frame_ * 1e-10f) {
        if (++silent_ == silenceHops_) {
            age_ = 0;
            block_ = 0;
            blockAge_ = 0;
            std::fill_n(gain_.begin(), bins_, 1.0f);
        }
        silent_ = std::min(silent_, silenceHops_);
    } else {
        silent_ = 0;
        if (age_ == 0) {
            for (auto& block : history_) std::fill_n(block.begin(), bins_, kNoMinimum);
            for (int k = 0; k < bins_; ++k) {
                smoothed_[k] = std::max(power[k], kPowerFloor);
                noise_[k] = smoothed_[k];
            }
        }

        std::array<double, kMaxBins> prefix;
        double sum = 0;
        for (int k = 0; k < bins_; ++k) {
            smoothed_[k] += smoothStep_ * (std::max(power[k], kPowerFloor) - smoothed_[k]);
            sum += smoothed_[k];
            prefix[k] = sum;
        }

        Bins tonal;
        for (int k = 0; k < bins_; ++k) {
            // Ignore the peak's main lobe when estimating the local background.
            const int lo = std::max(0, k - 12);
            const int hi = std::min(bins_ - 1, k + 12);
            const int nearLo = std::max(0, k - 2);
            const int nearHi = std::min(bins_ - 1, k + 2);
            const double left = lo < nearLo ? prefix[nearLo - 1] - (lo > 0 ? prefix[lo - 1] : 0) : 0;
            const double right = prefix[hi] - prefix[nearHi];
            const float local = static_cast<float>((left + right) / (nearLo - lo + hi - nearHi));
            tonal[k] = confidence(smoothed_[k] / std::max(local, kPowerFloor), 6.0f, 16.0f);
        }

        std::array<double, kMaxBins> backgroundPrefix;
        double backgroundSum = 0;
        float broadband = 0;
        float broadbandBins = 0;
        const float startup = std::min(1.0f, static_cast<float>(age_) / startupHops_);
        for (int k = 0; k < bins_; ++k) {
            const int left = std::max(0, k - 1);
            const int right = std::min(bins_ - 1, k + 1);
            const float tone = std::max({tonal[left], tonal[k], tonal[right]});
            float& minimum = history_[block_][k];
            minimum = std::min(minimum, smoothed_[k]);

            // A lower-envelope estimate over 0.6–0.72 seconds rejects short
            // bursts. The rise cap can follow broadband changes while guarding peaks.
            float envelope = minimum;
            for (const auto& block : history_) envelope = std::min(envelope, block[k]);
            const float rise = fastRise_ + tone * (slowRise_ - fastRise_);
            noise_[k] = std::min(envelope * 2.2f, noise_[k] * rise);
            noise_[k] = std::max(noise_[k], kPowerFloor);

            const float weight = 1.0f - tone;
            broadband += weight * std::min(4.0f, smoothed_[k] / noise_[k]);
            broadbandBins += weight;
            backgroundSum += noise_[k];
            backgroundPrefix[k] = backgroundSum;
        }

        // Compare the average change over non-tonal bins to its recent baseline.
        // This recovers quiet wideband attacks that never form strong peaks.
        broadband /= std::max(broadbandBins, 1.0f);
        if (age_ < startupHops_) broadbandBaseline_ = broadband;
        const float rise = broadband / std::max(broadbandBaseline_, 0.01f);
        const float attack = 0.64f * confidence(rise, 1.04f, 1.22f);
        broadbandBaseline_ += broadbandStep_ * (broadband - broadbandBaseline_);

        Bins target;
        for (int k = 0; k < bins_; ++k) {
            const float tone = std::max({tonal[std::max(0, k - 1)], tonal[k], tonal[std::min(bins_ - 1, k + 1)]});
            const int lo = std::max(0, k - 8);
            const int hi = std::min(bins_ - 1, k + 8);
            const double background = backgroundPrefix[hi] - (lo > 0 ? backgroundPrefix[lo - 1] : 0);
            const double foreground = prefix[hi] - (lo > 0 ? prefix[lo - 1] : 0);
            // A rise shared by neighboring bins is more likely to be a breath
            // or a syllable than a random peak in stationary noise.
            const float ratio = static_cast<float>(foreground / std::max(background, static_cast<double>(kPowerFloor)));
            const float detail = confidence(ratio, 0.95f, 2.25f) * 0.86f;
            const float localAttack = attack * confidence(ratio, 0.58f, 1.02f);
            const float protectedGain = std::max({detail, localAttack, tone * 0.96f});
            target[k] = 1.0f - startup * (1.0f - floorGain_) * (1.0f - protectedGain);
        }
        for (int k = 0; k < bins_; ++k) {
            const float nearby = (target[std::max(0, k - 1)] + 2 * target[k] +
                                  target[std::min(bins_ - 1, k + 1)]) * 0.25f;
            const float desired = tonal[k] > 0 ? std::max(target[k], nearby) : nearby;
            gain_[k] += (desired > gain_[k] ? openStep_ : closeStep_) * (desired - gain_[k]);
        }
        if (++blockAge_ == blockHops_) {
            blockAge_ = 0;
            block_ = (block_ + 1) % kHistory;
            std::fill_n(history_[block_].begin(), bins_, kNoMinimum);
        }
        if (age_ < startupHops_) ++age_;
    }

    for (int k = 0; k < bins_; ++k) {
        if (floorGain_ < 1.0f) spectrum_[k] *= std::max(gain_[k], floorGain_);
        if (k > 0 && k < hop_) spectrum_[frame_ - k] = std::conj(spectrum_[k]);
    }
    fft(true);

    const float scale = 1.0f / frame_;
    for (int i = 0; i < frame_; ++i) accum_[i] += spectrum_[i].real() * scale * window_[i];
    std::copy_n(accum_.begin(), hop_, ready_.begin());
    std::copy_n(accum_.begin() + hop_, hop_, accum_.begin());
    std::fill_n(accum_.begin() + hop_, hop_, 0);
    std::copy_n(input_.begin() + hop_, hop_, input_.begin());
}

void SpectralDenoiserV2::fft(bool inverse) noexcept {
    for (int i = 0; i < frame_; ++i) {
        const int j = bitReverse_[i];
        if (j > i) std::swap(spectrum_[i], spectrum_[j]);
    }
    for (int size = 2; size <= frame_; size *= 2) {
        const int half = size / 2;
        const int stepSize = frame_ / size;
        for (int start = 0; start < frame_; start += size) {
            for (int j = 0; j < half; ++j) {
                const auto phase = twiddle_[j * stepSize];
                const auto sample = (inverse ? std::conj(phase) : phase) * spectrum_[start + j + half];
                spectrum_[start + j + half] = spectrum_[start + j] - sample;
                spectrum_[start + j] += sample;
            }
        }
    }
}
