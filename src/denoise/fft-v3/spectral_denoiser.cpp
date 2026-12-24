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

// Inputs are bounded at the host boundary. Use floating-point min/max
// in the hot loops so ARM64 can clamp lanes without compare/select pairs.
// Keep strict floating-point checks for non-finite samples and controls.
float confidence(float ratio, float low, float high) {
    return std::fmin(1.0f, std::fmax(0.0f, (ratio - low) / (high - low)));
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
    // Keep each lag's reductions in time order. Adjacent lags share a
    // sample, but have independent accumulators suitable for SIMD.
    constexpr int lanes = 4;
    int lag = minLag;
    for (; lag + lanes - 1 <= maxLag; lag += lanes) {
        float cross[lanes] {};
        float delayedPower[lanes] {};
        for (int i = first; i < static_cast<int>(Size); i += 2) {
            const int base = i - lag - lanes + 1;
            for (int j = 0; j < lanes; ++j) {
                const float delayed = signal[base + j];
                cross[j] += signal[i] * delayed;
                delayedPower[j] += delayed * delayed;
            }
        }
        for (int j = 0; j < lanes; ++j) {
            correlations[lag + lanes - 1 - j] = cross[j] /
                std::sqrt(std::max(presentPower * delayedPower[j], kPowerFloor * kPowerFloor));
        }
    }
    for (; lag <= maxLag; ++lag) {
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

using Complex = std::complex<float>;

// The two halves and the stage's phase table never overlap. Explicit
// products let the compiler vectorize the finite, bounded FFT data
// without the non-finite recovery path of std::complex multiplication.
template <bool Inverse>
void butterflies(Complex* __restrict even, Complex* __restrict odd,
                 const Complex* __restrict phases, int half) noexcept {
    for (int j = 0; j < half; ++j) {
        const auto phase = phases[j];
        const float imag = Inverse ? -phase.imag() : phase.imag();
        const float ii = imag * odd[j].imag();
        const float ir = imag * odd[j].real();
#if defined(__GNUC__) && !defined(__clang__) && defined(__FP_FAST_FMAF)
        // Match GCC's fused std::complex products on targets with native FMA.
        const Complex sample(std::fma(phase.real(), odd[j].real(), -ii),
                             Inverse ? std::fma(imag, odd[j].real(), phase.real() * odd[j].imag())
                                     : std::fma(phase.real(), odd[j].imag(), ir));
#else
        const float rr = phase.real() * odd[j].real();
        const float ri = phase.real() * odd[j].imag();
        const Complex sample(rr - ii, ri + ir);
#endif
        odd[j] = even[j] - sample;
        even[j] += sample;
    }
}

}  // namespace

SpectralDenoiserV3::SpectralDenoiserV3(unsigned long sampleRate) noexcept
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
    transientSamples_ = std::clamp(static_cast<int>(sampleRate / 500), 1, frame_ / 8);
    // Symmetric, unit-DC low pass for the brief section of a vowel
    // obscured by an impact. Both sides fit in the existing FFT window.
    popUnit_ = std::max(1, transientSamples_ / 4);
    const auto lowPass = [&](PopKernel& kernel, double hz) {
        const double cutoff = std::min(0.45, hz / sampleRate);
        kernel[0] = static_cast<float>(2 * cutoff);
        float sum = kernel[0];
        for (int i = 1; i <= popUnit_; ++i) {
            const double window = 0.54 + 0.46 * std::cos(kPi * i / popUnit_);
            kernel[i] = static_cast<float>(window * std::sin(2 * kPi * cutoff * i) / (kPi * i));
            sum += 2 * kernel[i];
        }
        for (int i = 0; i <= popUnit_; ++i) kernel[i] /= sum;
    };
    lowPass(popKernels_[0], 1850);
    lowPass(popKernels_[1], 3300);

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
    for (int i = 0; i < kBassPitchSamples; ++i) {
        rumbleWindow_[i] = static_cast<float>(0.5 - 0.5 * std::cos(2 * kPi * i / (kBassPitchSamples - 1)));
    }
    for (int i = 0; i < kRumbleFrequencies; ++i) {
        const int hz = kLowestRumbleHz - 1 + i;
        rumbleFeedback_[i] = static_cast<float>(2 * std::cos(4 * kPi * hz / pitchRate));
    }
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
    noiseProfileInterval_ = std::max(2, static_cast<int>(std::round(0.04 / time)));
    const double profileTime = noiseProfileInterval_ * time;
    noiseProfileWarmup_ = std::max(3, static_cast<int>(std::round(1.0 / profileTime)));
    noiseProfileStep_ = step(profileTime, 2.5);
    smoothStep_ = step(time, 0.075);
    shortPowerStep_ = step(time, 0.028);
    ambientStep_ = step(time, 0.80);
    releaseStep_ = step(time, 0.022);
    detailRadius_ = std::clamp(static_cast<int>(std::round(190.0f / binHz_)), 2, 10);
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
    coherentPhaseStep_ = step(time, 0.032);
    coherentEvidenceStep_ = step(time, 0.21);
    coherentLearnStep_ = step(time, 0.095);
    coherentRise_ = static_cast<float>(time / 0.95);
    coherentDelay_ = std::clamp(static_cast<int>(std::round(0.043 / time)), 2, kCoherentHistory);

    // The second half is the first half in reverse, starting at the peak.
    for (int i = 0; i <= hop_; ++i) {
        window_[i] = static_cast<float>(std::sqrt(0.5 - 0.5 * std::cos(2 * kPi * i / frame_)));
    }
    for (int i = 0; i < hop_; ++i) {
        const double angle = -2 * kPi * i / frame_;
        twiddle_[hop_ + i] = {static_cast<float>(std::cos(angle)), static_cast<float>(std::sin(angle))};
    }
    // Stage half-width H uses [H, 2H). Decimate the largest table
    // once here so every butterfly loop reads contiguous coefficients.
    for (int half = hop_ / 2; half >= 2; half /= 2) {
        for (int j = 0; j < half; ++j) twiddle_[half + j] = twiddle_[2 * (half + j)];
    }
    twiddle_[1] = {1.0f, 0.0f};
    for (int k = 0; k < bins_; ++k) {
        bandIndex_[k] = k * bands_ / bins_;
        const float hz = k * binHz_;
        weights_.detail[k] = confidence(hz, 850.0f, 2300.0f) *
            (1.0f - confidence(hz, 9000.0f, 13500.0f));
        weights_.fricative[k] = confidence(hz, 1000.0f, 2200.0f) * (1.0f - confidence(hz, 6000.0f, 8500.0f));
        weights_.high[k] = confidence(hz, 7300.0f, 13500.0f);
        weights_.rumble[k] = (1.0f - confidence(hz, 35.0f, 95.0f));
        weights_.drift[k] = (1.0f - confidence(hz, 800.0f, 1700.0f));
        weights_.mid[k] = confidence(hz, 290.0f, 730.0f);
        weights_.voice[k] = confidence(hz, 90.0f, 155.0f) * (1.0f - confidence(hz, 3500.0f, 6500.0f));
    }
    bitReverse_[0] = 0;
    for (int i = 1; i < hop_; ++i) {
        bitReverse_[i] = (bitReverse_[i / 2] / 2) + (i % 2) * (hop_ / 2);
    }
    reset();
}

void SpectralDenoiserV3::reset() noexcept {
    input_.fill(0);
    residualInput_.fill(0);
    accum_.fill(0);
    ready_.fill(0);
    popCenter_ = 0;
    popVoice_ = popPresence_ = 0;
    silent_ = 0;
    position_ = 0;
    pitchSignal_.fill(0.0f);
    bassPitchSignal_.fill(0.0f);
    pitchSum_ = pitchLow_ = pitchHigh_ = pitchBias_ = bassDc_ = 0.0f;
    bassFilterDelay1_ = bassFilterDelay2_ = 0.0f;
    pitchCount_ = pitchPosition_ = bassPosition_ = 0;
    // A host reset starts a new session. The short estimator reset after
    // digital silence retains the learned profiles.
    for (auto& profile : noiseProfiles_) profile.revision = 0;
    profileRevision_ = 0;
    resetMainsHum();
    resetNoiseEstimator();
}

void SpectralDenoiserV3::resetMainsHum() noexcept {
    humReference_ = 0;
    for (auto& family : hum_) {
        family.evidence = 0;
        family.gain = 0;
        family.applied = 0;
        for (auto& line : family.lines) {
            line.delay1 = line.delay2 = 0;
            line.power = 0;
        }
    }
}

void SpectralDenoiserV3::resetNoiseEstimator() noexcept {
    onsetTrust_ = lowRise_ = 0;
    verifyResume_ = false;
    provisionalProfile_ = false;
    bootstrap_ = {};
    activeNoiseProfile_ = -1;
    resumeFrames_ = 0;
    profileCountdown_ = 0;
    quietProfileObservations_ = 0;
    std::fill_n(gain_.begin(), bins_, 1.0f);
    reference_.fill(0);
    persistence_.fill(0);
    breathPrior_.fill(0);
    whisperPrior_.fill(0);
    resetPhaseHistory();
    voicedSupport_ = 0;
    voicePrior_.fill(0);
    std::fill_n(linePersistence_.begin(), bins_, 0.0f);
    std::fill_n(localFloor_.begin(), bins_, 0.0f);
    coherentBins_.fill({});
    rotorLock_ = {};
    motorRotation_.fill({});
    motorFrequency_ = 0;
    coherentFrameValid_.fill(false);
    coherentPosition_ = 0;
    whine_ = {};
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
    rumbleBedPersistence_ = 0;
    rumbleTone_ = {};
    stationaryPitchHz_ = 0;
    motorPresence_ = 0;
    airflowScale_ = 1;
    motorDrift_ = 0;
    stationaryPitchBlocks_ = 0;
    confirmedStationaryPitchHz_ = 0;
    stationaryPitchMemoryBlocks_ = 0;
    frameEnergy_ = 0.0f;
    levelDropChecked_ = false;
}

void SpectralDenoiserV3::setStrengthDb(float db) noexcept {
    const float bounded = std::isfinite(db) ? std::clamp(db, 0.0f, 40.0f) : 0.0f;
    if (bounded != strengthDb_) {
        floorGain_ = std::pow(10.0f, -bounded / 20.0f);
        strengthDb_ = bounded;
    }
}

