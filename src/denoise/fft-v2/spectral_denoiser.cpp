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
constexpr double kPi = 3.14159265358979323846;
constexpr float kBassProtectionHz = 450.0f;
constexpr float kPitchProtectionHz = 3000.0f;

unsigned long boundedRate(unsigned long rate) {
    // Keep time and filter coefficients finite for an invalid host rate.
    return std::clamp(rate, 1000UL, 768000UL);
}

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

bool isPeak(float left, float center, float right) noexcept {
    return center >= left && center > right;
}

template <std::size_t Size>
std::array<float, Size / 4 + 1> pitchCorrelations(
        const std::array<float, Size>& ring, int position, int minLag, int maxLag) noexcept {
    std::array<float, Size> signal;
    for (std::size_t i = 0; i < Size; ++i) {
        signal[i] = ring[(position + i) % Size];
    }
    constexpr int first = static_cast<int>(Size / 4);
    float presentPower = 0;
    for (int i = first; i < static_cast<int>(Size); i += 2) presentPower += signal[i] * signal[i];
    std::array<float, Size / 4 + 1> correlations {};
    for (int lag = minLag; lag <= maxLag; ++lag) {
        float cross = 0;
        float delayedPower = 0;
        for (int i = first; i < static_cast<int>(Size); i += 2) {
            const float delayed = signal[i - lag];
            cross += signal[i] * delayed;
            delayedPower += delayed * delayed;
        }
        correlations[lag] = cross / std::sqrt(std::max(presentPower * delayedPower, kPowerFloor * kPowerFloor));
    }
    return correlations;
}
}  // namespace

SpectralDenoiserV2::SpectralDenoiserV2(unsigned long sampleRate) noexcept
    : frame_(frameForRate(boundedRate(sampleRate))), hop_(frame_ / 2), bins_(hop_ + 1),
      bands_(std::clamp(bins_ / 48, 2, kMaxBands)) {
    sampleRate = boundedRate(sampleRate);
    const double time = static_cast<double>(hop_) / sampleRate;
    binHz_ = static_cast<float>(sampleRate) / frame_;
    blockHops_ = std::max(2, static_cast<int>(std::round(0.12 / time)));
    startupHoldHops_ = std::max(1, static_cast<int>(std::round(0.24 / time)));
    startupHops_ = std::max(startupHoldHops_ + 1, static_cast<int>(std::round(0.65 / time)));
    fricativeFadeHops_ = std::max(startupHops_ + 1, static_cast<int>(std::round(1.20 / time)));
    silenceHops_ = std::max(1, static_cast<int>(std::round(3.0 / time)));
    noiseStepHops_ = std::max(1, static_cast<int>(std::round(0.60 / time)));
    gradualRiseHops_ = std::max(noiseStepHops_ + 1, static_cast<int>(std::round(1.25 / time)));
    localStepHops_ = std::max(2 * blockHops_, static_cast<int>(std::round(0.38 / time)));
    unvoicedHoldHops_ = std::max(1, static_cast<int>(std::round(0.13 / time)));
    unvoicedMaxHops_ = std::max(unvoicedHoldHops_ + 1, static_cast<int>(std::round(1.25 / time)));
    transientSamples_ = std::clamp(static_cast<int>(sampleRate / 500), 1, frame_ / 8);
    pitchDecimation_ = static_cast<int>((sampleRate + 3999) / 4000);
    const double pitchRate = static_cast<double>(sampleRate) / pitchDecimation_;
    pitchRate_ = static_cast<float>(pitchRate);
    pitchMinLag_ = std::max(1, static_cast<int>(std::round(pitchRate / 350)));
    pitchMaxLag_ = std::min(kPitchSamples / 8, static_cast<int>(std::round(pitchRate / 65)));
    bassMinLag_ = std::max(1, static_cast<int>(std::round(pitchRate / 320)));
    bassMaxLag_ = std::min(kBassPitchSamples / 12, static_cast<int>(std::round(pitchRate / 135)));
    pitchLowPassStep_ = step(1.0 / pitchRate, 1.0 / (2 * kPi * 900));
    // Anti-alias the bass signal before the additional 2:1 decimation.
    const double bassCutoff = std::min(500.0, 0.225 * pitchRate);
    const double angle = 2 * kPi * bassCutoff / pitchRate;
    const double cosine = std::cos(angle);
    const double alpha = std::sin(angle) / std::sqrt(2.0);
    bassFilterFeed_ = static_cast<float>((1 - cosine) / (2 * (1 + alpha)));
    bassFilterFeedback1_ = static_cast<float>(2 * cosine / (1 + alpha));
    bassFilterFeedback2_ = static_cast<float>((alpha - 1) / (1 + alpha));
    humHoldHops_ = std::max(1, static_cast<int>(std::round(0.40 / time)));
    humPowerStep_ = step(time, 0.12);
    // Unity at resonance, about 2 Hz wide. Adjacent voice pitches do
    // not share the same notch even when they occupy the same FFT bin.
    const double bandwidth = std::tan(2 * kPi / sampleRate);
    humFeed_ = bandwidth / (1 + bandwidth);
    humDecay_ = (1 - bandwidth) / (1 + bandwidth);
    for (std::size_t family = 0; family < hum_.size(); ++family) {
        const double hz = 50 + 10 * family;
        auto& lines = hum_[family].lines;
        for (std::size_t i = 0; i < lines.size(); ++i) {
            lines[i].feedback = 2 * std::cos(2 * kPi * hz * (i + 1) / sampleRate) / (1 + bandwidth);
        }
    }
    // Use finer partitions in the low frequencies, where motor noise
    // often changes without affecting the rest of the spectrum.
    noiseBandEdges_[0] = 0;
    for (double hz : {750., 1600., 3000., 5200., 8500., 13000., 19000.}) {
        const int edge = static_cast<int>(hz * frame_ / sampleRate + 0.5);
        if (edge >= bins_ - 6) break;
        if (edge - noiseBandEdges_[numNoiseBands_] >= 6) noiseBandEdges_[++numNoiseBands_] = edge;
    }
    noiseBandEdges_[++numNoiseBands_] = bins_;
    smoothStep_ = step(time, 0.075);
    openStep_ = step(time, 0.010);
    closeStep_ = step(time, 0.060);
    broadbandStep_ = step(time, 0.40);
    // Once confirmed, let an ambiguous rise change the floor by up to 40 dB/s.
    gradualNoiseScaleLimit_ = static_cast<float>(std::pow(10.0, 4.0 * time));
    onsetStep_ = step(time, 0.015);
    lineStep_ = static_cast<float>(time / 1.5);
    onsetThresholdScale_ = std::max(1.0f, std::sqrt(513.0f / bins_));
    slowRise_ = static_cast<float>(std::pow(10.0, 0.3 * time));
    fastRise_ = static_cast<float>(std::pow(10.0, 1.8 * time));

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
    pitchSignal_.fill(0.0f);
    bassPitchSignal_.fill(0.0f);
    pitchSum_ = pitchLow_ = pitchHigh_ = pitchBias_ = bassDc_ = 0.0f;
    bassFilterDelay1_ = bassFilterDelay2_ = 0.0f;
    pitchCount_ = pitchPosition_ = bassPosition_ = 0;
    resetMainsHum();
    resetNoiseEstimator();
}

