// SPDX-License-Identifier: MIT
#include "spectral_denoiser.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace {
constexpr float kPowerFloor = 1e-12f;
constexpr float kNoMinimum = std::numeric_limits<float>::max();
constexpr int kBootstrapHops = 3;
constexpr int kSeedHops = 4;
constexpr int kLineRadius = 2;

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
    : frame_(frameForRate(sampleRate)), hop_(frame_ / 2), bins_(hop_ + 1),
      bands_(std::clamp(bins_ / 48, 2, kMaxBands)) {
    const double time = static_cast<double>(hop_) / std::max(1UL, sampleRate);
    blockHops_ = std::max(2, static_cast<int>(std::round(0.12 / time)));
    startupHops_ = std::max(1, static_cast<int>(std::round(0.20 / time)));
    silenceHops_ = std::max(1, static_cast<int>(std::round(0.25 / time)));
    noiseStepHops_ = std::max(1, static_cast<int>(std::round(0.14 / time)));
    smoothStep_ = step(time, 0.075);
    openStep_ = step(time, 0.010);
    closeStep_ = step(time, 0.060);
    broadbandStep_ = step(time, 0.40);
    onsetStep_ = step(time, 0.015);
    lineStep_ = static_cast<float>(time / 1.5);
    onsetThresholdScale_ = std::max(1.0f, std::sqrt(513.0f / bins_));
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
    silent_ = 0;
    position_ = 0;
    resetNoiseEstimator();
}

void SpectralDenoiserV2::resetNoiseEstimator() noexcept {
    std::fill_n(gain_.begin(), bins_, 1.0f);
    std::fill_n(linePersistence_.begin(), bins_, 0.0f);
    age_ = 0;
    block_ = 0;
    blockAge_ = 0;
    bootstrapHops_ = 0;
    elevatedHops_ = 0;
}