void SpectralDenoiserV3::process(const float* input, float* output, std::size_t count) noexcept {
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

void SpectralDenoiserV3::trackPitchSample(float sample) noexcept {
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

bool SpectralDenoiserV3::hasPitchBandEnergy(float power, float cutoff) const noexcept {
    // Check the original spectrum before trusting the decimated pitch signal.
    // An out-of-band line can alias into a plausible pitch after decimation.
    float inBand = 0.0f;
    const int last = std::min(hop_, static_cast<int>(cutoff / binHz_));
    for (int k = 0; k <= last; ++k) inBand += smoothed_[k];
    return inBand >= 0.01f * power;
}

bool SpectralDenoiserV3::hasVoicedPitch(float power) const noexcept {
    if (!hasPitchBandEnergy(power, 1000.0f)) return false;
    const auto correlations = pitchCorrelations(pitchSignal_, pitchPosition_, pitchMinLag_ - 1, 2 * pitchMaxLag_);
    for (int lag = pitchMinLag_; lag <= pitchMaxLag_; ++lag) {
        if (correlations[lag] > 0.24f && correlations[2 * lag] > 0.18f &&
            isPeak(correlations[lag - 1], correlations[lag], correlations[lag + 1])) return true;
    }
    return false;
}

bool SpectralDenoiserV3::hasBassPitch(float power) const noexcept {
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

SpectralDenoiserV3::BandFlags SpectralDenoiserV3::protectUnvoicedBands(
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
        // A localized lift can last many seconds. A sharp, coherent step
        // can hand back to the local noise tracker, a fading breath cannot.
        if (abruptRiseHops_ && lift >= 3.0f) foreground.step = true;
        if (lift < 1.25f) foreground.step = false;
        if (lift >= (foreground.hold == 0 ? 1.65f : 1.30f) && !foreground.step) {
            foreground.hold = unvoicedHoldHops_;
        } else {
            foreground.hold = std::max(0, foreground.hold - 1);
        }
        protectedBands[band] = foreground.hold != 0;
    }
    return protectedBands;
}

void SpectralDenoiserV3::adaptNoiseBands(const Bins& tone, float power, const BandFlags& protectedBands) noexcept {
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
    if (pitchCheckCountdown_ == 0 && blockAge_ != 1) {
        if (checkPitch && hasVoicedPitch(power)) pitchHold_ = 2 * blockHops_;
        if (checkBass && hasBassPitch(power)) bassHold_ = 2 * blockHops_;
        if (checkPitch || checkBass) pitchCheckCountdown_ = 2;
    } else if (pitchCheckCountdown_ > 0) {
        --pitchCheckCountdown_;
    }
    for (int band = 0; band < numNoiseBands_; ++band) {
        if (localRiseHops_[band] != localStepHops_) continue;
        localRiseHops_[band] = 0;
        const int first = noiseBandEdges_[band];
        if (pitchHold_ != 0 && first * binHz_ >= kPitchProtectionHz - 0.5f * binHz_) {
            // A sustained vowel can lift most bins in an upper band. Keep the
            // existing floor if a strong pitched foreground supports that rise.
            // Require a clear lift in the lowest band because a fan can also
            // trigger the pitch detector.
            double lowPower = 0;
            double lowFloor = 0;
            for (int k = 1; k < noiseBandEdges_[1]; ++k) {
                lowPower += smoothed_[k];
                lowFloor += noise_[k];
            }
            if (lowPower > 48.0 * lowFloor) continue;
        }
        const int previous = (block_ + kHistory - 1) % kHistory;
        for (int k = first; k < noiseBandEdges_[band + 1]; ++k) {
            // Keep this newer floor separate from the minimum history. If
            // periodic foreground appears, its protection takes precedence.
            const float recent = std::min(history_[block_][k], history_[previous][k]);
            const float floor = std::max(noise_[k], localFloor_[k]);
            localFloor_[k] = floor + (1.0f - tone[k]) * std::max(0.0f, recent * 1.40f - floor);
            reference_[k] = std::max(reference_[k], localFloor_[k]);
        }
    }
}

float SpectralDenoiserV3::noiseFloorAt(int bin) const noexcept {
    const float hz = bin * binHz_;
    const bool voiced = (pitchHold_ != 0 && hz < kPitchProtectionHz) ||
                        (bassHold_ != 0 && hz < kBassProtectionHz);
    return voiced ? noise_[bin] : std::max(noise_[bin], localFloor_[bin]);
}

void SpectralDenoiserV3::suppressStationarySubBass(Bins& stationary) noexcept {
    const int end = std::min(hop_, static_cast<int>(250.0f / binHz_));
    float average = 0.5f * smoothed_[0];
    float moment = 0;
    float lowPower = average;
    float background = 0.5f * noise_[0];
    float lowBackground = background;
    for (int k = 1; k <= end; ++k) {
        const float belowVoice = 1.0f - confidence(k * binHz_, 51.0f, 82.0f);
        average += smoothed_[k];
        moment += k * smoothed_[k];
        lowPower += belowVoice * smoothed_[k];
        background += noise_[k];
        lowBackground += belowVoice * noise_[k];
    }
    // At the low edge of a real FFT, the negative-frequency image of a
    // sub-bass line can make its individual bins fluctuate. The total
    // lobe energy and its centroid remain stable.
    subBassLevel_ += humPowerStep_ * (average - subBassLevel_);
    const bool steadySubBass = moment * binHz_ < 44.0f * average &&
        average >= 0.72f * subBassLevel_ && average <= 1.32f * subBassLevel_;
    subBassPersistence_ = std::clamp(subBassPersistence_ +
        (steadySubBass ? lineStep_ : -6.0f * lineStep_), 0.0f, 1.0f);

    // Airflow can concentrate most of its energy below the voice while its
    // power still varies substantially. Check the established spectral floor
    // as well as the current spectrum before treating it as continuous rumble.
    const bool learnedBed = rumbleBedPersistence_ >= 0.78f;
    const float minimumShare = learnedBed ? 0.51f : 0.60f;
    const float floorSupport = learnedBed ? 0.23f : 0.49f;
    const bool consistentBed = lowBackground > minimumShare * background &&
        lowBackground > floorSupport * lowPower && lowPower > minimumShare * average &&
        average >= 0.44f * subBassLevel_ && average <= (learnedBed ? 2.65f : 1.82f) * subBassLevel_;
    rumbleBedPersistence_ = std::clamp(rumbleBedPersistence_ +
        (consistentBed ? lineStep_ : -2.0f * lineStep_), 0.0f, 1.0f);

    const float line = confidence(subBassPersistence_, 0.75f, 1.0f);
    const float bed = confidence(rumbleBedPersistence_, 0.59f, 1.0f);
    const int last = std::min(hop_, static_cast<int>(94.0f / binHz_));
    for (int k = 0; k <= last; ++k) {
        const float hz = k * binHz_;
        const float cutoff = 1.0f - confidence(hz, 62.0f, 94.0f);
        const float rise = confidence(smoothed_[k] / noise_[k], 1.02f, 1.85f);
        const float relief = 0.55f * confidence(hz, 30.0f, 74.0f) * rise;
        stationary[k] = std::max({stationary[k], hz <= 85.0f ? line : 0.0f, bed * cutoff * (1.0f - relief)});
    }
}

void SpectralDenoiserV3::suppressStationaryHarmonics(Bins& stationary) noexcept {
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

double SpectralDenoiserV3::HumLine::filter(float input, double feed, double decay) noexcept {
    const double output = feed * input + delay1;
    delay1 = feedback * output + delay2;
    delay2 = -feed * input - decay * output;
    return output;
}

void SpectralDenoiserV3::trackRumbleTone() noexcept {
    auto& tone = rumbleTone_;
    if (rumbleBedPersistence_ < 0.47f) {
        tone.confirmations = 0;
        tone.active = false;
        return;
    }

    // At 48 kHz the decimated history spans about half a second. It can
    // separate a 55 Hz motor from a low voice sharing the short FFT's lobe.
    std::array<float, kBassPitchSamples> signal;
    float energy = 0;
    for (int i = 0; i < kBassPitchSamples; ++i) {
        const float x = bassPitchSignal_[(bassPosition_ + i) & (kBassPitchSamples - 1)] * rumbleWindow_[i];
        signal[i] = x;
        energy += x * x;
    }

    // Goertzel power on a 1 Hz grid, with a neighbor on each side to
    // interpolate the peak. The reported audio delay uses the short FFT.
    std::array<float, kRumbleFrequencies> power;
    std::array<float, kRumbleFrequencies> previous {};
    std::array<float, kRumbleFrequencies> earlier {};
    // Each frequency has an independent recurrence. Advancing the bins
    // together lets the compiler vectorize the scan's inner loop.
    for (float sample : signal) {
        for (int i = 0; i < kRumbleFrequencies; ++i) {
            const float current = sample + rumbleFeedback_[i] * previous[i] - earlier[i];
            earlier[i] = previous[i];
            previous[i] = current;
        }
    }
    for (int i = 0; i < kRumbleFrequencies; ++i) {
        power[i] = earlier[i] * earlier[i] + previous[i] * previous[i] -
                   rumbleFeedback_[i] * earlier[i] * previous[i];
    }

    const int peak = static_cast<int>(std::max_element(power.begin() + 1, power.end() - 1) - power.begin());
    const float left = power[peak - 1];
    const float center = power[peak];
    const float right = power[peak + 1];
    if (center <= left || center < right || center <= energy * (0.075f * kBassPitchSamples)) {
        if (++tone.misses >= 3) {
            tone.misses = 3;
            tone.confirmations = 0;
            tone.active = false;
        }
        return;
    }

    tone.misses = 0;
    const float hz = kLowestRumbleHz - 1 + peak + 0.5f * (right - left) / (2 * center - left - right);
    if (std::abs(hz - tone.frequency) > 1.7f) {
        tone.frequency = hz;
        tone.confirmations = 1;
        tone.active = false;
    } else {
        tone.frequency += 0.25f * (hz - tone.frequency);
        tone.confirmations = std::min(5, tone.confirmations + 1);
    }
    if (tone.confirmations == 5) {
        tone.line.feedback = (1 + humDecay_) * std::cos(2 * kPi * tone.frequency / (binHz_ * frame_));
        tone.active = true;
    }
}

void SpectralDenoiserV3::subtractResonance(float* input, const float* residue, float target, float& applied) noexcept {
    float power = 0;
    float cross = 0;
    for (int i = 0; i < hop_; ++i) {
        power += residue[i] * residue[i];
        cross += input[i] * residue[i];
    }
    // A resonator can outlast the source. Project onto the current hop,
    // then smooth the actual subtraction, including the projection factor.
    // That factor can jump from one to zero when a vowel changes phase.
    target *= std::clamp(cross / std::max(power, kPowerFloor), 0.0f, 1.0f);
    if (floorGain_ == 1.0f) applied = 0;
    const float step = 1.0f / transientSamples_;
    for (int i = 0; i < transientSamples_; ++i) {
        const float t = i * step;
        const float fade = t * t * (3.0f - 2.0f * t);
        input[i] -= residue[i] * (applied + fade * (target - applied));
    }
    for (int i = transientSamples_; i < hop_; ++i) input[i] -= residue[i] * target;
    applied = target;
}

void SpectralDenoiserV3::removeRumbleTone(float* input) noexcept {
    auto& tone = rumbleTone_;
    if (!tone.active && tone.gain < 1e-5f) {
        tone.line.delay1 = tone.line.delay2 = 0;
        tone.gain = tone.applied = 0;
        return;
    }

    std::array<float, kMaxFrame / 2> residue;
    float energy = 0;
    for (int i = 0; i < hop_; ++i) {
        const float x = input[i];
        residue[i] = static_cast<float>(tone.line.filter(x, humFeed_, humDecay_));
        energy += x * x;
    }
    if (energy < 1e-20f) {
        tone.line.delay1 = tone.line.delay2 = 0;
        tone.applied = 0;
        return;
    }
    tone.gain += tone.active ? closeStep_ * (1.0f - tone.gain) : -openStep_ * tone.gain;
    subtractResonance(input, residue.data(), tone.gain * (1.0f - floorGain_), tone.applied);
}

void SpectralDenoiserV3::removeMainsHum(float* input) noexcept {
    float energy = 0;
    for (int i = 0; i < hop_; ++i) energy += input[i] * input[i];
    if (energy < 1e-20f) {
        resetMainsHum();
        return;
    }
    std::array<std::array<float, kMaxFrame / 2>, 2> residue;
    // Interleave the two independent recurrences. The first line of
    // each family is always needed to decide whether to run the rest.
    std::array<float, 2> fundamental {};
    for (int i = 0; i < hop_; ++i) {
        for (std::size_t family = 0; family < hum_.size(); ++family) {
            const double y = hum_[family].lines[0].filter(input[i], humFeed_, humDecay_);
            residue[family][i] = static_cast<float>(y);
            fundamental[family] += static_cast<float>(y * y);
        }
    }
    humReference_ += humPowerStep_ * (energy - humReference_);
    for (std::size_t family = 0; family < hum_.size(); ++family) {
        auto& state = hum_[family];
        auto& fundamentalPower = state.lines[0].power;
        fundamentalPower += humPowerStep_ * (fundamental[family] - fundamentalPower);
        for (std::size_t index = 1; index < state.lines.size(); ++index) {
            auto& line = state.lines[index];
            // Most input has no mains fundamental. Avoid running the
            // higher resonators until there is a potential line to follow.
            if (state.evidence == 0 && state.gain == 0 &&
                state.lines[0].power < 0.08f * humReference_) {
                line.delay1 = line.delay2 = 0;
                line.power = 0;
                continue;
            }
            float power = 0;
            for (int i = 0; i < hop_; ++i) {
                const double y = line.filter(input[i], humFeed_, humDecay_);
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
        if (state.applied == 0 && state.gain == 0) continue;
        subtractResonance(input, residue[family].data(), std::min(1.0f - floorGain_, state.gain), state.applied);
    }
}

float SpectralDenoiserV3::updateBandAttacks(const Bands& power, const Bands& weights, Bands& attack) noexcept {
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

void SpectralDenoiserV3::updateMotorRotation() noexcept {
    const bool hasHarmonics = stationaryPitchMemoryBlocks_ > 0 &&
        stationaryPitchBlocks_ >= 2 && std::abs(stationaryPitchHz_ - confirmedStationaryPitchHz_) <= 0.5f;
    float frequency = rumbleTone_.active ? rumbleTone_.frequency : 0.0f;
    if (hasHarmonics) {
        const auto supports = [&](float hz) {
            const int last = std::min({hop_ - 1, kCoherentBins - 1, static_cast<int>(3400.0f / binHz_)});
            const int center = static_cast<int>(std::round(hz / binHz_));
            const auto expected = std::polar(1.0f, static_cast<float>(kPi) * hz / binHz_);
            for (int k = std::max(2, center - 1); k <= std::min(last, center + 1); ++k) {
                const auto& bin = coherentBins_[k];
                const float phasePower = std::norm(bin.averageAdvance);
                const float aligned = (bin.averageAdvance * std::conj(expected)).real();
                if (bin.evidence >= 0.65f && aligned > 0.0f &&
                    aligned * aligned > 0.996f * phasePower) return true;
            }
            return false;
        };
        // Autocorrelation can lock to a longer multiple of the rotor
        // period. Require a phase-consistent fundamental and second
        // harmonic before using a candidate as a shared rotation.
        for (int multiple = 1; multiple <= 3; ++multiple) {
            const float observed = stationaryPitchHz_ * multiple;
            if (observed > 350.f) break;
            if (!supports(observed) || !supports(2 * observed)) continue;
            frequency = observed;
            break;
        }
    }
    if (frequency == 0.0f && motorPresence_ > 0.12f) {
        struct Peak {
            float hz;
            float power;
        };
        std::array<Peak, kCoherentBins> peaks {};
        int count = 0;
        const int last = std::min({hop_ - 1, kCoherentBins - 2, static_cast<int>(1050.0f / binHz_)});
        for (int k = 2; k <= last; ++k) {
            const auto& line = coherentBins_[k];
            if (line.evidence < 0.72f || line.recentPower <= kPowerFloor ||
                line.recentPower < coherentBins_[k - 1].recentPower ||
                line.recentPower <= coherentBins_[k + 1].recentPower) continue;
            if (std::norm(line.advance) < 0.85f * 0.85f * line.recentPower * line.recentPower) continue;
            const auto offset = k % 2 == 0 ? line.advance : -line.advance;
            const float hz = binHz_ * (k + static_cast<float>(std::arg(offset) / kPi));
            peaks[count++] = {hz, line.recentPower};
        }
        for (int i = 0; i < count; ++i) {
            const auto first = peaks[i];
            if (first.hz < 85.0f || first.hz > 350.0f ||
                (motorFrequency_ > 0.0f && std::abs(first.hz - motorFrequency_) > 12.0f)) continue;
            for (int j = i + 1; j < count; ++j) {
                const auto second = peaks[j];
                if (std::abs(2.0f * first.hz - second.hz) > 3.5f ||
                    second.power < 0.015f * first.power) continue;
                // Reject harmonic aliases using two independent raw
                // peaks and let their phase slopes share the estimate.
                const float weight = second.power / (first.power + second.power);
                frequency = first.hz + weight * (0.5f * second.hz - first.hz);
                break;
            }
            if (frequency != 0.0f) break;
        }
    }
    // Use the same phase-locked speed for all higher harmonics.
    if (rotorLock_.mix > 0.5f) frequency = rotorLock_.speed;
    if (frequency == motorFrequency_) return;
    motorFrequency_ = frequency;
    motorRotation_.fill({});
    if (frequency == 0.0f) return;

    // One rotation for the fundamental, with harmonic rotations derived
    // from it. Bins where the harmonic lobes overlap use local phase only.
    const auto fundamental = std::polar(1.0f, static_cast<float>(kPi) * frequency / binHz_);
    auto rotation = fundamental;
    std::array<bool, kCoherentBins> ambiguous {};
    for (int h = 1; h <= 6; ++h) {
        const int center = static_cast<int>(std::round(h * frequency / binHz_));
        if (center > kCoherentBins) break;
        for (int k = std::max(2, center - 1); k <= std::min(kCoherentBins - 1, center + 1); ++k) {
            if (ambiguous[k]) continue;
            if (motorRotation_[k] == Complex{}) motorRotation_[k] = rotation;
            else {
                ambiguous[k] = true;
                motorRotation_[k] = {};
            }
        }
        rotation *= fundamental;
    }
}

bool SpectralDenoiserV3::RotorLock::covers(int bin) const noexcept {
    return std::abs(bin - center) <= 1 || std::abs(bin - second) <= 1;
}

Complex SpectralDenoiserV3::RotorLock::prediction(int bin) const noexcept {
    if (std::abs(bin - center) <= 1) return fundamental[bin - center + 1];
    if (std::abs(bin - second) <= 1) return harmonic[bin - second + 1];
    return {};
}

void SpectralDenoiserV3::updateRotorLock(bool transient) noexcept {
    auto& lock = rotorLock_;
    const int last = std::min(hop_ - 1, kCoherentBins - 1);
    if (lock.center == 0) {
        // Require two stable, disjoint lobes before storing their phase.
        if (transient || motorPresence_ < 0.90f || motorFrequency_ > 350.0f) return;
        const int first = static_cast<int>(std::round(motorFrequency_ / binHz_));
        const int second = static_cast<int>(std::round(2 * motorFrequency_ / binHz_));
        if (first < 3 || second >= last || second - first < 3) return;
        const auto& base = coherentBins_[first];
        const auto& pilot = coherentBins_[second];
        const float total = frame_ * frameEnergy_;
        if (base.evidence < 0.95f || pilot.evidence < 0.95f ||
            base.power < 0.04f * total || pilot.power < 0.008f * total ||
            std::abs(base.longAdvance) < 0.96f * base.longPower ||
            std::abs(pilot.longAdvance) < 0.96f * pilot.longPower) return;
        lock.center = first;
        lock.second = second;
        lock.speed = motorFrequency_;
        for (int j = 0; j < 3; ++j) {
            lock.harmonic[j] = spectrum_[second + j - 1];
            lock.fundamental[j] = spectrum_[first + j - 1];
        }
        return;
    }

    // A low voice can disturb the motor's fundamental for many hops.
    // Steer both lobes with a damped phase loop on its second harmonic.
    // At 50% overlap one bin advances by pi radians per hop.
    constexpr float pi = static_cast<float>(kPi);
    auto rotation = std::polar(1.0f, pi * lock.speed / binHz_);
    const auto expected = lock.harmonic[1] * rotation * rotation;
    const auto observed = spectrum_[lock.second];
    const float energy = std::norm(expected);
    const auto phase = observed * std::conj(expected);
    const bool valid = !transient && energy > kPowerFloor &&
        phase.real() > 0.4f * energy && phase.real() < 1.8f * energy;
    if (valid) {
        const float error = std::clamp(phase.imag() / energy, -0.65f, 0.65f);
        lock.speed += 0.006f * error * binHz_ / pi;
        rotation *= std::polar(1.0f, 0.060f * error);
    }
    // Reacquire from the shared tracker if the harmonic leaves its lobe.
    if (std::abs(2.0f * lock.speed / binHz_ - lock.second) > 0.75f) {
        lock = {};
        return;
    }
    const auto twice = rotation * rotation;
    for (int j = 0; j < 3; ++j) {
        auto& upper = lock.harmonic[j];
        auto& lower = lock.fundamental[j];
        upper *= twice;
        lower *= rotation;
        if (valid) {
            upper += 0.035f * (spectrum_[lock.second + j - 1] - upper);
            lower += 0.035f * (spectrum_[lock.center + j - 1] - lower);
        }
    }
    const float power = std::max(kPowerFloor, std::norm(lock.fundamental[1]));
    const bool present = power > 0.012f * frame_ * frameEnergy_ &&
        std::norm(spectrum_[lock.center]) > 0.08f * power;
    lock.strength = std::clamp(lock.strength + coherentLearnStep_ *
        (valid && present ? 0.38f : -0.80f), 0.0f, 1.0f);
    if (lock.strength == 0.0f) {
        lock = {};
        return;
    }

    // Use the alternate prediction only for a concentrated low residual.
    // Broadband breath keeps the existing airflow and presence estimates.
    float bass = 0, body = 0;
    const int end = std::min(last, static_cast<int>(2150.0f / binHz_));
    for (int k = 2; k <= end; ++k) {
        const float residual = std::norm(spectrum_[k] - lock.prediction(k));
        if (k * binHz_ < 420.0f) bass += residual;
        else body += residual;
    }
    const float local = confidence(bass / (body + 0.04f * power), 1.50f, 3.5f);
    const float target = local * confidence(bass / power, 0.009f, 0.045f);
    lock.activity += (target > lock.activity ? 0.40f : 0.07f) * (target - lock.activity);
    lock.mix = confidence(lock.activity, 0.15f, 0.60f) * confidence(lock.strength, 0.55f, 0.90f);
    // Keep the shared prediction until the per-bin trackers can take
    // over both lobes. Their evidence can lag the end of a vowel by
    // many hops. This does not extend foreground protection.
    float recovered = 1.0f;
    for (int j = -1; j <= 1; ++j) {
        for (int center : {lock.center, lock.second}) {
            const int k = center + j;
            if (std::norm(lock.prediction(k)) > 0.004f * power) {
                recovered = std::min(recovered, coherentBins_[k].evidence);
            }
        }
    }
    const float release = confidence(recovered, 0.75f, 1.0f) * coherentLearnStep_;
    lock.tracking = std::max(lock.mix, lock.tracking * (1.0f - release));
    lock.tracking = std::min(lock.tracking, confidence(lock.strength, 0.55f, 0.90f));
    // A phase reversal or a stopped rotor invalidates this prediction.
    const float inPhase = (spectrum_[lock.center] * std::conj(lock.fundamental[1])).real();
    if (transient || phase.real() <= 0.02f * energy || inPhase < -0.18f * power) {
        lock.mix = lock.tracking = 0.0f;
    }
}

bool SpectralDenoiserV3::reduceCoherentNoise(bool transient) noexcept {
    updateRotorLock(transient);
    // Track phase advances in the motor band. A stable frequency is coherent
    // even when it sits between bins and its energy moves across the lobes.
    const int last = std::min({hop_ - 1, kCoherentBins - 1, static_cast<int>(3400.0f / binHz_)});
    const int previous = (coherentPosition_ + coherentDelay_ - 1) % coherentDelay_;
    const bool recentValid = coherentFrameValid_[previous];
    const bool delayedValid = coherentFrameValid_[coherentPosition_];
    bool motorStep = false;
    if (!transient) {
        for (int k = 2; k <= last; ++k) {
            auto& bin = coherentBins_[k];
            const auto observed = spectrum_[k];
            const float observedPower = std::norm(observed);
            if (recentValid) {
                const auto recent = bin.history[previous];
                const float pairPower = 0.5f * (observedPower + std::norm(recent));
                const auto cross = observed * std::conj(recent);
                bin.advance += coherentPhaseStep_ * (cross - bin.advance);
                bin.recentPower += coherentPhaseStep_ * (pairPower - bin.recentPower);
                bin.averageAdvance += coherentEvidenceStep_ * (cross - bin.averageAdvance);
                bin.power += coherentEvidenceStep_ * (pairPower - bin.power);
            }
            if (delayedValid) {
                const auto delayed = bin.history[coherentPosition_];
                const float pairPower = 0.5f * (observedPower + std::norm(delayed));
                const auto cross = observed * std::conj(delayed);
                bin.longAdvance += coherentEvidenceStep_ * (cross - bin.longAdvance);
                bin.longPower += coherentEvidenceStep_ * (pairPower - bin.longPower);
            }
        }
    }

    std::array<float, kCoherentBins> evidence;
    float strongest = 0;
    float drift = 0;
    const bool accelerating = airflowScale_ > 1.2f;
    const float minAgreement = accelerating ? 0.45f : 0.90f;
    for (int k = 2; k <= last; ++k) {
        auto& bin = coherentBins_[k];
        const auto observed = spectrum_[k];
        const auto old = bin.history[coherentPosition_];
        bin.history[coherentPosition_] = observed;
        // Adjacent, overlapping windows alone can see coherent energy
        // in shaped noise or a gliding vowel. Confirm the phase across
        // nonoverlapping windows before predicting it as motor noise.
        const bool established = bin.power > kPowerFloor &&
            std::norm(bin.averageAdvance) > 0.84f * 0.84f * bin.power * bin.power &&
            std::norm(bin.longAdvance) > 0.76f * 0.76f * bin.longPower * bin.longPower;
        const float phaseMagnitude = std::abs(bin.advance);
        // Once learned, allow a gradual RPM change. Its lobe can cross an
        // FFT boundary, so a neighboring bin may corroborate the new phase.
        float tracking = 0.0f;
        if (phaseMagnitude > 0.86f * std::max(kPowerFloor, bin.recentPower)) {
            for (int j = std::max(2, k - 1); j <= std::min(last, k + 1); ++j) {
                const auto& reference = coherentBins_[j];
                if (reference.evidence < 0.80f) continue;
                const auto phase = j == k ? reference.averageAdvance : reference.advance;
                const float agreement = (bin.advance * std::conj(phase)).real();
                if (agreement > (j == k ? minAgreement : 0.975f) * phaseMagnitude * std::abs(phase)) {
                    tracking = std::max(tracking, reference.evidence);
                }
            }
        }

        auto advance = bin.advance / std::max(phaseMagnitude, kPowerFloor);
        const auto shared = motorRotation_[k];
        const float alignment = (advance * std::conj(shared)).real();
        if (bin.evidence > 0.65f && alignment > 0.99f) {
            // Keep the measured prediction when the shared speed would
            // disagree with the line or overwrite a nearby voice.
            advance += 0.35f * (shared - advance);
        }
        // A long predictor trails a changing blade frequency. Crossfade to
        // a one-hop prediction only when the airflow also rises. Keep the
        // slower predictor at voice fundamentals and on large innovations.
        auto predicted = bin.estimate * advance;
        if (abruptRiseHops_ != 0 && bin.evidence >= 0.65f && k * binHz_ < 850.0f) {
            const float predictedPower = std::norm(predicted);
            const float inPhase = (observed * std::conj(predicted)).real();
            // An amplitude step of an established fan grows along its
            // predicted phase. A neighboring breath can increase power
            // without growing the motor component.
            motorStep |= predictedPower > 0.025f * frame_ * frameEnergy_ &&
                inPhase > 1.7f * predictedPower &&
                inPhase * inPhase > 0.90f * predictedPower * std::norm(observed);
        }
        if (airflowScale_ > 1.15f && tracking > 0 && recentValid && !transient) {
            const auto prior = bin.history[previous] * advance;
            const float consistency = confidence(phaseMagnitude / bin.recentPower, 0.86f, 0.97f);
            const float error = std::norm(observed - prior) / bin.recentPower;
            const float share = (1.0f - confidence(error, 0.15f, 0.72f)) * consistency;
            // For a half-window hop the phase at the bin center is k*pi.
            // Unwrap the residual within one bin, including when the rotor
            // and a lower voice occupy opposite slopes of the same lobe.
            const auto offset = k % 2 == 0 ? advance : -advance;
            const float hz = binHz_ * (k + static_cast<float>(std::arg(offset) / kPi));
            predicted += share * confidence(hz, 130.0f, 165.0f) * (0.5f * (prior + observed) - predicted);
        }
        const auto innovation = observed - predicted;
        evidence[k] = bin.evidence;
        if (!transient) {
            evidence[k] = std::clamp(bin.evidence + (established || tracking > 0.0f ? coherentRise_ : -coherentRise_),
                                     0.0f, std::max(bin.evidence, established ? 1.0f : tracking));
            if (accelerating && k * binHz_ > 140.0f) evidence[k] = std::max(evidence[k], tracking);
            // During a change of speed, keep the estimate anchored to the
            // learned line while the current window can contain a syllable.
            bin.estimate = predicted + (established ? coherentLearnStep_ : 0.25f * coherentLearnStep_) * innovation;
        } else {
            bin.estimate = predicted;
        }
        // The established phase provides a one-dimensional interference
        // subspace. Estimate its energy versus the other two frame modes
        // below, after the usual coherent estimate has been decided.
        auto noisePrior = bin.noiseMode;
        if (bin.noiseSupport > 0.0f || established) {
            noisePrior *= advance;
            bin.noiseMode = noisePrior;
        }
        const float learned = confidence(evidence[k], 0.65f, 1.0f);
        if (k * binHz_ < 850.0f && bin.power > 0.012f * frame_ * frameEnergy_) {
            strongest = std::max(strongest, learned);
            if (tracking > 0.0f && phaseMagnitude > 0.9f * bin.recentPower) {
                const float alignment = (advance * std::conj(bin.averageAdvance)).real();
                const float cosine = alignment / std::max(kPowerFloor, std::abs(bin.averageAdvance));
                drift = std::max(drift, learned * confidence(1.0f - cosine, 0.012f, 0.075f));
            }
        }
        const float locked = rotorLock_.tracking > 0.0f && rotorLock_.covers(k)
            ? rotorLock_.tracking : 0.0f;
        if (learned == 0.0f && locked == 0.0f) continue;
        // Bound subtraction by what is present in this window so a stopped
        // fan cannot leave an audible prediction behind.
        const float projection = (observed * std::conj(predicted)).real();
        const float supported = std::clamp(projection / std::max(std::norm(predicted), kPowerFloor), 0.0f, 1.0f);
        // A confirmed coherent line can be removed at the requested
        // power ratio. A newly learned or drifting line keeps the lower
        // subtraction depth until its repeated phase is reliable.
        const float depth = 1.0f - floorGain_ *
            (1.0f - (1.0f - floorGain_) * confidence(evidence[k], 0.92f, 1.0f));
        const auto local = predicted * (supported * learned * depth);
        if (locked > 0.0f) {
            // Select one noise prediction. Applying both would erase the
            // nearby voice when its phase opposes the motor's phase.
            const auto rotor = rotorLock_.prediction(k);
            const float support = confidence(std::norm(observed) /
                std::max(kPowerFloor, std::norm(rotor)), 0.01f, 0.15f);
            const float amount = locked * support * (1.0f - floorGain_ * floorGain_);
            spectrum_[k] -= (1.0f - locked) * local + amount * rotor;
            continue;
        }
        spectrum_[k] -= local;
        if (floorGain_ >= 1.0f || evidence[k] < 0.95f || !recentValid || !delayedValid) continue;

        const float longMagnitude = std::abs(bin.longAdvance);
        const bool stable = !accelerating && established &&
            phaseMagnitude > 0.94f * bin.recentPower && longMagnitude > 0.89f * bin.longPower;
        if (!stable || transient) continue;

        const auto recent = bin.history[previous] * advance;
        const auto longer = old * (bin.longAdvance / std::max(kPowerFloor, longMagnitude));
        const auto mode = (observed + recent + longer) / 3.0f;
        const float spectralPower = std::norm(mode);
        const float innovationPower = (std::norm(observed - mode) +
            std::norm(recent - mode) + std::norm(longer - mode)) / 3.0f;
        const float observedGain = gain_[k];
        const float noiseConfidence = 1.0f - confidence(observedGain - floorGain_ * floorGain_, 0.02f, 0.11f);
        const float modelFit = 1.0f - confidence(innovationPower, 0.025f * spectralPower, std::max(kPowerFloor, 0.085f * spectralPower));
        const float update = 0.32f * coherentLearnStep_ * noiseConfidence * modelFit;
        if (spectralPower > kPowerFloor) {
            bin.noiseMode += update * (mode - noisePrior);
            bin.covariancePower += update * (spectralPower - bin.covariancePower);
            bin.covarianceInnovation += update * (innovationPower - bin.covarianceInnovation);
            bin.noiseSupport += update * (1.0f - bin.noiseSupport);
        }
        const float predictedPower = std::norm(predicted);
        const float agreement = 1.0f - confidence(std::norm(noisePrior - predicted),
            0.015f * predictedPower, std::max(kPowerFloor, 0.10f * predictedPower));
        const float reliability = confidence(bin.noiseSupport, 0.45f, 0.75f) *
            (1.0f - confidence(bin.covarianceInnovation, 0.01f * bin.covariancePower,
                               std::max(kPowerFloor, 0.06f * bin.covariancePower))) * agreement;
        if (reliability > 0.0f) {
            // Never blend neighboring speech from past windows. Subtract
            // only a supported amount of the learned phase-aligned mode.
            const float residualSupport = (spectrum_[k] * std::conj(noisePrior)).real() /
                std::max(kPowerFloor, std::norm(noisePrior));
            const float extra = 0.48f * floorGain_ * reliability * (1.0f - floorGain_);
            spectrum_[k] -= noisePrior * std::clamp(residualSupport, 0.0f, extra);
        }
    }
    for (int k = 2; k <= last; ++k) coherentBins_[k].evidence = evidence[k];
    coherentFrameValid_[coherentPosition_] = !transient;
    coherentPosition_ = (coherentPosition_ + 1) % coherentDelay_;
    motorDrift_ += (drift > motorDrift_ ? closeStep_ : humPowerStep_) * (drift - motorDrift_);
    motorPresence_ += closeStep_ * (strongest - motorPresence_);
    return motorStep;
}

void SpectralDenoiserV3::removeWhine() noexcept {
    // Track one dominant high line instead of keeping phase histories
    // for every bin up to Nyquist. Hysteresis keeps the same reference
    // as a slowly drifting peak crosses a bin boundary.
    constexpr int radius = 4;
    const int first = std::max(radius + 1, static_cast<int>(3400.0f / binHz_) + 1);
    const int end = std::min(hop_ - radius, static_cast<int>(12500.0f / binHz_));
    if (first >= end) return;
    auto& w = whine_;
    const float framePower = frame_ * frameEnergy_;
    if (!w.bin || std::norm(spectrum_[w.bin]) < 0.002f * framePower) {
        w = {};
        if (blockAge_ != 0) return;
        float strongest = std::max(kPowerFloor, 0.004f * framePower);
        for (int candidate = first; candidate < end; ++candidate) {
            const float power = std::norm(spectrum_[candidate]);
            if (power <= strongest) continue;
            strongest = power;
            w.bin = candidate;
        }
        if (!w.bin) return;
    }

    // Normalize each pair separately so a single loud sibilant cannot
    // supply a long run of evidence. The shorter average follows drift.
    const int k = w.bin;
    const auto z = spectrum_[k];
    const float level = 0.5f * (std::norm(z) + std::norm(w.previous));
    const auto rotation = z * std::conj(w.previous) / std::max(level, kPowerFloor);
    w.previous = z;
    w.fast += shortPowerStep_ * (rotation - w.fast);
    w.rotation += broadbandStep_ * (rotation - w.rotation);
    const float strength = confidence(std::norm(w.rotation), 0.80f, 0.925f) *
                           confidence(std::norm(w.fast), 0.68f, 0.90f);
    if (strength == 0.0f || floorGain_ == 1.0f) return;
    // A half-frame hop advances the bin center by k*pi.
    const auto phase = k % 2 == 0 ? w.fast : -w.fast;
    const float offset = static_cast<float>(std::arg(phase) / kPi);
    if (std::abs(offset) > 0.75f) {
        w = {};
        return;
    }

    // A sinusoid under the sine window has a main lobe proportional to
    // 1/(1/4 - x^2) at integer offsets from its peak. Project onto that
    // shape, cancelling the common factors at +/- half a bin explicitly.
    std::array<float, 2 * radius + 1> weights;
    float energy = 0;
    Complex sum = {};
    for (int i = -radius; i <= radius; ++i) {
        const float d = offset - i;
        float weight = 1.0f;
        if (i == 1) weight = -(0.5f + offset) / (1.5f - offset);
        else if (i == -1) weight = -(0.5f - offset) / (1.5f + offset);
        else if (i != 0) weight = (0.25f - offset * offset) / (0.25f - d * d);
        weights[i + radius] = weight;
        energy += weight * weight;
        sum += spectrum_[k + i] * weight;
    }
    const float depth = strength * (1.0f - floorGain_ * floorGain_);
    const auto line = sum * (depth / energy);
    for (int i = -radius; i <= radius; ++i) spectrum_[k + i] -= weights[i + radius] * line;
}

void SpectralDenoiserV3::applyTransientGains(bool possibleHighFrequencyPop) noexcept {
    if (age_ < startupHops_) return;
    Bins powers;
    for (int k = 0; k < bins_; ++k) powers[k] = std::norm(spectrum_[k]);
    // During a level drop the preceding voice can leave the mask wide open.
    // A brief burst concentrated above the speech band can then pass at
    // unity. Measure its shape above the fan and vowel fundamentals.
    float highFrequencyPop = 0;
    if (possibleHighFrequencyPop && hop_ * binHz_ >= 16000.0f) {
        const int firstUpper = static_cast<int>(1600.0f / binHz_) + 1;
        const int firstRing = static_cast<int>(std::ceil(8500.0f / binHz_));
        const int lastRing = static_cast<int>(16000.0f / binHz_);
        float upperPower = 0;
        float ringPower = 0;
        for (int k = firstUpper; k <= hop_; ++k) {
            upperPower += powers[k];
            if (k >= firstRing && k <= lastRing) ringPower += powers[k];
        }
        highFrequencyPop = confidence(ringPower / std::max(upperPower, kPowerFloor), 0.45f, 0.65f);
    }
    for (int k = 0; k < bins_; ++k) {
        const int left = std::max(0, k - 1);
        const int right = std::min(bins_ - 1, k + 1);
        const float present = powers[left] + 2.0f * powers[k] + powers[right];
        const float background = noiseFloorAt(left) + 2.0f * noiseFloorAt(k) + noiseFloorAt(right);
        // Preserve a click's local spectral peaks without opening bins in
        // which the energy can still be explained by the learned background.
        const float excess = std::max(0.0f, 1.0f - 1.30f * background / std::max(present, kPowerFloor));
        // A localized transient freezes the noise estimator. Interpolate
        // from the last posterior to unity with the unexplained fraction.
        float gain = gain_[k] + (1.0f - gain_[k]) * excess;
        if (highFrequencyPop > 0.0f) {
            // Lower only the upper bins. The synthesis windows blend
            // the repair into the adjacent hops.
            const float reject = highFrequencyPop * confidence(k * binHz_, 6500.0f, 9000.0f);
            gain -= reject * std::max(0.0f, gain - floorGain_);
        }
        spectrum_[k] *= gain;
    }
}

bool SpectralDenoiserV3::ringingPop(int center) const noexcept {
    // Each center belongs to one window, with half a hop of context on
    // either side. A vowel can be louder than the impact itself.
    if (center < hop_ / 2 || center >= hop_ + hop_ / 2) return false;
    const float edge = input_[center] - input_[center - 1];
    const float prior = input_[center - 1] - input_[center - 2];
    const float steepest = std::max(std::abs(edge), std::abs(prior));
    if (steepest < 0.04f) return false;
    const int unit = popUnit_;  // ~0.5 ms
    const int lag = std::max(2, unit / 4);
    const auto energy = [&](int first, int end, int delay) {
        float sum = 0;
        for (int i = center + first * unit; i < center + end * unit; ++i) {
            const float x = input_[i] - input_[i - delay];
            sum += x * x;
        }
        return sum / ((end - first) * unit);
    };

    // Compare short differences with the flanks, not full-band frame
    // power. Bass and a nearby fan otherwise hide even a sharp impulse.
    float peak = 0;
    for (int i = center - unit; i < center + unit; ++i) peak = std::max(peak, std::abs(input_[i]));
    if (peak < 0.06f) return false;  // Keep quiet mouth sounds.
    const float core = energy(-1, 1, 1);

    // A ringing impact loses high frequencies faster than total energy.
    // Compare one-sample differences with differences over ~125 us.
    const float ring = energy(1, 4, lag);
    const float bed = std::max(energy(-5, -1, lag), energy(4, 8, lag));
    const float impact = energy(-1, 1, lag);
    if (steepest * steepest > 0.11f * (2 * unit) * core &&
        core > 6.0f * std::max(energy(-5, -1, 1), energy(4, 8, 1)) &&
        ring > 3.0f * bed && ring > 0.10f * impact &&
        ring * core > 2.3f * impact * energy(1, 4, 1) &&
        energy(1, 2, lag) > 1.6f * energy(2, 4, lag)) return true;

    // A strong vowel can mask the ring even in the first difference.
    // Require a concentrated strike and a decaying tail in curvature.
    const auto curvature = [&](int first, int end) {
        float sum = 0;
        for (int i = center + first * unit; i < center + end * unit; ++i) {
            const float x = input_[i] - 2 * input_[i - 1] + input_[i - 2];
            sum += x * x;
        }
        return sum / ((end - first) * unit);
    };
    const float strike = curvature(-1, 1);
    const float tail = curvature(1, 4);
    const float flanks = std::max(curvature(-5, -1), curvature(4, 8));
    const float peakPower = (edge - prior) * (edge - prior);
    const float total = (2 * unit) * strike;
    // A very sharp reversal can establish contrast even when a vowel
    // masks the tail. A step at recording start lacks that reversal.
    const bool distinct = tail > 3.0f * flanks && tail > 0.0005f * strike;
    const bool masked = edge * prior < 0 && peakPower > 0.30f * total &&
                        strike > 20.0f * flanks && tail > 0.006f * strike;
    return (distinct || masked) && peakPower > 0.22f * total && tail < 0.12f * strike &&
           curvature(1, 2) > 1.8f * curvature(2, 4);
}

void SpectralDenoiserV3::attenuatePop(int center) noexcept {
    const int unit = popUnit_;
    if (center >= hop_ / 2) {
        // A loud vowel needs a shorter, frequency-selective repair. Measure
        // both flanks once so a split event uses the same blend in both hops.
        float power = 0;
        for (int i = 0; i < 4 * unit; ++i) {
            const float left = input_[center - 6 * unit + i];
            const float right = input_[center + 4 * unit + i];
            power += left * left + right * right;
        }
        const float rms = std::sqrt(power / (8 * unit));
        popVoice_ = confidence(rms, 0.012f, 0.025f);
        // Preserve more upper harmonics as the vowel overtakes the pop.
        popPresence_ = confidence(rms, 0.075f, 0.125f);
    }

    const int start = center - 2 * unit;
    const int fadeEnd = center + std::min(10 * unit, hop_ / 2);
    if (popVoice_ > 0) {
        // Filter reconstructed audio, never splice the noisy input back in.
        // Keep the preceding hop's samples. Only the last kernel radius
        // needs lookahead, where the current window dominates the overlap.
        const int first = start - unit;
        const int end = std::min(center + 4 * unit, hop_ + unit);
        for (int i = std::max(0, first); i < end; ++i) {
            popContext_[i - first] = i < hop_ ? ready_[i] : accum_[i - hop_];
        }
    }
    const auto tap = [&](int j) {
        return popKernels_[0][j] + popPresence_ * (popKernels_[1][j] - popKernels_[0][j]);
    };
    const float depth = 1.0f - floorGain_ * floorGain_;
    for (int i = std::max(0, start); i < std::min(hop_, fadeEnd); ++i) {
        const float attack = static_cast<float>(i - start) / unit;
        const float release = static_cast<float>(fadeEnd - i) / (2 * unit);
        float correction = -ready_[i] * std::min({1.0f, attack, release}) * (1.0f - popVoice_);
        if (popVoice_ > 0 && i < center + 3 * unit) {
            const int pos = i - start + unit;
            float sample = tap(0) * popContext_[pos];
            for (int j = 1; j <= unit; ++j) {
                sample += tap(j) * (popContext_[pos - j] + popContext_[pos + j]);
            }
            const float fade = std::min({1.0f, attack, (center + 3 * unit - i) / (2.0f * unit)});
            correction += (sample - ready_[i]) * fade * popVoice_;
        }
        ready_[i] += depth * correction;
    }
}

void SpectralDenoiserV3::processFrame() noexcept {
    float energy = 0;
    float firstHalfEnergy = 0;
    float recent = 0;
    float previous = 0;
    float earlier = 0;
    float peak = 0;
    float edgeEnergy = 0;
    float recentEdges = 0;
    float previousEdges = 0;
    float earlierEdges = 0;
    float peakEdges = 0;
    int sharpest = 0;
    float sharpestChange = 0;
    float previousEdge = 0;
    float lastSample = input_[0];
    bool abruptRise = false;
    int untilBucket = transientSamples_;
    for (int i = 0; i < frame_; ++i) {
        const float power = input_[i] * input_[i];
        const float edge = input_[i] - lastSample;
        const float change = std::abs(edge - previousEdge);
        if (change > sharpestChange) {
            sharpest = i;
            sharpestChange = change;
        }
        previousEdge = edge;
        recentEdges += edge * edge;
        lastSample = input_[i];
        recent += power;
        energy += power;
        if (i == hop_ - 1) firstHalfEnergy = energy;
        if (--untilBucket == 0 || i == frame_ - 1) {
            peak = std::max(peak, earlier + previous + recent);
            peakEdges = std::max(peakEdges, earlierEdges + previousEdges + recentEdges);
            edgeEnergy += recentEdges;
            // A short, sustained step can open the fast broadband path.
            // Require a complete bucket after the edge to exclude pops.
            abruptRise |= untilBucket == 0 && earlier > transientSamples_ * 1e-16f &&
                previous >= 2.0f * earlier && recent >= std::max(4.5f * earlier, 0.8f * previous);
            earlier = previous;
            previous = recent;
            recent = 0;
            earlierEdges = previousEdges;
            previousEdges = recentEdges;
            recentEdges = 0;
            untilBucket = transientSamples_;
        }
    }
    // Keep localized transients out of the broadband noise estimate.
    const bool fullBandTransient = peak > 0.80f * energy && peak > frame_ * 1e-7f;
    // A nearby fan can hide a lip or tongue click in the full-band energy.
    // First differences expose the short burst above the low motor rumble.
    const bool upperBandTransient = peakEdges > 0.67f * edgeEnergy && peakEdges > frame_ * 1e-11f;
    const bool pop = floorGain_ < 1.0f && ringingPop(sharpest);
    const bool transient = fullBandTransient || upperBandTransient || pop;
    const float secondHalfEnergy = energy - firstHalfEnergy;
    const bool levelDrop = energy < 0.35f * frameEnergy_;
    const bool completeLevelDrop = levelDrop &&
        firstHalfEnergy >= 0.35f * secondHalfEnergy && secondHalfEnergy >= 0.35f * firstHalfEnergy;
    // Require a sharp drop from a clearly voiced sound. Quiet mouth
    // activity alone can produce a similarly concentrated upper-band burst.
    const bool possibleHighFrequencyPop = upperBandTransient && !fullBandTransient && !pop &&
        (pitchHold_ || bassHold_) && peakEdges > 0.85f * edgeEnergy &&
        frameEnergy_ > frame_ * (0.004f * 0.004f) && energy < 0.04f * frameEnergy_;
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
        motorPresence_ = 0;
        airflowScale_ = 1;
        motorDrift_ = 0;
        stationaryPitchBlocks_ = 0;
        stationaryPitchMemoryBlocks_ = 0;
        localRiseHops_.fill(0);
        unvoicedBands_.fill({});
        if (silent_ == 0) {
            resumeFrames_ = 0;
            onsetTrust_ = lowRise_ = 0;
            persistence_.fill(0);
            breathPrior_.fill(0);
            whisperPrior_.fill(0);
            resetPhaseHistory();
            voicedSupport_ = 0;
            voicePrior_.fill(0);
            coherentBins_.fill({});
            rotorLock_ = {};
            motorRotation_.fill({});
            motorFrequency_ = 0;
            coherentFrameValid_.fill(false);
            rumbleBedPersistence_ = 0;
            rumbleTone_ = {};
            std::fill_n(shortPower_.begin(), bins_, kPowerFloor);
        }
        if (silent_ < silenceHops_ && ++silent_ == silenceHops_) {
            verifyResume_ = profileRevision_ != 0 || provisionalProfile_;
            // Delay the decision until two active spectra are available.
            // Never apply the old mask to a partially silent window.
            if (verifyResume_) std::fill_n(gain_.begin(), bins_, 1.0f);
            else resetNoiseEstimator();
        }
    } else {
        silent_ = 0;
    }
    // Filter each sample once and retain it for both overlapping windows.
    // Keep raw samples available for transient, pitch and rumble detection.
    float* tail = residualInput_.data() + hop_;
    std::copy_n(input_.begin() + hop_, hop_, tail);
    removeMainsHum(tail);
    if (energy > 0) analyze();
    // Estimate coherent lines from the raw spectrum. Adapt the broadband
    // floor and calculate its gain using the spectrum that will be masked.
    const bool motorStep = silent_ == 0 && reduceCoherentNoise(transient);
    if (silent_) whine_ = {};
    else if (transient) whine_.previous = {};
    else if (age_ > kSeedHops) removeWhine();
    // The first two active windows can still contain silence. Keep their audio
    // in the overlap-add, but keep their low powers out of the minimum history.
    if (!transient && silent_ == 0 && readyForEstimation()) {
        // Inspect the first full frame after the drop. Looking for an onset
        // in every subsequent quiet frame can reopen a flat noise bed.
        updateGains(completeLevelDrop && !levelDropChecked_, motorStep);
        levelDropChecked_ |= completeLevelDrop;
    }

    if (transient) {
        // A transient breaks phase continuity but need not end a vowel.
        resetPhaseHistory();
        voicedSupport_ *= 0.93f;
    }
    if (transient && floorGain_ < 1.0f) applyTransientGains(possibleHighFrequencyPop);
    if (energy > 0 && !transient && floorGain_ < 1.0f) {
        for (int k = 0; k < bins_; ++k) spectrum_[k] *= gain_[k];
    }
    if (energy > 0) {
        synthesize();
    } else {
        // Flush the previous overlap even when this entire window is zero.
        std::copy_n(accum_.begin(), hop_, ready_.begin());
        std::fill_n(accum_.begin(), hop_, 0.0f);
    }
    // Finish any envelope crossing the hop before handling the next peak.
    if (popCenter_) attenuatePop(popCenter_ - hop_);
    popCenter_ = pop ? sharpest : 0;
    if (popCenter_) attenuatePop(popCenter_);
    removeRumbleTone(ready_.data());
    std::copy_n(tail, hop_, residualInput_.begin());
    std::copy_n(input_.begin() + hop_, hop_, input_.begin());
}

void SpectralDenoiserV3::adaptNoiseDrop(const Bins& power) noexcept {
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
        shortPower_[k] = std::max(kPowerFloor, shortPower_[k] * scale);
        ambient_[k] = std::max(kPowerFloor, ambient_[k] * scale);
        noise_[k] = std::max(kPowerFloor, noise_[k] * scale);
        localFloor_[k] *= scale;
        reference_[k] *= scale;
        for (auto& block : history_) {
            if (block[k] != kNoMinimum) block[k] = std::max(kPowerFloor, block[k] * scale);
        }
    }
}

void SpectralDenoiserV3::updateGains(bool completeLevelDrop, bool motorStep) noexcept {
    Bins power;
    for (int k = 0; k < bins_; ++k) power[k] = std::norm(spectrum_[k]);
    if (age_ == 0) {
        bandBaseline_.fill(1.0f);
        for (auto& block : history_) std::fill_n(block.begin(), bins_, kNoMinimum);
        for (int k = 0; k < bins_; ++k) {
            smoothed_[k] = std::fmax(power[k], kPowerFloor);
            noise_[k] = smoothed_[k];
            shortPower_[k] = smoothed_[k];
        }
    }
    if (completeLevelDrop && age_ >= startupHops_) adaptNoiseDrop(power);

    std::array<double, kMaxBins> prefix;
    double sum = 0;
    const bool seeding = age_ < kSeedHops;
    const bool holdBroadbandFloor = broadbandRiseHops_ != 0.0f && !fastBroadbandRise_;
    const float smooth = seeding ? 1.0f / (age_ + 1) : smoothStep_;
    bool stationaryRise = motorStep;
    for (int k = 0; k < bins_; ++k) {
        const bool coherent = k < kCoherentBins && coherentBins_[k].evidence >= 0.65f;
        stationaryRise |= abruptRiseHops_ != 0 && !coherent && linePersistence_[k] >= 0.35f &&
            k * binHz_ >= 60.0f && k * binHz_ < kPitchProtectionHz && power[k] >= 2.5f * smoothed_[k];
        const float current = std::fmax(power[k], kPowerFloor);
        smoothed_[k] += smooth * (current - smoothed_[k]);
        shortPower_[k] += shortPowerStep_ * (current - shortPower_[k]);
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
        tonal[k] = confidence(smoothed_[k] / std::fmax(local, kPowerFloor), 6.0f, 16.0f);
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
            level >= 0.97f * std::fmax(smoothed_[left], smoothed_[right]) &&
            power[k] >= 0.78f * std::fmax(power[left], power[right]) &&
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
            ambient_[k] = smoothed_[k];
            noise_[k] = smoothed_[k];
        } else {
            minimum = std::fmin(minimum, smoothed_[k]);

            // A lower envelope rejects short bursts. The rise cap follows
            // broadband changes while guarding tonal foreground peaks.
            float envelope = minimum;
            for (const auto& block : history_) envelope = std::fmin(envelope, block[k]);
            // Keep collecting minima, but let the established floor rise
            // only once the foreground has ended or outlasted its hold.
            const bool holdFloor = holdBroadbandFloor || protectedBands[noiseBand];
            const float rise = holdFloor ? 1.0f : fastRise_ + tone[k] * (slowRise_ - fastRise_);
            noise_[k] = std::fmin(envelope * 2.2f, std::fmax(kPowerFloor, noise_[k] * rise));
        }

        const float weight = 1.0f - tone[k];
        const int band = bandIndex_[k];
        bandPower[band] += weight * std::fmin(40.0f, power[k] / noiseFloorAt(k));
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
            ambient_[k] *= scale;
            // A motor step confirmed by a persistent line raises the line
            // along with the broadband floor. Do not keep its old SNR.
            reference_[k] *= fastBroadbandRise_ ? 1.10f * noiseScale : scale;
            if (broadbandRiseHops_ >= gradualRiseHops_) {
                reference_[k] = std::fmax(reference_[k], 0.95f * smoothed_[k]);
            }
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
    // Use original phase history to decide how much the deterministic
    // subtraction explained. Noise history and SNR keep using residual power.
    const int newest = (coherentPosition_ + coherentDelay_ - 1) % coherentDelay_;
    const int last = std::min({hop_ - 1, kCoherentBins - 1, static_cast<int>(3400.0f / binHz_)});
    for (int k = 2; k <= last; ++k) {
        const auto& line = coherentBins_[k];
        if (line.evidence < 0.75f) continue;
        // A phase-locked subtraction already accounted for this line.
        // Do not extend a stationary notch over a new low vowel.
        if (rotorLock_.mix > 0.50f && lowRise_ > 0.15f && rotorLock_.covers(k)) continue;
        const float raw = std::fmax(kPowerFloor, std::norm(line.history[newest]));
        const float explained = std::fmax(0.0f, 1.0f - power[k] / raw);
        const float certainty = confidence(line.evidence, 0.75f, 1.0f) *
            confidence(explained, 0.30f, 0.74f);
        for (int j = k - 1; j <= k + 1; ++j) {
            // A strong new tonal component in what remains can be a
            // moving voice harmonic. Let the residual floor alone
            // decide its gain while the known motor line stays removed.
            const float movingVoice = tone[j] *
                confidence(smoothed_[j] / noiseFloorAt(j), 1.7f, 3.8f);
            stationary[j] = std::fmax(stationary[j], certainty * (1.0f - 0.98f * movingVoice));
        }
    }
    // Block zero runs the pitch correlations. Schedule the expensive
    // low-frequency scan on the next hop, when voice pitch checks are deferred.
    if (blockAge_ == 1 && age_ >= startupHops_) trackRumbleTone();
    if (blockAge_ == 1 || blockAge_ % 3 == 0) updateMotorRotation();

    // Preserve the first fricative while gathering envelope statistics.
    float fricative = 0.0f;
    if (age_ < fricativeFadeHops_ && hop_ * binHz_ >= 10000.0f) {
        const auto meanPower = [&](float lowHz, float highHz) {
            const int first = static_cast<int>(lowHz / binHz_);
            const int last = std::min(hop_, static_cast<int>(highHz / binHz_));
            return (prefix[last] - prefix[first - 1]) / (last - first + 1);
        };
        const double mid = meanPower(2200.0f, 6000.0f);
        const double outside = std::fmax(meanPower(300.0f, 1200.0f), meanPower(8200.0f, 12000.0f));
        const float shape = confidence(static_cast<float>(mid / std::fmax(outside, static_cast<double>(kPowerFloor))),
                                       1.35f, 2.1f);
        fricative = 0.85f * shape * (1.0f - confidence(static_cast<float>(age_), startupHops_, fricativeFadeHops_));
    }
    if (!bootstrap_.settled) {
        // A flat high-frequency bed is already measurable even during
        // a fricative. Let its ordinary startup estimator settle.
        const int split = std::min(hop_, static_cast<int>(3200.0f / binHz_));
        const int end = std::min(hop_, static_cast<int>(10000.0f / binHz_));
        if (age_ >= startupHoldHops_ && prefix[split] * end < 1.35 * prefix[end] * split) {
            bootstrap_ = {};
            bootstrap_.settled = true;
        } else {
            updateBootstrap(power);
        }
    }
    updateAirflow();
    updateNoiseMemory(tonal, stationary, attack);
    updateMask(power, tone, tonal, stationary, attack, fricative);
    if (++blockAge_ == blockHops_) {
        blockAge_ = 0;
        block_ = (block_ + 1) % kHistory;
        std::fill_n(history_[block_].begin(), bins_, kNoMinimum);
    }
    if (age_ < std::max(fricativeFadeHops_, kSeedHops)) ++age_;
}

// At cold start the very first minima may be the breath itself.
// Accumulate modulation over independent bands until a stable bed
// appears. A single varying motor line cannot establish foreground.
void SpectralDenoiserV3::updateBootstrap(const Bins& power) noexcept {
    auto& state = bootstrap_;
    constexpr float upperHz[] = {190, 750, 1600, 3200, 8000};
    int k = 0;
    for (int b = 0; b < 5; ++b) {
        const int end = std::min(bins_, static_cast<int>(std::round(upperHz[b] / binHz_)));
        for (; k < end; ++k) state.sum[b] += power[k];
    }
    if (blockAge_ + 1 != blockHops_) return;
    state.history[state.next] = state.sum;
    state.sum = {};
    state.next = (state.next + 1) % state.history.size();
    if (state.count < static_cast<int>(state.history.size())) ++state.count;
    if (state.count < 4) return;

    Bootstrap::Energy band {};
    float total = 0;
    float airVariance = 0;
    float largest = 0;
    float second = 0;
    for (int b = 0; b < 5; ++b) {
        float sum = 0;
        float squares = 0;
        for (int i = 0; i < state.count; ++i) {
            const float value = state.history[i][b];
            sum += value;
            squares += value * value;
        }
        band[b] = sum;
        total += sum;
        if (b == 0) continue;
        const float cv2 = std::max(0.0f, state.count * squares /
            std::max(kPowerFloor * kPowerFloor, sum * sum) - 1.0f);
        if (b == 4) {
            airVariance = cv2;
            continue;
        }
        second = std::max(second, std::min(largest, cv2));
        largest = std::max(largest, cv2);
    }
    // Product of the two strongest coefficients of variation. An
    // isolated line or a barely populated band is insufficient.
    const float modulation = std::sqrt(largest * second);
    const float body = (band[1] + band[2]) / std::max(total, kPowerFloor);
    // Reject speed changes confined to the rumble bands. For a
    // bass-heavy onset require energy in the fricative bands as well.
    const float shape = confidence(body, 0.67f, 0.81f);
    const float air = band[4] / std::max(total, kPowerFloor);
    const float dynamic = confidence(air, 0.003f, 0.012f) * confidence(airVariance, 0.05f, 0.12f) *
        confidence(modulation, 0.08f, 0.135f);
    const float evidence = dynamic + (1.0f - dynamic) * shape * confidence(modulation, 0.025f, 0.040f);
    state.uncertainty += (evidence > state.uncertainty ? 0.85f : 0.40f) * (evidence - state.uncertainty);
    if (state.count == static_cast<int>(state.history.size()) && state.uncertainty < 0.06f) {
        state.uncertainty = 0;
        state.settled = true;
    }
}

// A mute breaks phase continuity but not necessarily the noise state.
// Skip the partial first hop. Accumulate the next pair in shortPower_,
// which was cleared at the mute boundary and is not used until updateGains.
bool SpectralDenoiserV3::readyForEstimation() noexcept {
    if (!verifyResume_) return age_ != 0 || ++bootstrapHops_ == kBootstrapHops;
    if (++resumeFrames_ == 1) return false;
    for (int k = 0; k < bins_; ++k) shortPower_[k] += 0.5f * std::norm(spectrum_[k]);
    if (resumeFrames_ < 3) return false;
    verifyResume_ = false;
    const int match = matchSource();
    if (match < 0) {
        // This frame is already complete. Seed from it, without applying
        // either the previous reference or a second attenuation mask.
        resetNoiseEstimator();
    } else {
        if (provisionalProfile_) {
            // Only the same spectrum across a long mute can confirm
            // a short observation. Do not replace an established slot.
            noiseProfiles_[match].revision = ++profileRevision_;
            provisionalProfile_ = false;
        }
        restoreProfile(match);
    }
    return true;
}

int SpectralDenoiserV3::matchSource() const noexcept {
    int best = -1;
    float bestScore = 0;
    float observed = 0.0f;
    for (int k = 0; k < bins_; ++k) observed += shortPower_[k];
    for (int i = 0; i < static_cast<int>(noiseProfiles_.size()); ++i) {
        const auto& profile = noiseProfiles_[i];
        const bool provisional = i == 0 && provisionalProfile_;
        if (!profile.revision && !provisional) continue;
        float expected = 0, common = 0, overlap = 0;
        int anchors = 0;
        for (int k = 0; k < bins_; ++k) {
            // The phase predictor is cold. Compare against the power
            // before coherent subtraction, including stored motor lines.
            const float current = shortPower_[k];
            const float line = k < kCoherentBins ? std::abs(profile.lineAdvance[k]) : 0.0f;
            const float prior = std::max(profile.power[k], line);
            expected += prior;
            common += std::sqrt(current * prior);
            overlap += std::min(2.0f * current, prior);
            anchors += current > 0.10f * prior && current < 3.0f * prior;
        }
        // A few changing low-frequency lines can dominate the sum.
        // Require both spectral agreement and broad support to offset it.
        if (observed > 5.0f * expected || observed < 0.20f * expected) continue;
        const float similarity = common * common / std::max(kPowerFloor * kPowerFloor, observed * expected);
        if (overlap < 0.60f * expected && (anchors < 0.85f * bins_ || similarity < 0.82f)) continue;
        // An onset can add power in many bands. A supported motor or
        // many consistent bins can still verify the stored background.
        float supported = 0;
        for (int k = 2; k < kCoherentBins && k < bins_; ++k) {
            const auto& bin = coherentBins_[k];
            const auto phase = profile.lineAdvance[k];
            const float power = std::abs(phase);
            const float agree = (bin.advance * std::conj(phase)).real();
            if (agree > 0.72f * power * bin.recentPower)
                supported += std::min(power, bin.recentPower);
        }
        if (provisional && profile.harmonicHz > 0.0f && supported < 0.025f * expected) continue;
        if (similarity < 0.78f && anchors < 0.68f * bins_ && supported < 0.025f * expected) continue;
        const float score = similarity + 0.25f * anchors / bins_ + 0.20f * std::min(1.0f, supported / expected);
        if (score > bestScore) {
            bestScore = score;
            best = i;
        }
    }
    return best;
}

void SpectralDenoiserV3::restoreProfile(int index) noexcept {
    const auto& profile = noiseProfiles_[index];
    if (activeNoiseProfile_ != index || age_ < startupHops_) {
        // A different remembered device must not inherit the latest
        // device's minima, slow floor, or transient detector baseline.
        activeNoiseProfile_ = index;
        block_ = blockAge_ = 0;
        age_ = fricativeFadeHops_;
        bandBaseline_.fill(1.0f);
        bandLevel_.fill(1.0f);
        std::fill_n(localFloor_.begin(), bins_, 0.0f);
        std::fill_n(linePersistence_.begin(), bins_, 0.0f);
        for (auto& block : history_) std::fill_n(block.begin(), bins_, kNoMinimum);
        for (int k = 0; k < bins_; ++k) {
            const float seed = profile.power[k];
            history_[0][k] = ambient_[k] = noise_[k] = reference_[k] = seed;
        }
        subBassPersistence_ = subBassLevel_ = 0;
        confirmedStationaryPitchHz_ = 0;
    }
    bootstrap_ = {};
    bootstrap_.settled = true;
    quietProfileObservations_ = 0;
    profileCountdown_ = blockHops_;
    for (int k = 0; k < bins_; ++k) {
        smoothed_[k] = reference_[k];
        const float low = 1.0f - confidence(k * binHz_, 270.0f, 570.0f);
        const float estimate = (1.0f + 0.12f * low) * profile.power[k];
        reference_[k] += low * std::max(0.0f, estimate - reference_[k]);
        shortPower_[k] = 0.5f * (reference_[k] + shortPower_[k]);
    }
    onsetTrust_ = 1.0f;
    rumbleBedPersistence_ = profile.rumble;
    // Restore angular velocity only after checking it against the new
    // input. All complex signal samples come from the current stream.
    const int newest = (coherentPosition_ + coherentDelay_ - 1) % coherentDelay_;
    for (int k = 2; k < kCoherentBins && k < bins_; ++k) {
        auto& bin = coherentBins_[k];
        const auto phase = profile.lineAdvance[k];
        const float power = std::abs(phase);
        if (power <= kPowerFloor || bin.recentPower <= kPowerFloor) continue;
        const float agree = (bin.advance * std::conj(phase)).real();
        if (agree < 0.55f * power * bin.recentPower) continue;
        const float prior = std::min(power, bin.recentPower);
        const auto rotation = phase / power;
        bin.averageAdvance = rotation * prior;
        bin.power = prior;
        bin.advance = rotation * bin.recentPower;
        bin.longPower = 0;
        bin.longAdvance = {};
        bin.evidence = 1.0f;
        bin.estimate = bin.history[newest] * 0.75f;
    }
}

void SpectralDenoiserV3::updateAirflow() noexcept {
    // A rising motor changes both the phase of learned lines and the
    // broadband floor. The lower quartile rejects localized mouth sounds.
    // Use this correction only for the mask, leaving the minima intact.
    float scale = 1.0f;
    if (motorDrift_ > 0.04f) {
        Bands airflow {};
        for (int b = 0; b < numNoiseBands_; ++b) {
            const int first = noiseBandEdges_[b];
            const int end = noiseBandEdges_[b + 1];
            for (int k = first; k < end; ++k) airflow[b] += std::min(10.0f, smoothed_[k] / ambient_[k]);
            airflow[b] /= end - first;
        }
        const auto quartile = airflow.begin() + numNoiseBands_ / 4;
        std::nth_element(airflow.begin(), quartile, airflow.begin() + numNoiseBands_);
        const float common = *quartile;
        scale = 1.0f + confidence(motorDrift_, 0.04f, 0.31f) * std::max(0.0f, common - 1.08f);
    }
    airflowScale_ += closeStep_ * (scale - airflowScale_);
}

void SpectralDenoiserV3::updateNoiseMemory(const Bins& tonal, const Bins& stationary, const Bands& attack) noexcept {
    // The initial minima may still contain sustained air.
    if (bootstrap_.uncertainty > 0.0f || onsetTrust_ > 0.25f) return;
    if (profileCountdown_ > 0) {
        --profileCountdown_;
        return;
    }
    profileCountdown_ = noiseProfileInterval_ - 1;
    if (age_ < startupHops_) return;
    Bands measured {};
    Bands variation {};
    float foregroundTones = 0.0f;
    float harmonicPower = 0.0f;
    float voicedPower = 0.0f;
    int varyingBands = 0;
    bool unstable = false;
    for (int band = 0; band < numNoiseBands_; ++band) {
        const int first = noiseBandEdges_[band];
        const int end = noiseBandEdges_[band + 1];
        float fast = 0.0f;
        for (int k = first; k < end; ++k) {
            const float power = smoothed_[k];
            measured[band] += power;
            fast += shortPower_[k];
            if (k * binHz_ < kPitchProtectionHz) {
                foregroundTones += (1.0f - stationary[k]) *
                    tonal[k] * power;
                harmonicPower += stationary[k] * power;
                voicedPower += power;
            }
        }
        variation[band] = std::abs(fast - measured[band]) / measured[band];
        varyingBands += variation[band] > 0.25f;
        unstable |= variation[band] > 0.44f;
    }

    unstable |= varyingBands >= 3;
    const auto distance = [&](const Bands& reference, const Bands& range) {
        float squared = 0.0f;
        for (int band = 0; band < numNoiseBands_; ++band) {
            const float scale = std::max(measured[band], reference[band]);
            const float deviation = std::abs(measured[band] - reference[band]) / scale;
            const float excess = std::max(0.0f, deviation - range[band]);
            squared += excess * excess;
        }
        return squared / numNoiseBands_;
    };

    const float motor = motorFrequency_ > 0.0f ? motorFrequency_ : confirmedStationaryPitchHz_;
    float bestDistance = 1.0f;
    int best = -1;
    for (int i = 0; i < static_cast<int>(noiseProfiles_.size()); ++i) {
        const NoiseProfile& profile = noiseProfiles_[i];
        if (profile.revision == 0) continue;
        if (motor > 0 && profile.harmonicHz > 0 &&
            std::abs(motor - profile.harmonicHz) > 0.08f * profile.harmonicHz) continue;
        const float match = distance(profile.bandPower, profile.variation);
        if (match < bestDistance) {
            bestDistance = match;
            best = i;
        }
    }
    const bool close = bestDistance < 0.0225f;
    const float presence = *std::max_element(attack.begin(), attack.begin() + bands_);
    const float voice = foregroundTones / std::max(voicedPower, kPowerFloor);
    const bool stationaryHarmonics = harmonicPower > 0.38f * voicedPower;
    // A stationary motor can trip the pitch detector for voice. Allow
    // stable lines corroborated by the long-running harmonic tracker.
    bool unexplained = false;
    if (activeNoiseProfile_ >= 0) {
        const NoiseProfile& known = noiseProfiles_[activeNoiseProfile_];
        for (int band = 0; band < numNoiseBands_; ++band) {
            const float ratio = measured[band] / known.bandPower[band];
            unexplained |= ratio > 1.40f + 2.0f * known.variation[band] &&
                (unvoicedBands_[band].hold > 0 || ratio > 1.75f);
        }
    }
    const bool freshOnset = abruptRiseHops_ != 0 && presence > 0.45f && varyingBands >= 1;
    const bool varyingVoiced = !stationaryHarmonics && (voice > 0.45f || pitchHold_ || bassHold_) &&
        varyingBands >= 1;
    const bool possibleForeground = unstable || freshOnset || varyingVoiced ||
        std::any_of(unvoicedBands_.begin(), unvoicedBands_.begin() + numNoiseBands_,
                    [](const UnvoicedBand& b) { return b.hold != 0; });
    if (possibleForeground || (close && unexplained)) {
        quietProfileObservations_ = std::max(0, quietProfileObservations_ - 3);
        return;
    }

    if (close) {
        activeNoiseProfile_ = best;
        quietProfileObservations_ = 0;
    } else {
        // An unexplained broadband lift might be a very long exhale.
        // A new source must either have stable harmonic evidence, or have
        // at least two bands materially below the last known background.
        int lowerBands = 0;
        if (activeNoiseProfile_ >= 0) {
            const auto& previous = noiseProfiles_[activeNoiseProfile_].bandPower;
            for (int b = 0; b < numNoiseBands_; ++b) lowerBands += measured[b] < 0.72f * previous[b];
        }
        if (activeNoiseProfile_ >= 0 && !stationaryHarmonics && lowerBands < 2) {
            quietProfileObservations_ = 0;
            return;
        }
        const Bands tolerance {};
        const float deviation = distance(pendingNoise_, tolerance);
        if (quietProfileObservations_ == 0 || deviation > 0.095f) {
            pendingNoise_ = measured;
            quietProfileObservations_ = 0;
        }
        if (++quietProfileObservations_ < noiseProfileWarmup_) {
            // While the bank is empty, cache one stable observation.
            // Its revision stays zero: it cannot guide ongoing learning.
            if (profileRevision_ || provisionalProfile_) return;
            // Locking onto a motor changes the residual power. A
            // confirmed rotation supplies additional independent evidence.
            const bool locked = motorFrequency_ > 0.0f && motorPresence_ > 0.95f;
            const int required = std::max(3, noiseProfileWarmup_ / (locked ? 4 : 2));
            if (quietProfileObservations_ < required || deviation >= (locked ? 0.045f : 0.0225f)) return;
            provisionalProfile_ = true;
            best = 0;
        } else {
            provisionalProfile_ = false;
            quietProfileObservations_ = 0;
            best = static_cast<int>(std::min_element(noiseProfiles_.begin(), noiseProfiles_.end(),
                [](const NoiseProfile& a, const NoiseProfile& b) { return a.revision < b.revision; }) -
                noiseProfiles_.begin());
            activeNoiseProfile_ = best;
        }
    }

    NoiseProfile& profile = noiseProfiles_[best];
    // A full observation can replace a provisional slot. Assign new
    // values directly to avoid rounding against an unrelated power scale.
    const auto update = [this, close](float previous, float observed) {
        return close ? previous + noiseProfileStep_ * (observed - previous) : observed;
    };
    if (!provisionalProfile_) profile.revision = ++profileRevision_;
    profile.rumble = rumbleBedPersistence_;
    for (int k = 2; k < kCoherentBins && k < bins_; ++k) {
        const auto& bin = coherentBins_[k];
        profile.lineAdvance[k] = bin.evidence > 0.85f ? bin.averageAdvance : std::complex<float>{};
    }
    if (motor > 0) {
        profile.harmonicHz = motor;
    } else if (!close) {
        profile.harmonicHz = 0;
    }
    for (int band = 0; band < numNoiseBands_; ++band) {
        const float previous = profile.bandPower[band];
        const float observedVariation = close ?
            std::abs(measured[band] - previous) / std::max(previous, measured[band]) : variation[band];
        profile.bandPower[band] = update(previous, measured[band]);
        const float spread = std::min(0.18f, observedVariation);
        profile.variation[band] = update(profile.variation[band], spread);
    }
    for (int k = 0; k < bins_; ++k) {
        const float observed = std::clamp(ambient_[k], 0.65f * smoothed_[k], 1.30f * smoothed_[k]);
        profile.power[k] = std::max(kPowerFloor, update(profile.power[k], observed));
    }
}

void SpectralDenoiserV3::resetPhaseHistory() noexcept {
    previousSpeech_.fill({});
    olderSpeech_.fill({});
}

int SpectralDenoiserV3::updatePeriodicity(const Bins& power, const Bins& recent,
                                           const Bins& stationary, Periodicity& periodic) noexcept {
    // A resolved partial advances by nearly the same phase on adjacent
    // hops. Compare the two phase increments without unwrapping. Weight
    // by amplitude agreement and discount stationary motor lines.
    const int voiceEnd = std::min({hop_, kSpeechBins - 1, static_cast<int>(1600.0f / binHz_)});
    float supportSum = 0.0f;
    float total = 0.0f;
    for (int k = 2; k <= voiceEnd; ++k) {
        const auto p = previousSpeech_[k];
        const auto z = spectrum_[k];
        const auto q = olderSpeech_[k];
        const float forward = z.real() * p.real() + z.imag() * p.imag();
        const float backward = q.real() * p.real() + q.imag() * p.imag();
        const float crossZ = z.imag() * p.real() - z.real() * p.imag();
        const float crossQ = q.imag() * p.real() - q.real() * p.imag();
        const float coherence = 2.0f * (forward * backward - crossZ * crossQ) /
            std::max(kPowerFloor * kPowerFloor, std::norm(p) * (std::norm(q) + power[k]));
        periodic[k] = confidence(coherence, 0.3f, 0.8f) * (1.0f - stationary[k]);
        const float weight = power[k] * weights_.voice[k];
        supportSum += periodic[k] * confidence(recent[k], 1.7f, 4.5f) * weight;
        total += weight;
        olderSpeech_[k] = p;
        previousSpeech_[k] = z;
    }
    const float coherent = supportSum / std::max(kPowerFloor, total);
    voicedSupport_ += (coherent > voicedSupport_ ? 0.65f : 0.075f) * (coherent - voicedSupport_);
    return voiceEnd;
}

void SpectralDenoiserV3::updateMask(const Bins& power, const Bins& tone, const Bins& tonal,
                                    const Bins& stationary, const Bands& attack, float fricative) noexcept {
    // The first syllable can overlap the fan. Feed local excess into
    // the existing foreground prior while its short history builds up.
    const float onsetWeight = onsetTrust_;
    if (onsetWeight > 0.0f) {
        onsetTrust_ *= 1.0f - 0.23f * smoothStep_;
        if (onsetTrust_ < 0.005f) onsetTrust_ = 0.0f;
    }
    const float startup = confidence(static_cast<float>(age_), startupHoldHops_, startupHops_);
    const float settled = confidence(static_cast<float>(age_), startupHops_, fricativeFadeHops_);
    // Only the absence hypothesis approaches twice the requested dB
    // reduction. Interpolate from unity during bootstrap and at bypass.
    const float floor = floorGain_ * (1.0f - settled * (1.0f - floorGain_));
    const float adapt = age_ < startupHoldHops_ ? smoothStep_ : ambientStep_;
    // Measure new peaks above the motor band against the previous hop's
    // residual reference before adapting it. A stable line cannot authorize
    // lifting the bass guard merely because it has high instantaneous power.
    float peaks = 0.0f;
    float strongest = 0.0f;
    const int firstVoice = std::max(2, static_cast<int>(410.0f / binHz_));
    const int lastVoice = std::min(hop_ - 1, static_cast<int>(1950.0f / binHz_));
    for (int k = firstVoice; k <= lastVoice; ++k) {
        if (isPeak(shortPower_[k - 1], shortPower_[k], shortPower_[k + 1])) {
            const float ratio = shortPower_[k] / std::fmax(kPowerFloor, reference_[k]);
            const float fresh = (1.0f - stationary[k]) * confidence(ratio, 2.1f, 5.8f);
            strongest = std::fmax(strongest, fresh);
            peaks += fresh;
        }
    }
    const float voiced = confidence(peaks, 0.06f, 0.73f) * strongest;
    const float compensation = 1.0f + 0.61f * (airflowScale_ - 1.0f);
    Bins target;
    Bins gamma;
    Bins recent;
    const int width = 2 * detailRadius_;
    Groups groupFast, groupSlow, groupNow;
    // A near-empty band above a codec cutoff can have a huge power
    // ratio. Limit its vote on the whole frame, keeping local evidence.
    const float minPower = std::fmax(kPowerFloor, 0.00056f * frameEnergy_);
    float explained = 0.0f;
    float mixture = 0.0f;
    float upper = 0.0f;
    int countUpper = 0;
    float activity = 0.0f;
    float peakRatio = 0.0f;
    float last = 1.0f;
    float lastFast = 1.0f;
    for (int first = 0, g = 0; first < bins_; first += width, ++g) {
        const int end = std::min(bins_, first + width);
        const float count = 1.0f / (end - first);
        float now = 0, fast = 0, slow = 0;
        for (int k = first; k < end; ++k) {
            const float base = noiseFloorAt(k);
            float& mean = ambient_[k];
            mean += adapt * (std::fmin(1.035f * power[k], 3.5f * mean) - mean);
            mean = std::fmin(1.20f * base, std::fmax(mean, (base > noise_[k] ? 0.93f : 0.65f) * base));
            float& ref = reference_[k];
            if (age_ < kSeedHops) ref = smoothed_[k];
            else if (age_ < startupHops_) ref += (power[k] - ref) / (age_ + 1);
            ref = std::fmax(ref, kPowerFloor);
            const float low = 1.0f - confidence(k * binHz_, 294.0f, 437.0f);
            // A large step in the learned floor still needs tracking even
            // during speech. Release only the ambiguous part of the guard.
            const float lift = voiced * (1.0f - confidence(base / ref, 1.8f, 4.0f));
            const float backing = (pitchHold_ || bassHold_) ? 0.0f : low * (1.0f - lift);
            const float expected = std::fmax(ref, backing * 1.10f * base);
            explained += std::fmin(expected, smoothed_[k]);
            mixture += smoothed_[k];
            const float inverse = 1.0f / (expected * compensation);
            gamma[k] = power[k] * inverse;
            recent[k] = shortPower_[k] * inverse;
            if (ref > minPower && k * binHz_ < 12500.0f) peakRatio = std::fmax(peakRatio, recent[k]);
            now += std::fmin(8.0f, gamma[k]);
            fast += std::fmin(6.0f, recent[k]);
            slow += std::fmin(5.0f, smoothed_[k] / (std::fmax(minPower, expected) * compensation));
        }
        now *= count;
        fast *= count;
        slow *= count;
        if (first * binHz_ > 10000.0f && end - first == width) {
            upper += 0.6f * fast + 0.4f * now;
            ++countUpper;
        }
        groupNow[g] = now;
        groupFast[g] = fast;
        groupSlow[g] = slow;
        if (end - first == width && first * binHz_ < 12000.0f) {
            const float lift = std::fmin(0.5f * (slow + last), 0.5f * (fast + lastFast) + 0.04f);
            activity = std::fmax(activity, lift);
            lastFast = fast;
            last = slow;
        }
    }
    Periodicity periodic {};
    const int voiceEnd = updatePeriodicity(power, recent, stationary, periodic);
    const float harmonicSupport = confidence(voicedSupport_, 0.045f, 0.19f) * settled;
    const float noiseShare = explained / std::fmax(mixture, kPowerFloor);
    // A loud fundamental can dominate the residual spectrum. Matching
    // both motor lines independently supports the learned noise floor.
    const float matched = rotorLock_.tracking * confidence(lowRise_, 0.15f, 0.45f);
    const float reliability = std::fmax(confidence(noiseShare, 0.24f, 0.46f), 0.93f * matched) *
        (1.0f - 0.90f * bootstrap_.uncertainty);
    const float residualNoise = confidence(noiseShare, 0.16f, 0.38f);
    const float detailWeight = confidence(noiseShare, 0.49f, 0.81f);
    const float wideHiss = confidence(upper / std::max(1, countUpper), 1.06f, 1.14f);
    float plume = 0, fastPlume = 0, upperPlume = 0;
    for (int g = 2; (g + 1) * width < bins_ && g * width * binHz_ < 7200; ++g) {
        const float spread = std::fmin(groupSlow[g], 0.5f * (groupSlow[g - 1] + groupSlow[g + 1]));
        plume = std::fmax(plume, spread);
        if (g * width * binHz_ >= 1400.0f) upperPlume = std::fmax(upperPlume, spread);
        fastPlume = std::fmax(fastPlume, std::fmin(groupFast[g], 0.5f * (groupFast[g - 1] + groupFast[g + 1])));
    }
    const float diffuse = confidence(plume, 1.19f, 1.40f) * confidence(fastPlume, 1.10f, 1.32f) *
        (1.0f - confidence(airflowScale_, 1.03f, 1.24f));
    // A resolved peak says little about weaker bins in the same band.
    const float compact = confidence(peakRatio, 5.0f, 24.0f);
    float steadyPower = 0.0f;
    float variation = 0.0f;
    for (int g = 1; (g + 1) * width < bins_ && g * width * binHz_ < 6500; ++g) {
        const float excess = std::fmax(0.0f, groupSlow[g] - 1.12f);
        steadyPower += std::fmin(0.60f, excess);
        variation += excess * std::abs(groupFast[g] - groupSlow[g]);
    }
    // Penalize moving spectral peaks more heavily than small fluctuations.
    const float stable = confidence(steadyPower, 0.58f, 1.47f) *
        (1.0f - confidence(variation, 0.75f, 2.7f));

    // Slow diffuse growth across several groups may be a sustained
    // exhalation even when no single band crosses the onset threshold.
    const float protect = confidence(steadyPower, 0.75f, 1.32f) *
        (1.0f - confidence(airflowScale_, 1.05f, 1.20f));
    // Require adjacent groups on two time scales or a strong resolved line.
    const float scene = confidence(activity, 1.33f, 1.55f);
    const float event = confidence(peakRatio, 4.8f, 8.0f);
    // After matching, adjacent bands can rise together before the
    // slow envelope has caught up. Use only the first few hops.
    const float starting = confidence(onsetWeight, 0.80f, 0.96f);
    const float resumeAttack = starting * confidence(fastPlume, 1.15f, 1.65f);

    // Airflow can rise below a running motor without moving its lines.
    // Pool the bottom bins because the lobe straddles DC. Require both
    // an established motor and background support before treating a
    // sustained rise as noise. A low note alone cannot authorize it.
    float lowPower = 0.0f;
    float lowReference = 0.0f;
    for (int k = 0; k < bins_ && k * binHz_ < 135.0f; ++k) {
        lowPower += smoothed_[k];
        lowReference += reference_[k];
    }
    const float lift = confidence(lowPower / std::fmax(lowReference, kPowerFloor), 1.5f, 3.0f);
    lowRise_ += 0.60f * smoothStep_ * (lift - lowRise_);
    // A broadband rise spanning neighboring groups can bury the
    // reference. A single new bass partial cannot supply that evidence.
    const float broadband = confidence(upperPlume, 1.75f, 3.5f);
    const float background = confidence(noiseShare, 0.075f, 0.18f);
    // With a low voice, narrow the wind region to below its fundamental.
    const float lowVoice = rotorLock_.mix * confidence(voicedSupport_, 0.17f, 0.40f);
    const float gust = confidence(lowRise_, 0.15f, 0.45f) * rotorLock_.mix;
    const float airflow = (1.0f - lowVoice) * confidence(lowRise_, 0.10f, 0.41f) * settled *
        (background + (1.0f - background) * broadband) *
        confidence(motorPresence_, 0.10f, 0.40f);

    // Stable diffuse energy can have chance phase agreement. Reduce its
    // influence on the distinction between voiced partials and noise.
    const float harmonicContrast = confidence(voicedSupport_, 0.28f, 0.48f) * (1.0f - 0.30f * stable);
    // Capture frame constants once, outside the mutable per-bin state.
    const float motor = motorPresence_;
    const float open = openStep_;
    const float close = closeStep_;
    const float driftWeight = confidence(airflowScale_, 1.05f, 1.42f);
    const float context = 1.0f - (1.0f - resumeAttack) * settled * (1.0f - scene) * (1.0f - event) * (1.0f - diffuse);
    for (int first = 0, g = 0; first < bins_; first += width, ++g) {
        const int end = std::min(bins_, first + width);
        const float now = groupNow[g];
        const float fast = groupFast[g];
        const float slow = groupSlow[g];
        const float hz = first * binHz_;
        const float broad = (groupSlow[std::max(g - 1, 0)] + slow +
            groupSlow[first + width < bins_ ? g + 1 : g]) * (1.0f / 3.0f);
        const float body = confidence(hz + 0.5f * width * binHz_, 100.0f, 450.0f) *
            (1.0f - confidence(hz, 6000.0f, 11000.0f));
        const float onset = attack[bandIndex_[first]];
        const float hiss = confidence(hz, 7500.0f, 14500.0f) * wideHiss *
            confidence(attack[bands_ - 1], 0.015f, 0.24f);
        // A whisper follows the short envelope. Breath needs sustained
        // spectral change and keeps its support for as long as it lasts.
        float& air = breathPrior_[g];
        float& whisper = whisperPrior_[g];
        const float change = confidence(fast, 1.26f, 1.85f);
        const float core = body * confidence(0.76f * slow + 0.24f * broad, 1.10f, 1.39f) *
            confidence(fast, 0.85f, 1.34f);
        const float spread = diffuse * body * confidence(broad, 1.05f, 1.45f) * confidence(fast, 0.90f, 1.32f);
        const float breath = core + (1.0f - core) * spread;
        air += (breath > air ? smoothStep_ : shortPowerStep_) * (breath - air);
        whisper += (change > whisper ? openStep_ : releaseStep_) * (change - whisper);
        const float returnToBed = confidence(now, 0.75f, 1.50f);
        const float steady = body * confidence(0.50f * slow + 0.50f * broad, 1.075f, 1.285f) *
            (1.0f - confidence(airflowScale_, 1.05f, 1.35f));
        float& hold = persistence_[g];
        hold += (steady > hold ? 0.49f * smoothStep_ : shortPowerStep_) * (steady - hold);
        const float continuous = confidence(hold, 0.22f, 0.55f) * confidence(fast, 0.80f, 1.35f) *
            stable * (1.0f - confidence(plume, 1.65f, 2.90f));
        const float learn = settled * (1.0f - context * confidence(slow, 1.12f, 1.38f)) *
            (1.0f - protect * body * (1.0f - confidence(variation, 1.5f, 4.0f)));
        const float localRise = confidence(fast, 1.16f, 1.64f) *
            confidence(now, 1.09f, 1.96f) * confidence(fast - slow, 0.02f, 0.25f);
        const float attackPrior = localRise * body * confidence(context, 0.31f, 0.95f) *
            (1.0f - 0.85f * confidence(slow, 1.45f, 2.39f));
        const float evidence = (0.61f + 0.39f * returnToBed) * (1.8f * whisper * whisper +
            5.0f * air * air + 1.8f * onset * change + 4.0f * hiss);
        const float reentry = onsetWeight > 0.0f ?
            1.75f * onsetWeight * body * confidence(fast, 1.32f, 2.0f) : 0.0f;
        const float decay = confidence(slow - fast, 0.26f, 0.79f) * (1.0f - confidence(now, 1.6f, 3.5f));
        for (int k = first; k < end; ++k) {
            float& ref = reference_[k];
            ref += learn * ambientStep_ * (std::fmin(6.0f * ref, 1.005f * power[k]) - ref);
            ref = std::fmax(kPowerFloor, std::fmin(ref, 2.2f * ambient_[k]));
        }
        // Outside the voice range the tonal prior is identically zero.
        // Skip only if the combined presence probability must be zero.
        if (context == 0.0f && hz >= 6500.0f && hiss == 0.0f) {
            std::fill(target.begin() + first, target.begin() + end, 1.0f - (1.0f - floor));
            continue;
        }
        const float airLevel = air;
        for (int k = first; k < end; ++k) {
            const float instant = gamma[k];
            const float ratio = recent[k];
            const float peak = confidence(instant, 4.0f, 10.0f);
            const float pitch = weights_.voice[k] * tone[k] *
                (1.0f - motor * (1.0f - confidence(ratio, 1.5f, 4.5f)));
            float& voice = voicePrior_[k];
            voice += (pitch > voice ? open : close) * (pitch - voice);
            const float local = confidence(0.75f * ratio + 0.25f * instant, 2.15f, 5.3f);
            const float transient = peak * confidence(now, 1.65f, 2.9f);
            const float startupEvidence = (1.0f - settled) * confidence(fast, 1.0f, 1.6f) +
                fricative * weights_.fricative[k] + reentry * confidence(ratio, 0.9f, 2.2f);
            const float support = confidence(0.72f * ratio + 0.28f * instant, 0.45f, 1.69f);
            // Local peaks, transient contrast, and voiced persistence
            // contribute evidence to one probability and one SNR.
            const float odds = 1.98f * attackPrior * support + evidence * (0.35f + 0.65f * support) +
                4.0f * local * local + 5.0f * transient + 5.0f * voice + 3.0f * startupEvidence;
            const float prior = voice + (1.0f - voice) * weights_.high[k] * hiss;
            const float presence = odds * odds / (1.0f + odds * odds) *
                (context + (1.0f - context) * prior);
            const float localExcess = std::fmax(0.0f, 0.93f * ratio + 0.07f * instant - 1.51f);
            const float shared = std::fmax(0.0f, 0.6f * fast + 0.4f * slow - 1.15f);
            // Decision-directed prior from the previous mask and recent power.
            const float predicted = gain_[k] * gain_[k] * std::fmin(12.0f, ratio);
            const float priorSnr = 0.59f * localExcess + 0.32f * shared + 0.09f * predicted +
                (0.007f + 0.70f * continuous) * evidence + 3.6f * hiss + (1.2f + 2.6f * tonal[k]) * voice +
                3.0f * startupEvidence + 2.0f * transient;
            const float ambiguity = compact * (1.0f - confidence(priorSnr, 0.24f, 2.10f));
            // Blend the usual Wiener cost with its presence-conditioned
            // value. On a confident onset the unconditional signal power
            // is divided by P before shrinking, without ever dividing by
            // zero. At steady state retain the original noise penalty.
            const float edge = attackPrior * support;
            const float contrast = confidence(0.60f * instant + 0.40f * ratio, 0.9f, 4.2f);
            const float select = (1.0f - continuous) * (1.0f - 0.8f * airLevel) * settled *
                (1.0f - voice) * (1.0f - hiss);
            const float cost = 0.83f + ambiguity * (1.0f - 0.65f * voice);
            const float signal = priorSnr + 1.91f * edge;
            const float conditionalCost = cost * (1.0f - edge * (1.0f - presence));

            const float posteriorGain = presence * (signal / (signal + conditionalCost));
            const float focus = weights_.detail[k] * confidence(priorSnr, 1.4f, 5.0f) * detailWeight;
            const float recovery = 1.0f + (0.44f + 0.25f * focus +
                0.17f * airLevel * (1.0f - compact) + 1.72f * continuous) * settled *
                (1.0f - confidence(priorSnr, 4.5f, 42.0f));
            const float rumble = weights_.rumble[k] *
                (1.0f - confidence(ratio, 2.0f, 6.0f));
            const float drift = driftWeight * weights_.drift[k];

            // Give resolved peaks more weight than their weak neighbors.
            // The breath and voice priors exempt supported diffuse energy.
            const float emphasis = 0.10f * contrast * settled *
                (1.0f - confidence(priorSnr, 3.0f, 14.0f)) * weights_.mid[k];
            const float retain = std::fmin(1.28f + 0.18f * focus + 0.18f * continuous, posteriorGain * recovery) *
                (1.0f - 0.70f * select * (1.0f - contrast) + emphasis) *
                (1.0f - 0.85f * settled * rumble) *
                (1.0f - 0.97f * decay) * (1.0f - 0.72f * drift);
            target[k] = 1.0f - startup * (1.0f - floor) * (1.0f - retain);
        }
    }
    const float inertia = 0.83f * harmonicContrast * settled * reliability * (1.0f - onsetWeight);
    for (int k = 0; k < bins_; ++k) {
        const float nearby = (target[std::max(0, k - 1)] + 2 * target[k] +
                              target[std::min(bins_ - 1, k + 1)]) * 0.25f;
        const float foreground = 0.23f * target[k] + 0.77f * nearby;
        // Reduce reliance on the mask when no stable bed has been seen.
        float mask = 1.0f + reliability * (foreground - 1.0f);
        float resolved = 0.0f;
        if (k >= 2 && k <= voiceEnd && harmonicSupport > 0.0f) {
            // Use the fraction of local power unexplained by noise in
            // place of the neighborhood estimate for resolved partials.
            // Sustained diffuse energy has no such harmonic structure.
            const float unvoiced = confidence(persistence_[k / width], 0.08f, 0.39f) *
                (1.0f - confidence(voicedSupport_, 0.19f, 0.44f));
            resolved = 0.98f * (1.0f - unvoiced) * harmonicSupport * weights_.voice[k] * reliability *
                (1.0f - confidence(k * binHz_, 430.0f, 930.0f)) * context;
            const float observed = 0.32f * recent[k] + 0.68f * gamma[k];
            constexpr float noiseBias = 0.65f;
            constexpr float regularizer = 0.75f;
            const float unexplained = 1.0f - (noiseBias + regularizer) /
                (std::fmax(observed, noiseBias) + regularizer);
            const float detail = (1.04f + (0.11f + 0.095f * harmonicContrast) * periodic[k]) * unexplained;
            mask += resolved * (floor + (1.0f - floor) * detail - mask);
        }
        // These detectors observe overlapping noise. A bin receives
        // one attenuation toward the floor, even if all detectors agree.
        float rejection = stationary[k];
        if (k * binHz_ < 465.0f) {
            const float bass = (1.0f - confidence(k * binHz_, 105.0f, 270.0f)) *
                (1.0f - voicePrior_[k]) * (1.0f - confidence(recent[k], 2.2f, 7.0f));
            const float airSupport = confidence(persistence_[k / width], 0.24f, 0.82f) * stable;
            const float rotor = (1.0f - 0.8f * airSupport) * motorPresence_ *
                (1.0f - confidence(k * binHz_, 160.0f, 465.0f)) *
                (1.0f - confidence(voicePrior_[k], 0.58f, 1.0f)) *
                (1.0f - confidence(recent[k], 4.0f, 12.0f));
            const float lowRisk = std::fmax(0.06f * bass * residualNoise, 0.90f * rotor) * settled;
            const float wind = airflow * (1.0f - confidence(k * binHz_, 105.0f, 185.0f)) *
                (1.0f - voicePrior_[k]);
            const float subBass = gust * (1.0f - confidence(k * binHz_, 48.0f, 108.0f));
            rejection = std::max({rejection, (1.0f - resolved) * lowRisk, wind, subBass});
        }
        const float desired = mask - rejection * (mask - floor);
        // Slow closing within the voice band instead of applying a
        // second gain to compensate for a lost onset.
        float closing = 0.80f;
        if (resumeAttack > 0.0f) {
            closing -= 0.78f * resumeAttack * weights_.voice[k] * confidence(gamma[k], 0.0f, 0.75f);
        }
        float speed = std::fmin(1.0f, std::fmax(closing, desired));
        if (inertia > 0.0f) {
            // A vowel should not reopen the gaps between its partials.
            // Respect a local rise and release quickly on a falling edge.
            const float rise = confidence(recent[k], 1.65f, 5.0f);
            const float gap = 1.0f - std::fmax(voicePrior_[k], rise);
            speed *= 1.0f - inertia * gap * (desired > gain_[k] ? 1.0f : 0.10f);
        }
        gain_[k] += speed * (desired - gain_[k]);
    }
}

// Pack the even and odd samples as the real and imaginary parts of a
// half-length complex transform, then recover the non-negative frequencies.
void SpectralDenoiserV3::analyze() noexcept {
    for (int i = 0; i < hop_; ++i) {
        const int even = 2 * i;
        const int odd = even + 1;
        fftWork_[bitReverse_[i]] = {
            residualInput_[even] * window_[std::min(even, frame_ - even)],
            residualInput_[odd] * window_[std::min(odd, frame_ - odd)]};
    }
    fft(false);
    const auto first = fftWork_[0];
    spectrum_[0] = first.real() + first.imag();
    spectrum_[hop_] = first.real() - first.imag();
    for (int k = 1; k < hop_; ++k) {
        const Complex other = std::conj(fftWork_[hop_ - k]);
        const Complex sum = fftWork_[k] + other;
        const Complex diff = fftWork_[k] - other;
        const Complex phase = twiddle_[hop_ + k];
        const float real = phase.real() * diff.real() - phase.imag() * diff.imag();
        const float imag = phase.real() * diff.imag() + phase.imag() * diff.real();
        spectrum_[k] = {0.5f * (sum.real() + imag), 0.5f * (sum.imag() - real)};
    }
}

void SpectralDenoiserV3::synthesize() noexcept {
    const float dc = spectrum_[0].real();
    const float nyquist = spectrum_[hop_].real();
    fftWork_[0] = {0.5f * (dc + nyquist), 0.5f * (dc - nyquist)};
    for (int k = 1; k < hop_; ++k) {
        const Complex other = std::conj(spectrum_[hop_ - k]);
        const Complex sum = spectrum_[k] + other;
        const Complex diff = spectrum_[k] - other;
        const Complex phase = twiddle_[hop_ + k];
        const float real = phase.real() * diff.real() + phase.imag() * diff.imag();
        const float imag = phase.real() * diff.imag() - phase.imag() * diff.real();
        fftWork_[bitReverse_[k]] = {0.5f * (sum.real() - imag), 0.5f * (sum.imag() + real)};
    }
    fft(true);

    const float scale = 1.0f / hop_;
    for (int i = 0; i < hop_ / 2; ++i) {
        const auto front = fftWork_[i] * scale;
        const auto back = fftWork_[i + hop_ / 2] * scale;
        const int even = 2 * i;
        const int odd = even + 1;
        ready_[even] = accum_[even] + front.real() * window_[even];
        ready_[odd] = accum_[odd] + front.imag() * window_[odd];
        accum_[even] = back.real() * window_[hop_ - even];
        accum_[odd] = back.imag() * window_[hop_ - odd];
    }
}

void SpectralDenoiserV3::fft(bool inverse) noexcept {
    const auto stage = [&](int half) {
        for (int k = 0; k < hop_; k += 2 * half) {
            auto* even = fftWork_.data() + k;
            if (inverse) butterflies<true>(even, even + half, twiddle_.data() + half, half);
            else butterflies<false>(even, even + half, twiddle_.data() + half, half);
        }
    };
    stage(1);
    stage(2);
    stage(4);
    stage(8);
    for (int half = 16; half < hop_; half *= 2) stage(half);
}