void SpectralDenoiserV2::resetMainsHum() noexcept {
    humReference_ = 0;
    for (auto& family : hum_) {
        family.evidence = 0;
        family.gain = 0;
        for (auto& line : family.lines) {
            line.delay1 = line.delay2 = 0;
            line.power = 0;
        }
    }
}

void SpectralDenoiserV2::resetNoiseEstimator() noexcept {
    std::fill_n(gain_.begin(), bins_, 1.0f);
    std::fill_n(linePersistence_.begin(), bins_, 0.0f);
    std::fill_n(localFloor_.begin(), bins_, 0.0f);
    age_ = 0;
    block_ = 0;
    blockAge_ = 0;
    bootstrapHops_ = 0;
    broadbandRiseHops_ = 0.0f;
    abruptRiseHops_ = 0;
    stationaryRiseHops_ = 0;
    fastBroadbandRise_ = false;
    localRiseHops_.fill(0);
    unvoicedBands_.fill({});
    pitchHold_ = bassHold_ = 0;
    pitchCheckCountdown_ = 0;
    subBassPersistence_ = 0;
    subBassLevel_ = 0;
    stationaryPitchHz_ = 0;
    stationaryPitchBlocks_ = 0;
    confirmedStationaryPitchHz_ = 0;
    stationaryPitchMemoryBlocks_ = 0;
    frameEnergy_ = 0.0f;
    levelDropChecked_ = false;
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
        const float clean = std::isfinite(sample) ? std::clamp(sample, -16.0f, 16.0f) : 0.0f;
        input_[hop_ + position_] = clean;
        trackPitchSample(clean);
        output[i] = ready_[position_];
        if (++position_ == hop_) {
            processFrame();
            position_ = 0;
        }
    }
}