void SpectralDenoiserV2::setStrengthDb(float db) noexcept {
    const float bounded = std::isfinite(db) ? std::clamp(db, 0.0f, 40.0f) : 0.0f;
    if (bounded != strengthDb_) {
        floorGain_ = std::pow(10.0f, -bounded / 20.0f);
        strengthDb_ = bounded;
    }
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

bool SpectralDenoiserV2::hasRelatedPeak(int bin) const noexcept {
    if (bin == 0) return false;
    const float peak = smoothed_[bin];
    const float left = smoothed_[bin - 1];
    const float right = smoothed_[std::min(bins_ - 1, bin + 1)];
    const float curvature = std::max(2.0f * peak - left - right, kPowerFloor);
    const float position = static_cast<float>(bin) + std::clamp((right - left) / (2.0f * curvature), -0.5f, 0.5f);
    const auto hasPeakNear = [&](float expected) {
        const int center = static_cast<int>(expected + 0.5f);
        for (int k = std::max(1, center - 1); k <= std::min(bins_ - 2, center + 1); ++k) {
            const float power = smoothed_[k];
            if (std::abs(k - bin) > kLineRadius && power >= 0.035f * peak &&
                power > smoothed_[k - 1] && power >= smoothed_[k + 1]) return true;
        }
        return false;
    };
    for (int harmonic = 2; harmonic <= 4; ++harmonic) {
        if (hasPeakNear(position * harmonic) || hasPeakNear(position / harmonic)) return true;
    }
    return false;
}

float SpectralDenoiserV2::updateBandAttacks(const Bands& power, const Bands& weights, Bands& attack) noexcept {
    Bands level;
    Bands lift;
    float average = 0;
    for (int band = 0; band < bands_; ++band) {
        level[band] = weights[band] > 1.0f ? power[band] / weights[band] : bandBaseline_[band];
        if (age_ == 0) {
            bandLevel_[band] = bandBaseline_[band] = level[band];
        } else {
            bandLevel_[band] += onsetStep_ * (level[band] - bandLevel_[band]);
        }
        lift[band] = bandLevel_[band] / std::max(bandBaseline_[band], 0.01f);
        average += lift[band];
    }
    average /= bands_;

    // A persistent, almost uniform increase is evidence of a new broadband
    // noise level. Short events and changes confined to a few bands get time
    // to pass through as foreground.
    const auto [lowest, highest] = std::minmax_element(lift.begin(), lift.begin() + bands_);
    const bool uniformRise = age_ >= kSeedHops && *lowest > 1.65f && *highest < 1.50f * *lowest;
    elevatedHops_ = uniformRise ? elevatedHops_ + 1 : std::max(0, elevatedHops_ - 2);
    if (elevatedHops_ == noiseStepHops_) {
        const float scale = average;
        for (int band = 0; band < bands_; ++band) bandLevel_[band] /= scale;
        attack.fill(0);
        elevatedHops_ = 0;
        return scale;
    }

    // Short transforms have fewer independent power observations per hop.
    const float wideRise = confidence(average, 1.0f + 0.045f * onsetThresholdScale_,
                                      1.0f + 0.15f * onsetThresholdScale_);
    const float wide = wideRise * (0.5f + 0.5f * wideRise);
    for (int band = 0; band < bands_; ++band) {
        const int lower = std::max(0, band - 1);
        const int upper = std::min(bands_ - 1, band + 1);
        const float nearby = (lift[lower] + 2.0f * lift[band] + lift[upper]) * 0.25f;
        const float focused = confidence(nearby, 1.14f, 1.50f);
        attack[band] = 0.80f * std::max(wide, focused) * confidence(lift[band], 1.04f, 1.18f);
        if (elevatedHops_ == 0) bandBaseline_[band] += broadbandStep_ * (level[band] - bandBaseline_[band]);
    }
    return 1.0f;
}

void SpectralDenoiserV2::processFrame() noexcept {
    float energy = 0;
    for (int i = 0; i < frame_; ++i) {
        spectrum_[i] = {input_[i] * window_[i], 0};
        energy += input_[i] * input_[i];
    }
    fft(false);

    if (energy < frame_ * 1e-10f) {
        bootstrapHops_ = 0;
        elevatedHops_ = 0;
        if (silent_ < silenceHops_ && ++silent_ == silenceHops_) resetNoiseEstimator();
    } else {
        silent_ = 0;
    }
    // The first two active windows can still contain silence. Keep their audio
    // in the overlap-add, but keep their low powers out of the minimum history.
    if (silent_ == 0 && (age_ != 0 || ++bootstrapHops_ == kBootstrapHops)) updateGains();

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

void SpectralDenoiserV2::updateGains() noexcept {
    Bins power;
    for (int k = 0; k < bins_; ++k) power[k] = std::norm(spectrum_[k]);
    if (age_ == 0) {
        bandBaseline_.fill(1.0f);
        for (auto& block : history_) std::fill_n(block.begin(), bins_, kNoMinimum);
        for (int k = 0; k < bins_; ++k) {
            smoothed_[k] = std::max(power[k], kPowerFloor);
            noise_[k] = smoothed_[k];
        }
    }

    std::array<double, kMaxBins> prefix;
    double sum = 0;
    const bool seeding = age_ < kSeedHops;
    const float smooth = seeding ? 1.0f / (age_ + 1) : smoothStep_;
    for (int k = 0; k < bins_; ++k) {
        smoothed_[k] += smooth * (std::max(power[k], kPowerFloor) - smoothed_[k]);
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

    Bins tone;
    Bins stationary;
    std::fill_n(stationary.begin(), bins_, 0.0f);
    Bands bandPower {};
    Bands bandWeight {};
    for (int k = 0; k < bins_; ++k) {
        const int left = std::max(0, k - 1);
        const int right = std::min(bins_ - 1, k + 1);
        tone[k] = std::max({tonal[left], tonal[k], tonal[right]});
        // A nearly constant, isolated peak is a candidate for suppression.
        // Compare the lobe shape as well as its level so moving pitches and
        // voiced harmonic stacks keep their foreground protection.
        const float level = smoothed_[k];
        const bool stablePeak = tonal[k] > 0.7f &&
            level >= 0.97f * std::max(smoothed_[left], smoothed_[right]) &&
            power[k] >= 0.78f * std::max(power[left], power[right]) &&
            power[k] >= 0.76f * level && power[k] <= 1.32f * level &&
            std::abs((power[right] - power[left]) / power[k] -
                     (smoothed_[right] - smoothed_[left]) / level) < 0.17f &&
            !hasRelatedPeak(k);
        float& persistence = linePersistence_[k];
        persistence = std::clamp(persistence + (stablePeak ? lineStep_ : -6.0f * lineStep_), 0.0f, 1.0f);
        const float line = confidence(persistence, 0.75f, 1.0f);
        if (line > 0) {
            const int first = std::max(0, k - kLineRadius);
            const int last = std::min(bins_ - 1, k + kLineRadius);
            for (int j = first; j <= last; ++j) stationary[j] = std::max(stationary[j], line);
        }

        float& minimum = history_[block_][k];
        if (seeding) {
            // Average several complete windows before retaining minima. A
            // single noisy periodogram can seed bins with deep random nulls.
            minimum = smoothed_[k];
            noise_[k] = smoothed_[k];
        } else {
            minimum = std::min(minimum, smoothed_[k]);

            // A lower envelope rejects short bursts. The rise cap follows
            // broadband changes while guarding tonal foreground peaks.
            float envelope = minimum;
            for (const auto& block : history_) envelope = std::min(envelope, block[k]);
            const float rise = fastRise_ + tone[k] * (slowRise_ - fastRise_);
            noise_[k] = std::clamp(noise_[k] * rise, kPowerFloor, envelope * 2.2f);
        }

        const float weight = 1.0f - tone[k];
        const int band = k * bands_ / bins_;
        bandPower[band] += weight * std::min(40.0f, power[k] / noise_[k]);
        bandWeight[band] += weight;
    }

    Bands attack;
    const float noiseScale = updateBandAttacks(bandPower, bandWeight, attack);
    if (noiseScale > 1.0f) {
        // A common, sustained level jump invalidates old broadband minima.
        // Preserve the history around tonal foreground peaks.
        for (int k = 0; k < bins_; ++k) {
            const float scale = 1.0f + (1.0f - tone[k]) * (noiseScale - 1.0f);
            noise_[k] *= scale;
            for (auto& block : history_) {
                if (block[k] != kNoMinimum) block[k] *= scale;
            }
        }
    }

    std::array<double, kMaxBins> backgroundPrefix;
    double backgroundSum = 0;
    for (int k = 0; k < bins_; ++k) {
        backgroundSum += noise_[k];
        backgroundPrefix[k] = backgroundSum;
    }

    const float startup = std::min(1.0f, static_cast<float>(age_) / startupHops_);
    Bins target;
    for (int k = 0; k < bins_; ++k) {
        const int lo = std::max(0, k - 8);
        const int hi = std::min(bins_ - 1, k + 8);
        const double background = backgroundPrefix[hi] - (lo > 0 ? backgroundPrefix[lo - 1] : 0);
        const double foreground = prefix[hi] - (lo > 0 ? prefix[lo - 1] : 0);
        // A rise shared by neighboring bins is more likely to be a breath
        // or a syllable than a random peak in stationary noise.
        const float ratio = static_cast<float>(foreground / std::max(background, static_cast<double>(kPowerFloor)));
        const float detail = confidence(ratio, 0.95f, 2.25f) * 0.86f;
        const float localAttack = attack[k * bands_ / bins_];
        const float protectedGain = std::max({detail, localAttack, tone[k] * 0.96f});
        target[k] = 1.0f - startup * (1.0f - floorGain_) * (1.0f - protectedGain);
    }
    for (int k = 0; k < bins_; ++k) {
        const float nearby = (target[std::max(0, k - 1)] + 2 * target[k] +
                              target[std::min(bins_ - 1, k + 1)]) * 0.25f;
        const float foregroundGain = tonal[k] > 0 ? std::max(target[k], nearby) : nearby;
        const float desired = foregroundGain - stationary[k] * (foregroundGain - floorGain_);
        gain_[k] += (desired > gain_[k] ? openStep_ : closeStep_) * (desired - gain_[k]);
    }
    if (++blockAge_ == blockHops_) {
        blockAge_ = 0;
        block_ = (block_ + 1) % kHistory;
        std::fill_n(history_[block_].begin(), bins_, kNoMinimum);
    }
    if (age_ < std::max(startupHops_, kSeedHops)) ++age_;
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