void SpectralDenoiserV2::trackPitchSample(float sample) noexcept {
    pitchSum_ += sample;
    if (++pitchCount_ != pitchDecimation_) return;
    const float average = pitchSum_ / pitchDecimation_;
    pitchSum_ = 0;
    pitchCount_ = 0;
    // Emphasize the harmonics above low-frequency fan noise. The second
    // pass keeps the decimated signal away from the Nyquist band.
    pitchLow_ += pitchLowPassStep_ * (average - pitchLow_);
    pitchHigh_ += pitchLowPassStep_ * (pitchLow_ - pitchHigh_);
    const float band = pitchLow_ - pitchHigh_;
    pitchBias_ += 0.45f * (band - pitchBias_);
    pitchSignal_[pitchPosition_] = band - pitchBias_;
    pitchPosition_ = (pitchPosition_ + 1) & (kPitchSamples - 1);
    const float bass = bassFilterFeed_ * average + bassFilterDelay1_;
    bassFilterDelay1_ = 2 * bassFilterFeed_ * average + bassFilterFeedback1_ * bass + bassFilterDelay2_;
    bassFilterDelay2_ = bassFilterFeed_ * average + bassFilterFeedback2_ * bass;
    if (pitchPosition_ % 2 == 0) {
        bassDc_ += 0.07f * (bass - bassDc_);
        bassPitchSignal_[bassPosition_] = bass - bassDc_;
        bassPosition_ = (bassPosition_ + 1) & (kBassPitchSamples - 1);
    }
}

bool SpectralDenoiserV2::hasPitchBandEnergy(float power, float cutoff) const noexcept {
    // Check the original spectrum before trusting the decimated pitch signal.
    // An out-of-band line can alias into a plausible pitch after decimation.
    float inBand = 0.0f;
    const int last = std::min(hop_, static_cast<int>(cutoff / binHz_));
    for (int k = 0; k <= last; ++k) inBand += smoothed_[k];
    return inBand >= 0.01f * power;
}

bool SpectralDenoiserV2::hasVoicedPitch(float power) const noexcept {
    if (!hasPitchBandEnergy(power, 1000.0f)) return false;
    const auto correlations = pitchCorrelations(pitchSignal_, pitchPosition_, pitchMinLag_ - 1, 2 * pitchMaxLag_);
    for (int lag = pitchMinLag_; lag <= pitchMaxLag_; ++lag) {
        if (correlations[lag] > 0.24f && correlations[2 * lag] > 0.18f &&
            isPeak(correlations[lag - 1], correlations[lag], correlations[lag + 1])) return true;
    }
    return false;
}

bool SpectralDenoiserV2::hasBassPitch(float power) const noexcept {
    if (!hasPitchBandEnergy(power, kBassProtectionHz)) return false;
    // Average several periods in a longer history. A bass fundamental can
    // be much clearer here than in the whitened pitch signal.
    const auto correlations = pitchCorrelations(bassPitchSignal_, bassPosition_, bassMinLag_ - 1, 3 * bassMaxLag_);
    for (int lag = bassMinLag_; lag <= bassMaxLag_; ++lag) {
        const float score = 0.50f * correlations[lag] + 0.30f * correlations[2 * lag] + 0.20f * correlations[3 * lag];
        if (score > 0.11f &&
            isPeak(correlations[lag - 1], correlations[lag], correlations[lag + 1])) return true;
    }
    return false;
}

SpectralDenoiserV2::BandFlags SpectralDenoiserV2::protectUnvoicedBands(
        const std::array<double, kMaxBins>& prefix) noexcept {
    BandFlags protectedBands {};
    if (age_ < startupHops_) return protectedBands;
    for (int band = 0; band < numNoiseBands_; ++band) {
        const int first = noiseBandEdges_[band];
        const int end = noiseBandEdges_[band + 1];
        // Low bands already have periodic foreground protection and are
        // where the existing fast tracking helps with fan rumble.
        if (first * binHz_ < 1500.0f) continue;
        double background = 0.0;
        for (int k = first; k < end; ++k) background += noiseFloorAt(k);
        const float lift = static_cast<float>((prefix[end - 1] - prefix[first - 1]) / background);
        auto& foreground = unvoicedBands_[band];
        if (lift >= (foreground.hold == 0 ? 1.65f : 1.30f)) {
            if (foreground.age < unvoicedHoldHops_ && abruptRiseHops_ > 0 && lift >= 3.0f) {
                // Let the local estimator confirm a sharp, large step
                // with its usual test for sustained support across the band.
                foreground.age = unvoicedMaxHops_;
            }
            foreground.hold = unvoicedHoldHops_;
        } else {
            foreground.hold = std::max(0, foreground.hold - 1);
        }
        protectedBands[band] = foreground.hold != 0 && foreground.age < unvoicedMaxHops_;
        foreground.age = foreground.hold == 0 ? 0 : std::min(unvoicedMaxHops_, foreground.age + 1);
    }
    return protectedBands;
}

void SpectralDenoiserV2::adaptNoiseBands(const Bins& tone, float power, const BandFlags& protectedBands) noexcept {
    bool checkPitch = false;
    bool checkBass = false;
    for (int band = 0; band < numNoiseBands_; ++band) {
        const int first = noiseBandEdges_[band];
        const int end = noiseBandEdges_[band + 1];
        float support = 0;
        for (int k = first; k < end; ++k) {
            if (localFloor_[k] > noise_[k]) {
                localFloor_[k] = std::min(localFloor_[k], 1.60f * smoothed_[k]);
                checkPitch |= k * binHz_ < kPitchProtectionHz;
                checkBass |= k * binHz_ < kBassProtectionHz;
            } else {
                localFloor_[k] = 0.0f;
            }
            support += (1.0f - tone[k]) *
                confidence(smoothed_[k] / std::max(noise_[k], localFloor_[k]), 1.65f, 2.4f);
        }
        int& hops = localRiseHops_[band];
        if (protectedBands[band]) {
            hops = 0;
        } else if (support >= 0.58f * (end - first)) {
            hops = std::min(localStepHops_, hops + 1);
        } else {
            hops = std::max(0, hops - 2);
        }
        if (hops >= localStepHops_ / 2) {
            checkPitch |= first * binHz_ < kPitchProtectionHz;
            checkBass |= first * binHz_ < kBassProtectionHz;
        }
    }

    // A broadband rise in the lower bands can also be a vowel underneath
    // the noise. Listen for periodicity even when no FFT bin is very tonal.
    pitchHold_ = std::max(0, pitchHold_ - 1);
    bassHold_ = std::max(0, bassHold_ - 1);
    if (pitchCheckCountdown_ == 0) {
        if (checkPitch && hasVoicedPitch(power)) pitchHold_ = 2 * blockHops_;
        if (checkBass && hasBassPitch(power)) bassHold_ = 2 * blockHops_;
        if (checkPitch || checkBass) pitchCheckCountdown_ = 2;
    } else {
        --pitchCheckCountdown_;
    }
    for (int band = 0; band < numNoiseBands_; ++band) {
        if (localRiseHops_[band] != localStepHops_) continue;
        const int previous = (block_ + kHistory - 1) % kHistory;
        for (int k = noiseBandEdges_[band]; k < noiseBandEdges_[band + 1]; ++k) {
            // Keep this newer floor separate from the minimum history. If
            // periodic foreground appears, its protection takes precedence.
            const float recent = std::min(history_[block_][k], history_[previous][k]);
            const float floor = std::max(noise_[k], localFloor_[k]);
            localFloor_[k] = floor + (1.0f - tone[k]) * std::max(0.0f, recent * 1.40f - floor);
        }
        localRiseHops_[band] = 0;
    }
}

float SpectralDenoiserV2::noiseFloorAt(int bin) const noexcept {
    const float hz = bin * binHz_;
    const bool voiced = (pitchHold_ != 0 && hz < kPitchProtectionHz) ||
                        (bassHold_ != 0 && hz < kBassProtectionHz);
    return voiced ? noise_[bin] : std::max(noise_[bin], localFloor_[bin]);
}

void SpectralDenoiserV2::suppressStationarySubBass(Bins& stationary) noexcept {
    const int end = std::min(hop_, static_cast<int>(250.0f / binHz_));
    float average = 0.5f * smoothed_[0];
    float moment = 0;
    for (int k = 1; k <= end; ++k) {
        average += smoothed_[k];
        moment += k * smoothed_[k];
    }
    // At the low edge of a real FFT, the negative-frequency image of a
    // sub-bass line can make its individual bins fluctuate. The total
    // lobe energy and its centroid remain stable.
    subBassLevel_ += humPowerStep_ * (average - subBassLevel_);
    const bool steadySubBass = moment * binHz_ < 44.0f * average &&
        average >= 0.72f * subBassLevel_ && average <= 1.32f * subBassLevel_;
    subBassPersistence_ = std::clamp(subBassPersistence_ +
        (steadySubBass ? lineStep_ : -6.0f * lineStep_), 0.0f, 1.0f);
    const float line = confidence(subBassPersistence_, 0.75f, 1.0f);
    const int last = std::min(hop_, static_cast<int>(85.0f / binHz_));
    for (int k = 0; k <= last; ++k) stationary[k] = std::max(stationary[k], line);
}

void SpectralDenoiserV2::suppressStationaryHarmonics(Bins& stationary) noexcept {
    // Adjacent harmonics can overlap in a short FFT and make individual peaks
    // fluctuate. A stable period across several FFT blocks confirms the stack.
    constexpr int holdBlocks = 12;
    constexpr int resumeBlocks = 2;
    constexpr int rememberBlocks = 24;
    if (blockAge_ == 0) {
        stationaryPitchMemoryBlocks_ = std::max(0, stationaryPitchMemoryBlocks_ - 1);
        const auto correlations = pitchCorrelations(pitchSignal_, pitchPosition_, pitchMinLag_ - 1, pitchMaxLag_ + 1);
        float hz = 0;
        for (int lag = pitchMinLag_; lag <= pitchMaxLag_; ++lag) {
            const float center = correlations[lag];
            const float left = correlations[lag - 1];
            const float right = correlations[lag + 1];
            if (center < 0.96f || center <= left || center <= right) continue;
            const float offset = (right - left) / (2.0f * (2.0f * center - left - right));
            hz = pitchRate_ / (lag + offset);
            break;
        }
        if (hz == 0.0f || std::abs(hz - stationaryPitchHz_) > 0.5f) {
            stationaryPitchHz_ = hz;
            stationaryPitchBlocks_ = 0;
        } else {
            stationaryPitchBlocks_ = std::min(holdBlocks, stationaryPitchBlocks_ + 1);
        }
    }
    // Reacquire a previously confirmed stack once its stable pitch comes
    // back. During an interruption, require fresh evidence before masking.
    const bool restored = stationaryPitchMemoryBlocks_ > 0 &&
        std::abs(stationaryPitchHz_ - confirmedStationaryPitchHz_) <= 0.5f;
    if (stationaryPitchBlocks_ < (restored ? resumeBlocks : holdBlocks)) return;
    if (!restored) confirmedStationaryPitchHz_ = stationaryPitchHz_;
    stationaryPitchMemoryBlocks_ = rememberBlocks;
    const float strongest = *std::max_element(smoothed_.begin(), smoothed_.begin() + bins_);
    for (int harmonic = 1; harmonic <= 6; ++harmonic) {
        const int bin = static_cast<int>(stationaryPitchHz_ * harmonic / binHz_ + 0.5f);
        if (bin >= bins_) break;
        const float peak = std::max({smoothed_[std::max(0, bin - 1)], smoothed_[bin], smoothed_[std::min(bins_ - 1, bin + 1)]});
        if (peak < 0.008f * strongest) continue;
        const int first = std::max(0, bin - kLineRadius);
        const int last = std::min(bins_ - 1, bin + kLineRadius);
        std::fill(stationary.begin() + first, stationary.begin() + last + 1, 1.0f);
    }
}

void SpectralDenoiserV2::removeMainsHum() noexcept {
    float energy = 0;
    for (int i = 0; i < hop_; ++i) energy += ready_[i] * ready_[i];
    if (energy < 1e-20f) {
        resetMainsHum();
        return;
    }
    std::array<std::array<float, kMaxFrame / 2>, 2> residue;
    humReference_ += humPowerStep_ * (energy - humReference_);
    for (std::size_t family = 0; family < hum_.size(); ++family) {
        auto& state = hum_[family];
        std::fill_n(residue[family].begin(), hop_, 0.0f);
        for (std::size_t index = 0; index < state.lines.size(); ++index) {
            auto& line = state.lines[index];
            // Most input has no mains fundamental. Avoid running the
            // higher resonators until there is a potential line to follow.
            if (index > 0 && state.evidence == 0 && state.gain == 0 &&
                state.lines[0].power < 0.08f * humReference_) {
                line.delay1 = line.delay2 = 0;
                line.power = 0;
                continue;
            }
            float power = 0;
            for (int i = 0; i < hop_; ++i) {
                const double x = ready_[i];
                const double y = humFeed_ * x + line.delay1;
                line.delay1 = line.feedback * y + line.delay2;
                line.delay2 = -humFeed_ * x - humDecay_ * y;
                residue[family][i] += static_cast<float>(y);
                power += static_cast<float>(y * y);
            }
            line.power += humPowerStep_ * (power - line.power);
        }
        const auto& lines = state.lines;
        const float harmonics = lines[1].power + lines[2].power + lines[3].power;
        const bool mains = lines[0].power > 0.10f * humReference_ &&
                           harmonics > 0.04f * humReference_;
        state.evidence = mains ? std::min(humHoldHops_, state.evidence + 1) : std::max(0, state.evidence - 2);
    }
    for (std::size_t family = 0; family < hum_.size(); ++family) {
        auto& state = hum_[family];
        const float desired = state.evidence == humHoldHops_ ? 1.0f - floorGain_ : 0.0f;
        const float start = state.gain;
        state.gain += (desired > start ? closeStep_ : openStep_) * (desired - start);
        if (state.gain < 1e-5f && desired == 0) state.gain = 0;
        if (floorGain_ == 1.0f || (start == 0 && state.gain == 0)) continue;
        float power = 0;
        float cross = 0;
        for (int i = 0; i < hop_; ++i) {
            power += residue[family][i] * residue[family][i];
            cross += ready_[i] * residue[family][i];
        }
        // A resonator keeps ringing after an interruption. Limit reduction
        // to the portion still supported by the samples in this hop.
        const float aligned = std::clamp(cross / std::max(power, kPowerFloor), 0.0f, 1.0f);
        const float increment = (state.gain - start) / hop_;
        for (int i = 0; i < hop_; ++i) {
            ready_[i] -= residue[family][i] * aligned * std::min(1.0f - floorGain_, start + i * increment);
        }
    }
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

    // Even a sharp breath can raise every band. A simultaneous increase
    // in an established stationary line corroborates a noise step.
    const auto [lowest, highest] = std::minmax_element(lift.begin(), lift.begin() + bands_);
    const float strongRise = confidence(*lowest, 3.5f, 5.5f);
    const bool uniform = *highest < (1.50f + 0.25f * strongRise) * *lowest;
    // After gradual adaptation starts, the lift becomes less uniform as the
    // floors catch up. Stop when the rise is absorbed or a band falls away.
    if (broadbandRiseHops_ >= gradualRiseHops_ && (*lowest < 0.80f || average <= 1.12f)) {
        broadbandRiseHops_ = 0.0f;
    }
    if (broadbandRiseHops_ < gradualRiseHops_) {
        const bool uniformRise = age_ >= kSeedHops && uniform && *lowest > 1.65f;
        if (uniformRise && broadbandRiseHops_ < blockHops_) {
            fastBroadbandRise_ = stationaryRiseHops_ != 0 ||
                (broadbandRiseHops_ > 0.0f && fastBroadbandRise_);
        }
        const float riseRate = fastBroadbandRise_ ? 1.0f + 2.0f * strongRise : 1.0f;
        broadbandRiseHops_ = uniformRise ? broadbandRiseHops_ + riseRate
                                        : std::max(0.0f, broadbandRiseHops_ - 2.0f);
    }
    const int confirmHops = fastBroadbandRise_ ? noiseStepHops_ : gradualRiseHops_;
    if (broadbandRiseHops_ >= confirmHops) {
        const float scale = fastBroadbandRise_ ? average : std::min(average, gradualNoiseScaleLimit_);
        for (int band = 0; band < bands_; ++band) bandLevel_[band] /= scale;
        attack.fill(0);
        broadbandRiseHops_ = fastBroadbandRise_ ? 0.0f : static_cast<float>(gradualRiseHops_);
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
        if (broadbandRiseHops_ == 0.0f) bandBaseline_[band] += broadbandStep_ * (level[band] - bandBaseline_[band]);
    }
    return 1.0f;
}

void SpectralDenoiserV2::processFrame() noexcept {
    float energy = 0;
    float firstHalfEnergy = 0;
    float recent = 0;
    float previous = 0;
    float earlier = 0;
    float peak = 0;
    bool abruptRise = false;
    int untilBucket = transientSamples_;
    for (int i = 0; i < frame_; ++i) {
        spectrum_[i] = {input_[i] * window_[i], 0};
        const float power = input_[i] * input_[i];
        recent += power;
        energy += power;
        if (i == hop_ - 1) firstHalfEnergy = energy;
        if (--untilBucket == 0 || i == frame_ - 1) {
            peak = std::max(peak, earlier + previous + recent);
            // A short, sustained step can open the fast broadband path.
            // Require a complete bucket after the edge to exclude pops.
            abruptRise |= untilBucket == 0 && earlier > transientSamples_ * 1e-16f &&
                previous >= 2.0f * earlier && recent >= std::max(4.5f * earlier, 0.8f * previous);
            earlier = previous;
            previous = recent;
            recent = 0;
            untilBucket = transientSamples_;
        }
    }
    fft(false);

    // A localized pop should pass through, but must not leave a broadband
    // rise in the estimator after the samples that caused it are gone.
    const bool transient = peak > 0.80f * energy && peak > frame_ * 1e-7f;
    const float secondHalfEnergy = energy - firstHalfEnergy;
    const bool levelDrop = energy < 0.35f * frameEnergy_;
    const bool completeLevelDrop = levelDrop &&
        firstHalfEnergy >= 0.35f * secondHalfEnergy && secondHalfEnergy >= 0.35f * firstHalfEnergy;
    frameEnergy_ += smoothStep_ * (energy - frameEnergy_);
    if (!levelDrop) levelDropChecked_ = false;
    abruptRiseHops_ = abruptRise ? blockHops_ : std::max(0, abruptRiseHops_ - 1);
    if (energy < frame_ * 1e-16f) {
        bootstrapHops_ = 0;
        broadbandRiseHops_ = 0.0f;
        abruptRiseHops_ = 0;
        stationaryRiseHops_ = 0;
        pitchHold_ = bassHold_ = 0;
        stationaryPitchHz_ = 0;
        stationaryPitchBlocks_ = 0;
        stationaryPitchMemoryBlocks_ = 0;
        localRiseHops_.fill(0);
        unvoicedBands_.fill({});
        if (silent_ < silenceHops_ && ++silent_ == silenceHops_) resetNoiseEstimator();
    } else {
        silent_ = 0;
    }
    // The first two active windows can still contain silence. Keep their audio
    // in the overlap-add, but keep their low powers out of the minimum history.
    if (!transient && silent_ == 0 && (age_ != 0 || ++bootstrapHops_ == kBootstrapHops)) {
        // Inspect the first full frame after the drop. Looking for an onset
        // in every subsequent quiet frame can reopen a flat noise bed.
        updateGains(completeLevelDrop && !levelDropChecked_);
        levelDropChecked_ |= completeLevelDrop;
    }

    for (int k = 0; k < bins_; ++k) {
        if (!transient && floorGain_ < 1.0f) spectrum_[k] *= std::max(gain_[k], floorGain_);
        if (k > 0 && k < hop_) spectrum_[frame_ - k] = std::conj(spectrum_[k]);
    }
    fft(true);

    const float scale = 1.0f / frame_;
    for (int i = 0; i < frame_; ++i) accum_[i] += spectrum_[i].real() * scale * window_[i];
    std::copy_n(accum_.begin(), hop_, ready_.begin());
    removeMainsHum();
    std::copy_n(accum_.begin() + hop_, hop_, accum_.begin());
    std::fill_n(accum_.begin() + hop_, hop_, 0);
    std::copy_n(input_.begin() + hop_, hop_, input_.begin());
}

void SpectralDenoiserV2::adaptNoiseDrop(const Bins& power) noexcept {
    if (bands_ < 4) return;
    Bands ratios;
    for (int band = 0; band < bands_; ++band) {
        const int first = (band * bins_ + bands_ - 1) / bands_;
        const int end = ((band + 1) * bins_ + bands_ - 1) / bands_;
        double previous = 0;
        double current = 0;
        for (int k = first; k < end; ++k) {
            previous += smoothed_[k];
            current += power[k];
        }
        ratios[band] = static_cast<float>(current / previous);
    }
    std::sort(ratios.begin(), ratios.begin() + bands_);
    const float quietBands = ratios[(bands_ - 1) / 4];
    // All bands have dropped and only a few contain excess energy. Estimate
    // the new noise level from the quieter bands so an onset can still open.
    if (ratios[bands_ - 1] >= 0.25f || ratios[bands_ - 2] <= 1.65f * quietBands) return;

    const float scale = std::max(0.0001f, quietBands);
    for (int k = 0; k < bins_; ++k) {
        smoothed_[k] = std::max(kPowerFloor, smoothed_[k] * scale);
        noise_[k] = std::max(kPowerFloor, noise_[k] * scale);
        localFloor_[k] *= scale;
        for (auto& block : history_) {
            if (block[k] != kNoMinimum) block[k] = std::max(kPowerFloor, block[k] * scale);
        }
    }
}

void SpectralDenoiserV2::updateGains(bool completeLevelDrop) noexcept {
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
    if (completeLevelDrop && age_ >= startupHops_) adaptNoiseDrop(power);

    std::array<double, kMaxBins> prefix;
    double sum = 0;
    const bool seeding = age_ < kSeedHops;
    const bool holdBroadbandFloor = broadbandRiseHops_ != 0.0f && !fastBroadbandRise_;
    const float smooth = seeding ? 1.0f / (age_ + 1) : smoothStep_;
    bool stationaryRise = false;
    for (int k = 0; k < bins_; ++k) {
        stationaryRise |= abruptRiseHops_ != 0 && linePersistence_[k] >= 0.35f &&
            k * binHz_ >= 60.0f && k * binHz_ < kPitchProtectionHz && power[k] >= 2.5f * smoothed_[k];
        smoothed_[k] += smooth * (std::max(power[k], kPowerFloor) - smoothed_[k]);
        sum += smoothed_[k];
        prefix[k] = sum;
    }
    stationaryRiseHops_ = stationaryRise ? blockHops_ : std::max(0, stationaryRiseHops_ - 1);
    const BandFlags protectedBands = protectUnvoicedBands(prefix);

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
    int noiseBand = 0;
    for (int k = 0; k < bins_; ++k) {
        if (k == noiseBandEdges_[noiseBand + 1]) ++noiseBand;
        const int left = std::max(0, k - 1);
        const int right = std::min(bins_ - 1, k + 1);
        tone[k] = std::max({tonal[left], tonal[k], tonal[right]});
        // Fan harmonics can remain stationary just like isolated peaks.
        // Changes in the lobe shape or level interrupt the evidence.
        const float level = smoothed_[k];
        const bool stablePeak = tonal[k] > 0.7f &&
            level >= 0.97f * std::max(smoothed_[left], smoothed_[right]) &&
            power[k] >= 0.78f * std::max(power[left], power[right]) &&
            power[k] >= 0.76f * level && power[k] <= 1.32f * level &&
            std::abs((power[right] - power[left]) / power[k] -
                     (smoothed_[right] - smoothed_[left]) / level) < 0.17f;
        float& persistence = linePersistence_[k];
        if (stablePeak) {
            const float shape = (power[right] - power[left]) / power[k];
            // Compare against the start of the run as well as the moving average.
            // A slow pitch modulation can otherwise accumulate stationary evidence.
            if (persistence > 0.0f && std::abs(shape - lineShape_[k]) > 0.09f) persistence = 0.0f;
            if (persistence == 0.0f) lineShape_[k] = shape;
        }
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
            // Keep collecting minima, but let the established floor rise
            // only once the foreground has ended or outlasted its hold.
            const bool holdFloor = holdBroadbandFloor || protectedBands[noiseBand];
            const float rise = holdFloor ? 1.0f : fastRise_ + tone[k] * (slowRise_ - fastRise_);
            noise_[k] = std::clamp(noise_[k] * rise, kPowerFloor, envelope * 2.2f);
        }

        const float weight = 1.0f - tone[k];
        const int band = k * bands_ / bins_;
        bandPower[band] += weight * std::min(40.0f, power[k] / noiseFloorAt(k));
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
            localFloor_[k] = 0.0f;
            for (auto& block : history_) {
                if (block[k] != kNoMinimum) block[k] *= scale;
            }
        }
        localRiseHops_.fill(0);
    } else if (!seeding && !holdBroadbandFloor) {
        adaptNoiseBands(tone, static_cast<float>(sum), protectedBands);
    }
    suppressStationarySubBass(stationary);
    suppressStationaryHarmonics(stationary);

    std::array<double, kMaxBins> backgroundPrefix;
    double backgroundSum = 0;
    for (int k = 0; k < bins_; ++k) {
        backgroundSum += noiseFloorAt(k);
        backgroundPrefix[k] = backgroundSum;
    }

    // A completely cold instance has no way to distinguish the first breath
    // from background. Bring in the full floor only after its first syllable.
    const float startup = confidence(static_cast<float>(age_), startupHoldHops_, startupHops_);
    float fricative = 0.0f;
    if (age_ < fricativeFadeHops_ && hop_ * binHz_ >= 10000.0f) {
        const auto meanPower = [&](float lowHz, float highHz) {
            const int first = static_cast<int>(lowHz / binHz_);
            const int last = std::min(hop_, static_cast<int>(highHz / binHz_));
            return (prefix[last] - prefix[first - 1]) / (last - first + 1);
        };
        const double mid = meanPower(2200.0f, 6000.0f);
        const double outside = std::max(meanPower(300.0f, 1200.0f), meanPower(8200.0f, 12000.0f));
        const float shape = confidence(static_cast<float>(mid / std::max(outside, static_cast<double>(kPowerFloor))),
                                       1.35f, 2.1f);
        fricative = 0.85f * shape * (1.0f - confidence(static_cast<float>(age_), startupHops_, fricativeFadeHops_));
    }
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
        float protectedGain = std::max({detail, localAttack, tone[k] * 0.96f});
        if (fricative > 0.0f) {
            const float hz = k * binHz_;
            const float band = confidence(hz, 1000.0f, 2200.0f) * (1.0f - confidence(hz, 6000.0f, 8500.0f));
            protectedGain = std::max(protectedGain, fricative * band);
        }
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
    if (age_ < std::max(fricativeFadeHops_, kSeedHops)) ++age_;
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
