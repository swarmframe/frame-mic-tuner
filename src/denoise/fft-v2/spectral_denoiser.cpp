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
constexpr float kLowBedOutputPower = 1.585e-9f;  // -88 dBFS RMS
constexpr float kDeepestMaskGain = 0.01f;        // 40 dB
constexpr float kConfirmedLowBed = 0.58f;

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
    // Each lag draws from one of two interleaved streams. Sum each
    // stream once so a lag only needs to compute its cross-correlation.
    std::array<double, Size + 2> power{};
    for (std::size_t i = 0; i < Size; ++i) power[i + 2] = power[i] + signal[i] * signal[i];
    const float presentPower = static_cast<float>(power[Size] - power[first]);
    std::array<float, Size / 4 + 1> correlations {};
    const auto saveCorrelation = [&](int lag, float cross) {
        const float delayedPower = static_cast<float>(power[Size - lag] - power[first - lag]);
        correlations[lag] = cross / std::sqrt(std::max(presentPower * delayedPower, kPowerFloor * kPowerFloor));
    };
    int lag = minLag;
    // Accumulate adjacent lags together so SIMD can work across lags
    // without reordering any one lag's sum.
    for (; lag + 3 <= maxLag; lag += 4) {
        std::array<float, 4> cross{};
        for (int i = first; i < static_cast<int>(Size); i += 2) {
            for (int offset = 0; offset < 4; ++offset) cross[offset] += signal[i] * signal[i - lag - offset];
        }
        for (int offset = 0; offset < 4; ++offset) saveCorrelation(lag + offset, cross[offset]);
    }
    for (; lag <= maxLag; ++lag) {
        float cross = 0;
        for (int i = first; i < static_cast<int>(Size); i += 2) cross += signal[i] * signal[i - lag];
        saveCorrelation(lag, cross);
    }
    return correlations;
}

using Complex = std::complex<float>;

float inPhase(Complex signal, Complex reference) noexcept {
    return signal.real() * reference.real() + signal.imag() * reference.imag();
}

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

SpectralDenoiserV2::SpectralDenoiserV2(unsigned long sampleRate) noexcept
    : frame_(frameForRate(boundedRate(sampleRate))), hop_(frame_ / 2), bins_(hop_ + 1),
      bands_(std::clamp(bins_ / 48, 2, kMaxBands)) {
    sampleRate = boundedRate(sampleRate);
    const double time = static_cast<double>(hop_) / sampleRate;
    binHz_ = static_cast<float>(sampleRate) / frame_;
    const auto firstBinAt = [this](float hz) {
        const int bin = std::min(bins_, static_cast<int>(hz / binHz_));
        return bin + (bin < bins_ && bin * binHz_ < hz);
    };
    pitchProtectionBin_ = firstBinAt(kPitchProtectionHz);
    bassProtectionBin_ = firstBinAt(kBassProtectionHz);
    lowBedFirstBin_ = std::max(2, firstBinAt(85.0f));
    lowBedEndBin_ = std::min(kCoherentBins, firstBinAt(530.0f));
    lowBedFeedbackEndBin_ = std::min(kCoherentBins, firstBinAt(1250.0f));
    // Convert mean-square PCM to positive-frequency power for the analysis window.
    lowBedTargetPower_ = kLowBedOutputPower * (0.25f * frame_ * frame_);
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
    foregroundMemoryHops_ = static_cast<int>(std::round(40.0 / time));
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
    lowBedLearnStep_ = step(time, 0.32);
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
    for (int k = 0; k < bins_; ++k) {
        bandIndex_[k] = k * bands_ / bins_;
        const float hz = k * binHz_;
        const float air = confidence(hz, 5000.0f, 9500.0f);
        const auto inverseWidth = [this, k](int radius) {
            return 1.0f / (std::min(bins_, k + radius + 1) - std::max(0, k - radius));
        };
        maskWeights_[k] = {air, confidence(hz, 100.0f, 250.0f) * (1.0f - air),
                           confidence(hz, 90.0f, 170.0f), 1.0f - confidence(hz, 145.0f, 260.0f),
                           1.0f - confidence(hz, 35.0f, 115.0f),
                           inverseWidth(detailRadius_), inverseWidth(3 * detailRadius_)};
    }
    bitReverse_[0] = 0;
    for (int i = 1; i < hop_; ++i) {
        bitReverse_[i] = (bitReverse_[i / 2] / 2) + (i % 2) * (hop_ / 2);
    }
    reset();
}

void SpectralDenoiserV2::reset() noexcept {
    input_.fill(0);
    accum_.fill(0);
    ready_.fill(0);
    popCenter_ = 0;
    popVoice_ = popPresence_ = 0;
    silent_ = 0;
    coldAfterSilence_ = false;
    muteResumeHops_ = 0;
    muteProfileKnown_ = false;
    position_ = 0;
    pitchSignal_.fill(0.0f);
    bassPitchSignal_.fill(0.0f);
    pitchSum_ = pitchLow_ = pitchHigh_ = pitchBias_ = bassDc_ = 0.0f;
    bassFilterDelay1_ = bassFilterDelay2_ = 0.0f;
    pitchCount_ = pitchPosition_ = bassPosition_ = 0;
    resetMainsHum();
    unvoicedBands_.fill({});
    lowBedProfile_.fill(0.0f);
    lowBedEvidence_ = lowBedResidual_ = 0.0f;
    lowBedCorrection_ = 1.0f;
    resetNoiseEstimator();
}

void SpectralDenoiserV2::resetMainsHum() noexcept {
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

void SpectralDenoiserV2::resetNoiseEstimator() noexcept {
    std::fill_n(gain_.begin(), bins_, 1.0f);
    std::fill_n(linePersistence_.begin(), bins_, 0.0f);
    std::fill_n(localFloor_.begin(), bins_, 0.0f);
    coherentBins_.fill({});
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
    for (auto& band : unvoicedBands_) {
        band.hold = band.age = 0;
        band.clearEpisode();
        band.noise = {};
    }
    pitchHold_ = bassHold_ = 0;
    pitchCheckCountdown_ = 0;
    subBassPersistence_ = 0;
    subBassLevel_ = 0;
    rumbleBedPersistence_ = 0;
    rumbleTone_ = {};
    motorLine_ = {};
    stationaryPitchHz_ = 0;
    motorPresence_ = 0;
    airflowScale_ = 1;
    motorDrift_ = 0;
    stationaryPitchBlocks_ = 0;
    confirmedStationaryPitchHz_ = 0;
    stationaryPitchMemoryBlocks_ = 0;
    frameEnergy_ = 0.0f;
    lowBedDominant_ = false;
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

void SpectralDenoiserV2::LevelProfile::tick() noexcept {
    if (remaining > 0 && --remaining == 0) *this = {};
}

void SpectralDenoiserV2::LevelProfile::observe(float peak, float riseShape, int lifetime) noexcept {
    if (observations != 0 && resembles(peak, riseShape)) {
        lift += 0.25f * (peak - lift);
        rise += 0.25f * (riseShape - rise);
        observations = std::min(4, observations + 1);
    } else {
        if (observations >= 2) {
            --observations;
            return;
        }
        lift = peak;
        rise = riseShape;
        observations = 1;
    }
    remaining = lifetime;
}

bool SpectralDenoiserV2::LevelProfile::resembles(float peak, float riseShape) const noexcept {
    return peak >= 0.5f * lift && peak <= 2.0f * lift && std::abs(riseShape - rise) <= 0.24f;
}

void SpectralDenoiserV2::BandActivity::clearEpisode() noexcept {
    duration = quietHops = 0;
    startFloor = earlyLift = peakLift = 0;
    voiced = noiseChange = localNoiseConfirmed = false;
}

float SpectralDenoiserV2::BandActivity::riseShape() const noexcept {
    return peakLift > 0 ? earlyLift / peakLift : 0.0f;
}

void SpectralDenoiserV2::trackUpperBandEpisode(
        BandActivity& activity, double level, double background, float lift) noexcept {
    activity.voice.tick();
    activity.breath.tick();
    activity.noise.tick();
    if (activity.duration == 0) {
        if (lift < 1.65f) return;
        activity.startFloor = static_cast<float>(background);
    }
    // A floor update must not count as the end of the episode.
    // Measure its return against the level before the rise.
    const float episodeLift = static_cast<float>(level / activity.startFloor);
    activity.peakLift = std::max(activity.peakLift, episodeLift);
    const int longest = 2 * unvoicedMaxHops_;
    activity.duration = std::min(longest + 1, activity.duration + 1);
    if (activity.duration <= blockHops_) activity.earlyLift = activity.peakLift;
    activity.noiseChange |= motorDrift_ > 0.07f || fastBroadbandRise_;
    if (activity.duration == longest && activity.localNoiseConfirmed &&
        !activity.voiced && episodeLift >= 0.66f * activity.peakLift) {
        // Count each sustained plateau once. A recurring plateau can
        // corroborate a future rise before the short minima have settled.
        activity.noise.observe(std::min(64.0f, activity.peakLift), activity.riseShape(), foregroundMemoryHops_);
    }
    // Count a return to the old floor only after a short gap. A brief
    // dip inside one syllable must not add another training sample.
    activity.quietHops = episodeLift < 1.25f ? activity.quietHops + 1 : 0;
    if (activity.quietHops < unvoicedHoldHops_) return;
    const float rise = activity.riseShape();
    if (activity.duration - activity.quietHops >= 2 * blockHops_ && activity.duration < longest &&
        !activity.noiseChange && (activity.voiced || rise <= 0.65f)) {
        auto& profile = activity.voiced ? activity.voice : activity.breath;
        profile.observe(std::min(64.0f, activity.peakLift), rise, foregroundMemoryHops_);
    }
    activity.clearEpisode();
}

SpectralDenoiserV2::BandFlags SpectralDenoiserV2::protectUnvoicedBands(
        const std::array<double, kMaxBins>& prefix) noexcept {
    BandFlags protectedBands {};
    if (age_ < startupHops_) return protectedBands;
    const int protectedBins = protectedPitchBins();
    for (int band = 0; band < numNoiseBands_; ++band) {
        const int first = noiseBandEdges_[band];
        const int end = noiseBandEdges_[band + 1];
        // Low bands already have periodic foreground protection and are
        // where the existing fast tracking helps with fan rumble.
        if (first * binHz_ < 1500.0f) continue;
        double background = 0.0;
        const int firstUnprotected = std::clamp(protectedBins, first, end);
        for (int k = first; k < firstUnprotected; ++k) background += noise_[k];
        for (int k = firstUnprotected; k < end; ++k) background += std::max(noise_[k], localFloor_[k]);
        const double level = prefix[end - 1] - prefix[first - 1];
        const float lift = static_cast<float>(level / background);
        auto& foreground = unvoicedBands_[band];
        if (first * binHz_ >= kPitchProtectionHz - 0.5f * binHz_) {
            trackUpperBandEpisode(foreground, level, background, lift);
        }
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
    BandFlags returningNoise {};
    for (int band = 0; band < numNoiseBands_; ++band) {
        const int first = noiseBandEdges_[band];
        const int end = noiseBandEdges_[band + 1];
        float support = 0;
        for (int k = first; k < end; ++k) {
            if (localFloor_[k] > noise_[k]) {
                localFloor_[k] = std::min(localFloor_[k], 1.60f * smoothed_[k]);
                checkPitch |= k < pitchProtectionBin_;
                checkBass |= k < bassProtectionBin_;
            } else {
                localFloor_[k] = 0.0f;
            }
            support += (1.0f - tone[k]) *
                confidence(smoothed_[k] / std::max(noise_[k], localFloor_[k]), 1.65f, 2.4f);
        }
        int& hops = localRiseHops_[band];
        const auto& foreground = unvoicedBands_[band];
        if (foreground.noise.observations >= 2 && foreground.duration >= 2 * blockHops_ && !foreground.voiced) {
            const float lift = std::min(64.0f, foreground.peakLift);
            const float rise = foreground.riseShape();
            returningNoise[band] = lift >= 0.82f * foreground.noise.lift && foreground.noise.resembles(lift, rise) &&
                !(foreground.breath.observations >= 2 && foreground.breath.resembles(lift, rise));
        }
        if (protectedBands[band] && !returningNoise[band]) {
            hops = 0;
        } else if (support >= 0.58f * (end - first)) {
            hops = std::min(localStepHops_, hops + 1);
            if (returningNoise[band] && hops >= blockHops_) hops = localStepHops_;
        } else {
            hops = std::max(0, hops - 2);
        }
        if (hops >= localStepHops_ / 2) {
            checkPitch |= first < pitchProtectionBin_;
            checkBass |= first < bassProtectionBin_;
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
    float lowLift = 0;
    bool measuredLowLift = false;
    bool checkedHighPitch = false;
    bool highPitch = false;
    for (int band = 0; band < numNoiseBands_; ++band) {
        if (localRiseHops_[band] != localStepHops_) continue;
        localRiseHops_[band] = 0;
        const int first = noiseBandEdges_[band];
        if (first * binHz_ >= kPitchProtectionHz - 0.5f * binHz_) {
            auto& foreground = unvoicedBands_[band];
            if (!measuredLowLift) {
                double lowPower = 0;
                double lowFloor = 0;
                for (int k = 1; k < noiseBandEdges_[1]; ++k) {
                    lowPower += smoothed_[k];
                    lowFloor += noise_[k];
                }
                lowLift = lowFloor > 0 ? static_cast<float>(lowPower / lowFloor) : 0.0f;
                measuredLowLift = true;
            }
            const bool candidate = foreground.duration >= 2 * blockHops_ && !foreground.noiseChange;
            if (candidate && !checkedHighPitch && lowLift >= 4.0f && lowLift <= 128.0f && motorPresence_ < 0.30f) {
                // The low-band rise detector may not run for quiet speech.
                // Share this pitch check between upper bands proposing an update.
                highPitch = pitchHold_ != 0 || hasVoicedPitch(power);
                checkedHighPitch = true;
            }
            // A falling vowel can lose its pitch cue before its upper bands
            // fade. Keep the earlier evidence while the episode is active.
            foreground.voiced |= candidate && highPitch;
            const auto& profile = foreground.voiced ? foreground.voice : foreground.breath;
            const float peak = std::min(64.0f, foreground.peakLift);
            const float rise = foreground.riseShape();
            const bool familiar = profile.observations >= 2 && profile.resembles(peak, rise) &&
                (foreground.voiced ? lowLift >= 2.0f : rise <= 0.65f);
            // Keep the established floor while checking an ambiguous rise.
            // Repeated foreground can extend that hold, but a persistent
            // change must eventually reach the noise estimator.
            if (pitchHold_ != 0 && lowLift > 48.0f) continue;
            if (candidate &&
                ((foreground.voiced && lowLift >= 12.0f && foreground.duration < 2 * unvoicedMaxHops_) ||
                 (familiar && foreground.duration < 2 * unvoicedMaxHops_) ||
                 (foreground.voiced && foreground.duration < 2 * localStepHops_))) {
                continue;
            }
            foreground.localNoiseConfirmed = true;
        }
        const int previous = (block_ + kHistory - 1) % kHistory;
        for (int k = first; k < noiseBandEdges_[band + 1]; ++k) {
            // Keep this newer floor separate from the minimum history. If
            // periodic foreground appears, its protection takes precedence.
            // At an early return, a minimum block can still contain the
            // quieter background. Require current support in both envelopes.
            const float recent = returningNoise[band] ? std::min(smoothed_[k], shortPower_[k]) :
                std::min(history_[block_][k], history_[previous][k]);
            const float floor = std::max(noise_[k], localFloor_[k]);
            localFloor_[k] = floor + (1.0f - tone[k]) * std::max(0.0f, recent * 1.40f - floor);
        }
    }
}

int SpectralDenoiserV2::protectedPitchBins() const noexcept {
    return pitchHold_ != 0 ? pitchProtectionBin_ : (bassHold_ != 0 ? bassProtectionBin_ : 0);
}

float SpectralDenoiserV2::noiseFloorAt(int bin, int protectedBins) const noexcept {
    return bin < protectedBins ? noise_[bin] : std::max(noise_[bin], localFloor_[bin]);
}

float SpectralDenoiserV2::suppressStationarySubBass(Bins& stationary) noexcept {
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
    return lowPower / average;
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

double SpectralDenoiserV2::HumLine::filter(float input, double feed, double decay) noexcept {
    const double output = feed * input + delay1;
    delay1 = feedback * output + delay2;
    delay2 = -feed * input - decay * output;
    return output;
}

void SpectralDenoiserV2::trackRumbleTone() noexcept {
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
    for (int i = 0; i < kRumbleFrequencies; ++i) {
        const float feedback = rumbleFeedback_[i];
        float previous = 0;
        float earlier = 0;
        for (float sample : signal) {
            const float current = sample + feedback * previous - earlier;
            earlier = previous;
            previous = current;
        }
        power[i] = earlier * earlier + previous * previous - feedback * earlier * previous;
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

void SpectralDenoiserV2::subtractResonance(const float* residue, float target, float& applied) noexcept {
    float power = 0;
    float cross = 0;
    for (int i = 0; i < hop_; ++i) {
        power += residue[i] * residue[i];
        cross += ready_[i] * residue[i];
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
        ready_[i] -= residue[i] * (applied + fade * (target - applied));
    }
    for (int i = transientSamples_; i < hop_; ++i) ready_[i] -= residue[i] * target;
    applied = target;
}

void SpectralDenoiserV2::removeRumbleTone() noexcept {
    auto& tone = rumbleTone_;
    if (!tone.active && tone.gain < 1e-5f) {
        tone.line.delay1 = tone.line.delay2 = 0;
        tone.gain = tone.applied = 0;
        return;
    }

    std::array<float, kMaxFrame / 2> residue;
    float energy = 0;
    for (int i = 0; i < hop_; ++i) {
        const float x = ready_[i];
        residue[i] = static_cast<float>(tone.line.filter(x, humFeed_, humDecay_));
        energy += x * x;
    }
    if (energy < 1e-20f) {
        tone.line.delay1 = tone.line.delay2 = 0;
        tone.applied = 0;
        return;
    }
    tone.gain += tone.active ? closeStep_ * (1.0f - tone.gain) : -openStep_ * tone.gain;
    subtractResonance(residue.data(), tone.gain * (1.0f - floorGain_), tone.applied);
}

void SpectralDenoiserV2::removeMotorLine() noexcept {
    auto& motor = motorLine_;
    if (motor.remaining == 0 && motor.gain == 0.0f) return;
    if (motor.remaining == 0 && motor.gain < 1e-5f) {
        motor = {};
        return;
    }
    if (floorGain_ == 1.0f) {
        motor.line.delay1 = motor.line.delay2 = 0;
        motor.gain = motor.applied = 0;
        return;
    }
    // Continue suppressing the narrow line after a vowel hides it from the
    // FFT estimator. Limit the subtraction to the learned motor level.
    const float reference = motor.power * frame_;
    const float overlap = motor.remaining > 0 ? confidence(frameEnergy_, 3.0f * reference, 10.0f * reference) : 0.0f;
    motor.gain += (overlap > motor.gain ? openStep_ : closeStep_) * (overlap - motor.gain);
    std::array<float, kMaxFrame / 2> residue;
    float power = 0;
    for (int i = 0; i < hop_; ++i) {
        const float sample = static_cast<float>(motor.line.filter(ready_[i], humFeed_, humDecay_));
        residue[i] = sample;
        power += sample * sample;
    }
    if (motor.gain == 0.0f && motor.applied == 0.0f) return;
    const float limit = std::sqrt(std::min(1.0f, reference / std::max(power, kPowerFloor)));
    subtractResonance(residue.data(), limit * motor.gain * (1.0f - floorGain_), motor.applied);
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
    auto& fundamental50 = hum_[0].lines[0];
    auto& fundamental60 = hum_[1].lines[0];
    float power50 = 0;
    float power60 = 0;
    // Interleave the two independent fundamental resonators. Each can
    // advance while the other waits for its previous sample.
    for (int i = 0; i < hop_; ++i) {
        const double y50 = fundamental50.filter(ready_[i], humFeed_, humDecay_);
        const double y60 = fundamental60.filter(ready_[i], humFeed_, humDecay_);
        residue[0][i] = static_cast<float>(y50);
        residue[1][i] = static_cast<float>(y60);
        power50 += static_cast<float>(y50 * y50);
        power60 += static_cast<float>(y60 * y60);
    }
    fundamental50.power += humPowerStep_ * (power50 - fundamental50.power);
    fundamental60.power += humPowerStep_ * (power60 - fundamental60.power);
    for (std::size_t family = 0; family < hum_.size(); ++family) {
        auto& state = hum_[family];
        for (std::size_t index = 1; index < state.lines.size(); ++index) {
            auto& line = state.lines[index];
            // Most input has no mains fundamental. Avoid running the
            // higher resonators until there is a potential line to follow.
            if (state.evidence == 0 && state.gain == 0 && state.lines[0].power < 0.08f * humReference_) {
                line.delay1 = line.delay2 = 0;
                line.power = 0;
                continue;
            }
            float power = 0;
            for (int i = 0; i < hop_; ++i) {
                const double y = line.filter(ready_[i], humFeed_, humDecay_);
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
        subtractResonance(residue[family].data(), std::min(1.0f - floorGain_, state.gain), state.applied);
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

void SpectralDenoiserV2::reduceCoherentNoise(bool transient) noexcept {
    // Track phase advances in the motor band. A stable frequency is coherent
    // even when it sits between bins and its energy moves across the lobes.
    const int last = std::min({hop_ - 1, kCoherentBins - 1, static_cast<int>(3400.0f / binHz_)});
    const int previous = (coherentPosition_ + coherentDelay_ - 1) % coherentDelay_;
    const bool recentValid = coherentFrameValid_[previous];
    const bool delayedValid = coherentFrameValid_[coherentPosition_];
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
    int motorBin = 0;
    const float framePower = frame_ * frameEnergy_;
    float motorPower = std::max(0.003f, 0.08f * framePower);
    const bool accelerating = airflowScale_ > 1.2f;
    const float minAgreement = accelerating ? 0.45f : 0.90f;
    for (int k = 2; k <= last; ++k) {
        auto& bin = coherentBins_[k];
        const auto observed = spectrum_[k];
        bin.history[coherentPosition_] = observed;
        // Adjacent, overlapping windows alone can see coherent energy
        // in shaped noise or a gliding vowel. Confirm the phase across
        // nonoverlapping windows before predicting it as motor noise.
        const bool established = bin.power > kPowerFloor &&
            std::norm(bin.averageAdvance) > 0.84f * 0.84f * bin.power * bin.power &&
            std::norm(bin.longAdvance) > 0.76f * 0.76f * bin.longPower * bin.longPower;
        // The input and the FFT are bounded, so the cross-power magnitude
        // can use the squared norm without an overflow-safe hypot.
        const float phaseMagnitude = std::sqrt(std::norm(bin.advance));
        // Once learned, allow a gradual RPM change. Its lobe can cross an
        // FFT boundary, so a neighboring bin may corroborate the new phase.
        float tracking = 0.0f;
        if (phaseMagnitude > 0.86f * std::max(kPowerFloor, bin.recentPower)) {
            for (int j = std::max(2, k - 1); j <= std::min(last, k + 1); ++j) {
                const auto& reference = coherentBins_[j];
                if (reference.evidence < 0.80f) continue;
                const auto phase = j == k ? reference.averageAdvance : reference.advance;
                const float agreement = inPhase(bin.advance, phase);
                if (agreement > (j == k ? minAgreement : 0.975f) * phaseMagnitude * std::sqrt(std::norm(phase))) {
                    tracking = std::max(tracking, reference.evidence);
                }
            }
        }

        const auto advance = bin.advance / std::max(phaseMagnitude, kPowerFloor);
        // A long predictor trails a changing blade frequency. Crossfade to
        // a one-hop prediction only when the airflow also rises. Keep the
        // slower predictor at voice fundamentals and on large innovations.
        auto predicted = bin.estimate * advance;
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
        const float learned = confidence(evidence[k], 0.65f, 1.0f);
        const float hz = k * binHz_;
        if (hz < 850.0f && bin.power > 0.012f * framePower) {
            strongest = std::max(strongest, learned);
            if (tracking > 0.0f && phaseMagnitude > 0.9f * bin.recentPower) {
                const float alignment = inPhase(advance, bin.averageAdvance);
                const float cosine = alignment / std::max(kPowerFloor, std::sqrt(std::norm(bin.averageAdvance)));
                drift = std::max(drift, learned * confidence(1.0f - cosine, 0.012f, 0.075f));
            }
        }
        if (!transient && !accelerating && hz >= 135.0f && hz <= 520.0f && learned > 0.85f &&
            bin.power > motorPower && std::norm(bin.longAdvance) > 0.78f * bin.longPower * bin.longPower) {
            motorBin = k;
            motorPower = bin.power;
        }
        if (learned == 0.0f) continue;
        // Bound subtraction by what is present in this window so a stopped
        // fan cannot leave an audible prediction behind.
        const float projection = inPhase(observed, predicted);
        const float supported = std::clamp(projection / std::max(std::norm(predicted), kPowerFloor), 0.0f, 1.0f);
        spectrum_[k] -= predicted * (supported * learned * (1.0f - floorGain_));
    }
    for (int k = 2; k <= last; ++k) coherentBins_[k].evidence = evidence[k];
    coherentFrameValid_[coherentPosition_] = !transient;
    coherentPosition_ = (coherentPosition_ + 1) % coherentDelay_;

    auto& motor = motorLine_;
    if (motorBin != 0) {
        const auto phase = coherentBins_[motorBin].averageAdvance;
        const float offset = static_cast<float>(std::arg(motorBin % 2 == 0 ? phase : -phase) / kPi);
        const float hz = binHz_ * (motorBin + offset);
        if (hz >= 145.0f && (motor.remaining == 0 || std::abs(hz - motor.frequency) <= 3.0f)) {
            // Tight frequency agreement keeps the notch anchored during speech.
            const float power = 3.5f * motorPower / (frame_ * frame_);
            if (motor.remaining == 0) {
                motor = {};
                motor.frequency = hz;
                motor.power = power;
            } else {
                motor.frequency += 0.08f * (hz - motor.frequency);
                motor.power += 0.08f * (power - motor.power);
            }
            motor.line.feedback = (1.0 + humDecay_) * std::cos(2 * kPi * motor.frequency / (binHz_ * frame_));
            motor.remaining = 30 * blockHops_;
        }
    }
    if (motor.remaining > 0) --motor.remaining;
    motorDrift_ += (drift > motorDrift_ ? closeStep_ : humPowerStep_) * (drift - motorDrift_);
    motorPresence_ += closeStep_ * (strongest - motorPresence_);
}

void SpectralDenoiserV2::removeWhine() noexcept {
    // Track one dominant high line instead of keeping phase histories
    // for every bin up to Nyquist. Hysteresis keeps the same reference
    // as a slowly drifting peak crosses a bin boundary.
    constexpr int radius = 4;
    const int first = std::max(radius + 1, static_cast<int>(3400.0f / binHz_) + 1);
    const int end = std::min(hop_ - radius, static_cast<int>(12500.0f / binHz_));
    if (first >= end) return;
    auto& w = whine_;
    const float framePower = frame_ * frameEnergy_;
    if (!w.bin || smoothed_[w.bin] < 0.002f * framePower) {
        w = {};
        const auto peak = std::max_element(smoothed_.begin() + first, smoothed_.begin() + end);
        if (*peak < std::max(kPowerFloor, 0.004f * framePower)) return;
        w.bin = static_cast<int>(peak - smoothed_.begin());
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

    // A learned tone can bias the noise floor around a fricative. Only
    // restore detail if the surrounding band rises independently of it.
    const int span = static_cast<int>(3000.0f / binHz_);
    const int left = std::max(1, k - span);
    const int right = std::min(hop_ - 1, k + span);
    float activity = 0;
    for (int j = left; j <= right; ++j) {
        if (std::abs(j - k) > radius) activity += std::min(5.0f, shortPower_[j] / ambient_[j]);
    }
    const int count = right - left - 2 * radius;
    const float detail = strength * confidence(activity / count, 1.16f, 1.45f);
    if (detail > 0) {
        for (int j = left; j <= right; ++j) {
            gain_[j] += detail * (1.0f - gain_[j]);
        }
    }
}

void SpectralDenoiserV2::applyTransientGains() noexcept {
    if (age_ < startupHops_) return;
    const int protectedBins = protectedPitchBins();
    Bins powers;
    for (int k = 0; k < bins_; ++k) powers[k] = std::norm(spectrum_[k]);
    for (int k = 0; k < bins_; ++k) {
        const int left = std::max(0, k - 1);
        const int right = std::min(bins_ - 1, k + 1);
        const float present = powers[left] + 2.0f * powers[k] + powers[right];
        const float background = noiseFloorAt(left, protectedBins) + 2.0f * noiseFloorAt(k, protectedBins) +
                                 noiseFloorAt(right, protectedBins);
        // Preserve a click's local spectral peaks without opening bins in
        // which the energy can still be explained by the learned background.
        const float excess = std::max(0.0f, 1.0f - 1.30f * background / std::max(present, kPowerFloor));
        spectrum_[k] *= std::max(gain_[k], floorGain_ + (1.0f - floorGain_) * excess);
    }
}

bool SpectralDenoiserV2::ringingPop(int center) const noexcept {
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

void SpectralDenoiserV2::attenuatePop(int center) noexcept {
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

void SpectralDenoiserV2::processFrame() noexcept {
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
    const auto scan = [&](int first, int end) {
        for (int i = first; i < end; ++i) {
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
        }
    };
    for (int first = 0; first < frame_; first += transientSamples_) {
        const int end = std::min(first + transientSamples_, frame_);
        if (first < hop_ && hop_ <= end) {
            scan(first, hop_);
            firstHalfEnergy = energy;
            scan(hop_, end);
        } else {
            scan(first, end);
        }
        peak = std::max(peak, earlier + previous + recent);
        peakEdges = std::max(peakEdges, earlierEdges + previousEdges + recentEdges);
        edgeEnergy += recentEdges;
        // A short, sustained step can open the fast broadband path.
        // Require a complete bucket after the edge to exclude pops.
        abruptRise |= end - first == transientSamples_ && earlier > transientSamples_ * 1e-16f &&
            previous >= 2.0f * earlier && recent >= std::max(4.5f * earlier, 0.8f * previous);
        earlier = previous;
        previous = recent;
        recent = 0;
        earlierEdges = previousEdges;
        previousEdges = recentEdges;
        recentEdges = 0;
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
        for (auto& band : unvoicedBands_) {
            band.voice.tick();
            band.breath.tick();
            band.noise.tick();
        }
        if (silent_ == 0) {
            muteResumeHops_ = 0;
            for (auto& band : unvoicedBands_) {
                band.hold = band.age = 0;
                band.clearEpisode();
            }
            coherentBins_.fill({});
            coherentFrameValid_.fill(false);
            rumbleBedPersistence_ = 0;
            rumbleTone_ = {};
            motorLine_ = {};
            std::fill_n(shortPower_.begin(), bins_, kPowerFloor);
        }
        if (silent_ < silenceHops_ && ++silent_ == silenceHops_) {
            if (age_ >= startupHops_) rememberMuteProfile();
            if (muteProfileKnown_) muteResumeHops_ = startupHops_;
            resetNoiseEstimator();
        }
    } else {
        if (silent_ >= startupHoldHops_ && age_ < startupHoldHops_ && !muteProfileKnown_)
            coldAfterSilence_ = true;
        silent_ = 0;
    }
    if (energy > 0) analyze();
    // The first two active windows can still contain silence. Keep their audio
    // in the overlap-add, but keep their low powers out of the minimum history.
    if (!transient && silent_ == 0 && (age_ != 0 || ++bootstrapHops_ == kBootstrapHops)) {
        // Inspect the first full frame after the drop. Looking for an onset
        // in every subsequent quiet frame can reopen a flat noise bed.
        updateGains(completeLevelDrop && !levelDropChecked_);
        levelDropChecked_ |= completeLevelDrop;
    }

    if (silent_ == 0) reduceCoherentNoise(transient);
    if (silent_) whine_ = {};
    else if (transient) whine_.previous = {};
    else if (age_ > kSeedHops) removeWhine();
    if (transient && floorGain_ < 1.0f) applyTransientGains();
    if (muteResumeHops_ && silent_ == 0) {
        if (!transient && floorGain_ < 1.0f) applyResumeGain();
        --muteResumeHops_;
    } else if (energy > 0 && !transient && floorGain_ < 1.0f) {
        if (coldAfterSilence_) {
            const float balance = std::min(firstHalfEnergy, secondHalfEnergy) /
                                  std::max(firstHalfEnergy, secondHalfEnergy);
            applyColdNoiseGain(balance);
        } else {
            const int first = lowBedDominant_ || lowBedEvidence_ >= kConfirmedLowBed ? applyLowBedFeedback() : 0;
            for (int k = first; k < bins_; ++k) spectrum_[k] *= std::max(gain_[k], floorGain_);
        }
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
    removeRumbleTone();
    removeMainsHum();
    removeMotorLine();
    std::copy_n(input_.begin() + hop_, hop_, input_.begin());
}

int SpectralDenoiserV2::applyLowBedFeedback() noexcept {
    if (age_ < fricativeFadeHops_ || pitchHold_ != 0 || motorPresence_ > 0.65f) return 0;

    const bool learning = lowBedDominant_ && bassHold_ == 0;
    float level = 0.0f;
    float calibrated = 0.0f;
    float periodic = 0.0f;
    float previous = 0.0f;
    for (int k = lowBedFirstBin_; k < lowBedEndBin_; ++k) {
        const float power = shortPower_[k];
        level += power;
        calibrated += std::min(power, 1.55f * ambient_[k]);
        previous += lowBedProfile_[k];
        const auto& line = coherentBins_[k];
        if (std::norm(line.advance) > 0.86f * line.recentPower * line.recentPower) periodic += power;
    }
    if (level < 8.0f * lowBedTargetPower_ || periodic > 0.45f * level) return 0;
    // Compare spectral shape separately from level. Random peaks in a
    // narrow noise band can briefly double the level of the same source.
    const float levelScale = level / std::max(previous, kPowerFloor);
    float overlap = 0.0f;
    if (levelScale >= 0.35f && levelScale <= 3.0f) {
        for (int k = lowBedFirstBin_; k < lowBedEndBin_; ++k) {
            overlap += std::min(shortPower_[k], levelScale * lowBedProfile_[k]);
        }
    }
    if (learning && calibrated >= 0.84f * level) {
        for (int k = 0; k < lowBedFeedbackEndBin_; ++k) {
            lowBedProfile_[k] += lowBedLearnStep_ * (smoothed_[k] - lowBedProfile_[k]);
        }
        lowBedEvidence_ += lowBedLearnStep_ * (1.0f - lowBedEvidence_);
    }
    // A returning bed can trip the bass-pitch hold. In that case require a
    // close match to the learned shape and little phase-coherent energy.
    // An uncertain return never updates the profile.
    if (lowBedEvidence_ < kConfirmedLowBed || overlap < 0.72f * level ||
        (bassHold_ != 0 && (overlap < 0.76f * level || periodic > 0.18f * level))) return 0;

    const float limit = std::max(kDeepestMaskGain, floorGain_ * floorGain_);
    float residual = 0.0f;
    for (int k = 0; k < lowBedFeedbackEndBin_; ++k) {
        const float power = std::norm(spectrum_[k]);
        const float reference = std::max(lowBedProfile_[k], kPowerFloor);
        const float foreground = k >= lowBedEndBin_ ?
            confidence(std::max(shortPower_[k], 0.5f * power) / reference, 1.5f, 3.5f) :
            std::max(confidence(shortPower_[k] / reference, 2.35f, 5.0f),
                     confidence(power / reference, 8.0f, 14.0f));
        const float gain = std::max(gain_[k], floorGain_);
        const float corrected = std::max(limit, gain * lowBedCorrection_);
        const float applied = corrected + foreground * (gain - corrected);
        spectrum_[k] *= applied;
        residual += std::min(power, reference) * applied * applied;
    }
    // Check the noise-supported power that survives the actual spectral gain.
    // Lower the correction only while a matching background is present.
    lowBedResidual_ += closeStep_ * (residual - lowBedResidual_);
    const float ratio = lowBedTargetPower_ / std::max(lowBedResidual_, kPowerFloor);
    const float adjustment = std::sqrt(std::clamp(ratio, 0.0625f, 4.0f));
    const float rate = adjustment < 1.0f ? openStep_ : lowBedLearnStep_;
    lowBedCorrection_ = std::clamp(lowBedCorrection_ * (1.0f + rate * (adjustment - 1.0f)), limit, 1.0f);
    return lowBedFeedbackEndBin_;
}

void SpectralDenoiserV2::applyColdNoiseGain(float balance) noexcept {
    // Digital silence supplies no noise spectrum. Until the estimator has
    // observations, only attenuate broadband, steady energy. Leave partial
    // windows and spectrally concentrated onsets to the foreground guards.
    const float steady = confidence(balance, 0.65f, 0.9f);
    Bins power;
    float sum = 0.0f, squaredPower = 0.0f;
    if (steady > 0.0f) {
        for (int k = 0; k < bins_; ++k) {
            const float bin = std::norm(spectrum_[k]);
            power[k] = bin;
            sum += bin;
            squaredPower += bin * bin;
        }
    }
    const float spread = squaredPower > 0.0f ? sum * sum / (bins_ * squaredPower) : 0.0f;
    const float amount = steady * confidence(spread, 0.30f, 0.45f) *
        (1.0f - confidence(static_cast<float>(age_), startupHoldHops_, startupHops_));
    if (amount == 0.0f) {
        for (int k = 0; k < bins_; ++k) spectrum_[k] *= std::max(gain_[k], floorGain_);
        return;
    }
    const float mean = sum / bins_;
    for (int k = 0; k < bins_; ++k) {
        const float peak = std::max({power[k], power[std::max(0, k - 1)], power[std::min(bins_ - 1, k + 1)]});
        const float retain = confidence(peak, 3.0f * mean, 6.0f * mean);
        const float coldGain = 1.0f - 0.3f * amount * (1.0f - retain);
        spectrum_[k] *= std::max(floorGain_, std::min(gain_[k], coldGain));
    }
}

void SpectralDenoiserV2::rememberMuteProfile() noexcept {
    muteNoise_.fill(0.0f);
    for (int k = 0; k < bins_; ++k) {
        muteGain_[k] = gain_[k];
        muteNoise_[bandIndex_[k]] += ambient_[k];
    }
    muteProfileKnown_ = true;
}

void SpectralDenoiserV2::applyResumeGain() noexcept {
    Bands observed {};
    float total = 0.0f, reference = 0.0f;
    int first = 0;
    for (int band = 0; band < bands_; ++band) {
        const int end = ((band + 1) * bins_ + bands_ - 1) / bands_;
        float power = 0.0f;
        for (int k = first; k < end; ++k) power += std::norm(spectrum_[k]);
        observed[band] = power;
        total += power;
        reference += muteNoise_[band];
        first = end;
    }
    // Recall gains only for a comparable noise bed. Keep the fresh estimator
    // and its foreground protection independent of the recalled spectrum.
    const float level = total / std::max(reference, kPowerFloor);
    const float amount = confidence(level, 0.4f, 0.7f) * (1.0f - confidence(level, 1.4f, 2.0f)) *
        confidence(static_cast<float>(muteResumeHops_), 0.0f, 0.3f * startupHops_);
    first = 0;
    for (int band = 0; band < bands_; ++band) {
        const int end = ((band + 1) * bins_ + bands_ - 1) / bands_;
        const float ratio = observed[band] / std::max(muteNoise_[band], kPowerFloor);
        const float recall = amount * (1.0f - confidence(ratio, 1.45f, 2.1f));
        for (int k = first; k < end; ++k) {
            const float recalled = 1.0f + recall * (muteGain_[k] - 1.0f);
            spectrum_[k] *= std::max(std::min(gain_[k], recalled), floorGain_);
        }
        first = end;
    }
}

void SpectralDenoiserV2::adaptNoiseDrop(const Bins& power) noexcept {
    if (bands_ < 4) return;
    Bands ratios;
    double observedBed = 0;
    double learnedBed = 0;
    for (int band = 0; band < bands_; ++band) {
        const int first = (band * bins_ + bands_ - 1) / bands_;
        const int end = ((band + 1) * bins_ + bands_ - 1) / bands_;
        double previous = 0;
        double current = 0;
        for (int k = first; k < end; ++k) {
            previous += smoothed_[k];
            current += power[k];
            observedBed += std::min(power[k], ambient_[k]);
            learnedBed += ambient_[k];
        }
        ratios[band] = static_cast<float>(current / previous);
    }
    std::sort(ratios.begin(), ratios.begin() + bands_);
    const float quietBands = ratios[(bands_ - 1) / 4];
    // All bands have dropped and only a few contain excess energy. Estimate
    // the new noise level from the quieter bands so an onset can still open.
    if (ratios[bands_ - 1] >= 0.25f || ratios[bands_ - 2] <= 1.65f * quietBands) return;

    // Quiet upper bands can follow the end of a vowel even while a
    // lower, narrowband fan is still running. Keep the part of the
    // learned bed that the current spectrum can still account for.
    const double minimumBed = 1.5e-7 * frame_ * frame_;
    const float retainedBed = observedBed >= minimumBed ? static_cast<float>(observedBed / learnedBed) : 0.0f;
    const float scale = std::max({0.0001f, quietBands, retainedBed});
    for (int k = 0; k < bins_; ++k) {
        smoothed_[k] = std::max(kPowerFloor, smoothed_[k] * scale);
        shortPower_[k] = std::max(kPowerFloor, shortPower_[k] * scale);
        ambient_[k] = std::max(kPowerFloor, ambient_[k] * scale);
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
            shortPower_[k] = smoothed_[k];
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
        const float current = std::max(power[k], kPowerFloor);
        smoothed_[k] += smooth * (current - smoothed_[k]);
        shortPower_[k] += shortPowerStep_ * (current - shortPower_[k]);
        sum += smoothed_[k];
        prefix[k] = sum;
    }
    lowBedDominant_ = lowBedFirstBin_ < lowBedEndBin_ &&
        prefix[lowBedEndBin_ - 1] - prefix[lowBedFirstBin_ - 1] >= 0.76 * sum;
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
    const int protectedBins = protectedPitchBins();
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
            ambient_[k] = smoothed_[k];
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
        const int band = bandIndex_[k];
        bandPower[band] += weight * std::min(40.0f, power[k] / noiseFloorAt(k, protectedBins));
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
            localFloor_[k] = 0.0f;
            for (auto& block : history_) {
                if (block[k] != kNoMinimum) block[k] *= scale;
            }
        }
        localRiseHops_.fill(0);
        for (auto& band : unvoicedBands_) band.noiseChange |= band.duration != 0;
    } else if (!seeding && !holdBroadbandFloor) {
        adaptNoiseBands(tone, static_cast<float>(sum), protectedBands);
    }
    const float subBassShare = suppressStationarySubBass(stationary);
    suppressStationaryHarmonics(stationary);
    if (blockAge_ == 0 && age_ >= startupHops_) trackRumbleTone();

    // A completely cold instance has no way to distinguish the first breath
    // from background. Bring in the full floor only after its first syllable.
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
    updateAirflow();
    updateMask(power, tone, tonal, stationary, attack, fricative, subBassShare);
    if (++blockAge_ == blockHops_) {
        blockAge_ = 0;
        block_ = (block_ + 1) % kHistory;
        std::fill_n(history_[block_].begin(), bins_, kNoMinimum);
    }
    if (age_ < std::max(fricativeFadeHops_, kSeedHops) && ++age_ == startupHops_) coldAfterSilence_ = false;
}

void SpectralDenoiserV2::updateAirflow() noexcept {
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

void SpectralDenoiserV2::updateMask(const Bins& power, const Bins& tone, const Bins& tonal,
                                    const Bins& stationary, const Bands& attack, float fricative,
                                    float subBassShare) noexcept {
    // The minimum envelope resists sudden changes but varies between bins.
    // Track a clipped mean inside that envelope to calibrate local SNR.
    // The small upward correction offsets clipping of noise power peaks.
    const float adapt = age_ < startupHoldHops_ ? smoothStep_ : ambientStep_;
    const float compensation = 1.0f + 0.61f * (airflowScale_ - 1.0f);
    using Prefix = std::array<float, kMaxBins + 1>;
    Prefix instant, recent, slow;
    // Cache each pitch-protected floor until its gain replaces it.
    Bins target;
    Bins instantRatio;
    Bins recentRatio;
    const int protectedBins = protectedPitchBins();
    instant[0] = recent[0] = slow[0] = 0;
    for (int k = 0; k < bins_; ++k) {
        const float floor = noiseFloorAt(k, protectedBins);
        target[k] = floor;
        float& mean = ambient_[k];
        mean += adapt * (std::min(1.035f * power[k], 3.5f * mean) - mean);
        const float lower = floor > noise_[k] ? 0.93f : 0.65f;
        mean = std::clamp(mean, lower * floor, 1.20f * floor);

        // Normalize before pooling. A single strong motor line must not
        // mask its neighbors or make a whole region look like foreground.
        const float inverseBackground = 1.0f / (mean * compensation);
        instantRatio[k] = power[k] * inverseBackground;
        recentRatio[k] = shortPower_[k] * inverseBackground;
        instant[k + 1] = instant[k] + std::min(6.0f, instantRatio[k]);
        recent[k + 1] = recent[k] + std::min(5.0f, recentRatio[k]);
        slow[k + 1] = slow[k] + std::min(3.5f, smoothed_[k] * inverseBackground);
    }
    float voicePeaks = 0.0f;
    float strongPeaks = 0.0f;
    const int lastVoiceBin = std::min(hop_, pitchProtectionBin_);
    for (int k = 2; k < lastVoiceBin; ++k) {
        if (tonal[k] > 0.12f && isPeak(shortPower_[k - 1], shortPower_[k], shortPower_[k + 1])) {
            const float moving = 1.0f - stationary[k];
            voicePeaks += confidence(recentRatio[k], 4.5f, 14.0f) * moving;
            strongPeaks += confidence(recentRatio[k], 20.0f, 100.0f) * moving;
        }
    }

    const float startup = confidence(static_cast<float>(age_), startupHoldHops_, startupHops_);
    const float settled = confidence(static_cast<float>(age_), startupHops_, fricativeFadeHops_);
    const float ramp = confidence(airflowScale_, 1.10f, 1.30f);
    const float voicedContext = settled * confidence(voicePeaks, 0.50f, 1.25f);
    const float strongVoice = settled * confidence(strongPeaks, 0.55f, 1.40f) *
        confidence(frameEnergy_, 7.0e-5f * frame_, 2.25e-4f * frame_);
    const float spectrumScale = static_cast<float>(frame_ * frame_);
    const float minimumBed = 3e-9f * spectrumScale;
    const float establishedBed = 2e-8f * spectrumScale;
    const float steadyBed = 1.0f - confidence(airflowScale_, 1.10f, 1.25f);
    // Preserve the existing pitch protection over dominant sub-bass or
    // a tracked motor line, where the foreground may share its FFT bins.
    const float lowBed = settled * (1.0f - confidence(subBassShare, 0.13f, 0.37f)) *
        (1.0f - confidence(motorPresence_, 0.30f, 0.72f));
    const int wideRadius = 3 * detailRadius_;
    for (int k = 0; k < bins_; ++k) {
        const int left = std::max(0, k - detailRadius_);
        const int right = std::min(bins_, k + detailRadius_ + 1);
        const int farLeft = std::max(0, k - wideRadius);
        const int farRight = std::min(bins_, k + wideRadius + 1);
        const auto& weights = maskWeights_[k];
        const float ratio = recentRatio[k];
        const float local = (recent[right] - recent[left]) * weights.localScale;
        const float wide = (recent[farRight] - recent[farLeft]) * weights.wideScale;

        // Estimate clean amplitude from excess power. Require neighboring
        // support for weak bins, but allow a well-resolved harmonic alone.
        const float narrow = confidence(ratio, 3.1f, 5.5f);
        const float active = std::max({narrow, confidence(local, 1.28f, 2.08f), confidence(wide, 1.18f, 1.76f)});
        float detail = 0.0f;
        if (active > 0.0f) {
            const float support = std::max({narrow, confidence(local, 1.28f, 2.0f), confidence(wide, 1.06f, 1.36f)});
            const float excess = std::max(0.0f, 1.0f - 1.08f / std::max(1.0f, ratio));
            detail = active * std::sqrt(excess) * support;
        }

        // An unvoiced breath may never form a peak. Confirm a sustained
        // lift over 75 ms, but follow its envelope on the 28 ms path.
        const float air = weights.air;
        float breath = 0.0f;
        if (weights.body > 0.0f) {
            const float slowLocal = (slow[right] - slow[left]) * weights.localScale;
            breath = weights.body * confidence(slowLocal, 1.09f, 1.50f) *
                confidence(local, 0.89f, 1.47f) * (0.42f + 0.56f * confidence(ratio, 0.70f, 1.68f));
        }

        // Keep short clicks and high fricatives ahead of the slow path.
        float peak = 0.0f;
        if (instantRatio[k] > 6.5f) {
            const float instantLocal = (instant[right] - instant[left]) * weights.localScale;
            peak = confidence(instantRatio[k], 6.5f, 12.0f) * confidence(instantLocal, 1.75f, 3.0f);
        }
        const float onset = attack[bandIndex_[k]];
        float attackGain = 0.0f;
        if (onset > 0.0f) {
            const float fast = (onset + 0.32f * air * onset * (1.0f - onset)) / airflowScale_;
            attackGain = fast * std::max(confidence(local, 1.0f, 1.50f),
                (0.26f + 0.74f * air) * confidence(wide, 0.55f, 1.00f)) *
                (0.58f + 0.42f * confidence(ratio, 0.62f, 1.55f));
        }

        // During a speed change, leave low fundamentals to the coherent
        // subtractor so broadband compensation does not erase them too.
        const float lift = tone[k] > 0.0f || weights.low > 0.0f ? smoothed_[k] / (target[k] * compensation) : 0.0f;
        float sustained = 0.0f;
        if (tone[k] > 0.0f) {
            float harmonic = std::max(confidence(lift, 0.71f, 1.45f),
                (1.0f - motorPresence_) * weights.pitch * (1.0f - air));
            if (k < lowBedEndBin_ && lowBed > 0.0f) {
                // A broad fan peak can look tonal relative to adjacent frequencies.
                // Keep low harmonics open on a lift above their own floor or on
                // consistent hop-to-hop phase, even if a held vowel seeded the floor.
                const auto& line = coherentBins_[k];
                const float phaseSupport = confidence(std::norm(line.advance) /
                    std::max(kPowerFloor * kPowerFloor, line.recentPower * line.recentPower),
                    0.90f * 0.90f, 0.97f * 0.97f);
                const float evidence = std::max(phaseSupport, confidence(std::min(lift, ratio), 1.45f, 3.10f));
                const float lowBand = 1.0f - confidence(k * binHz_, 270.0f, 530.0f);
                harmonic *= 1.0f - lowBand * lowBed * (1.0f - evidence);
            }
            sustained = tone[k] * std::max(harmonic, ramp * weights.rumble);
        }
        float protectedGain = std::max({detail, breath, attackGain, peak, sustained});
        if (settled < 1.0f) {
            const float first = confidence(local, 1.0f, 1.52f) * confidence(ratio, 0.36f, 1.04f);
            protectedGain = std::max(protectedGain, first * (1.0f - settled));
        }
        if (weights.low > 0.0f) {
            const float low = weights.low * (1.0f - confidence(lift, 1.55f, 5.50f));
            protectedGain *= 1.0f - low * settled;
        }
        if (fricative > 0.0f) {
            const float hz = k * binHz_;
            const float band = confidence(hz, 1000.0f, 2200.0f) * (1.0f - confidence(hz, 6000.0f, 8500.0f));
            protectedGain = std::max(protectedGain, fricative * band);
        }
        // Nearby voiced harmonics can open a bin that still contains mostly
        // background. Check the bin against its own learned floor on both
        // time scales, leaving strong tonal and unvoiced foreground protected.
        if (voicedContext > 0.0f && ambient_[k] > minimumBed) {
            const float binLift = std::max(instantRatio[k], ratio);
            if (wide > 1.35f && binLift < 4.4f) {
                const float bed = confidence(ambient_[k], minimumBed, establishedBed);
                const float nearbyVoice = confidence(wide, 1.35f, 2.90f);
                const float background = 1.0f - confidence(binLift, 1.70f, 4.40f);
                const float betweenPeaks = 1.0f - confidence(tone[k], 0.0f, 0.35f);
                const float aboveSubBass = confidence(k * binHz_, 0.0f, 85.0f);
                protectedGain *= 1.0f - 0.95f * voicedContext * bed * nearbyVoice * background * betweenPeaks * aboveSubBass;
            } else if (tonal[k] > 0.0f && steadyBed > 0.0f) {
                // A small correction on the confirmed peaks compensates
                // for energy lost at the edges of their spectral lobes.
                const float peakSupport = confidence(tonal[k], 0.0f, 0.30f) *
                    confidence(std::min(instantRatio[k], ratio), 4.40f, 10.0f);
                protectedGain += 0.09f * voicedContext * steadyBed * peakSupport;
            }
            // A raised voice fills the wide and attack masks around a
            // harmonic. Require evidence in the same bin before those
            // masks can release its established background.
            if (strongVoice > 0.0f) {
                const float binLift = std::max(ratio, 0.5f * instantRatio[k]);
                const float own = confidence(binLift, 1.6f, 6.0f);
                protectedGain -= strongVoice * std::max(0.0f, protectedGain - own);
            }
        }
        target[k] = 1.0f - startup * (1.0f - floorGain_) * (1.0f - protectedGain);
    }
    for (int k = 0; k < bins_; ++k) {
        const float nearby = (target[std::max(0, k - 1)] + 2 * target[k] +
                              target[std::min(bins_ - 1, k + 1)]) * 0.25f;
        const float foregroundGain = tonal[k] > 0 ? std::max(target[k], nearby) : nearby;
        const float desired = foregroundGain - stationary[k] * (foregroundGain - floorGain_);
        gain_[k] += (desired > gain_[k] ? std::max(openStep_, desired) : releaseStep_) * (desired - gain_[k]);
    }
}

// Pack even and odd samples into a half-length complex transform and
// reconstruct the non-negative frequencies of the real input.
void SpectralDenoiserV2::analyze() noexcept {
    for (int i = 0; i < hop_; ++i) {
        const int even = 2 * i;
        const int odd = even + 1;
        fftWork_[bitReverse_[i]] = {
            input_[even] * window_[std::min(even, frame_ - even)],
            input_[odd] * window_[std::min(odd, frame_ - odd)]};
    }
    fft<false>();
    const auto first = fftWork_[0];
    spectrum_[0] = first.real() + first.imag();
    spectrum_[hop_] = first.real() - first.imag();
    // The opposite bin shares the same twiddle product up to conjugation.
    const int middle = hop_ / 2;
    for (int k = 1; k < middle; ++k) {
        const auto other = std::conj(fftWork_[hop_ - k]);
        const auto sum = fftWork_[k] + other;
        const auto diff = fftWork_[k] - other;
        const auto phase = twiddle_[hop_ + k];
        const float real = phase.real() * diff.real() - phase.imag() * diff.imag();
        const float imag = phase.real() * diff.imag() + phase.imag() * diff.real();
        spectrum_[k] = {0.5f * (sum.real() + imag), 0.5f * (sum.imag() - real)};
        spectrum_[hop_ - k] = {0.5f * (sum.real() - imag), -0.5f * (sum.imag() + real)};
    }
    spectrum_[middle] = std::conj(fftWork_[middle]);
}

void SpectralDenoiserV2::synthesize() noexcept {
    const float dc = spectrum_[0].real();
    const float nyquist = spectrum_[hop_].real();
    fftWork_[0] = {0.5f * (dc + nyquist), 0.5f * (dc - nyquist)};
    const int middle = hop_ / 2;
    for (int k = 1; k < middle; ++k) {
        const auto other = std::conj(spectrum_[hop_ - k]);
        const auto sum = spectrum_[k] + other;
        const auto diff = spectrum_[k] - other;
        const auto phase = twiddle_[hop_ + k];
        const float real = phase.real() * diff.real() + phase.imag() * diff.imag();
        const float imag = phase.real() * diff.imag() - phase.imag() * diff.real();
        fftWork_[bitReverse_[k]] = {0.5f * (sum.real() - imag), 0.5f * (sum.imag() + real)};
        fftWork_[bitReverse_[hop_ - k]] = {0.5f * (sum.real() + imag), 0.5f * (real - sum.imag())};
    }
    fftWork_[bitReverse_[middle]] = std::conj(spectrum_[middle]);
    fft<true>();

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

template <bool Inverse>
void SpectralDenoiserV2::fft() noexcept {
    for (int k = 0; k < hop_; k += 2) {
        const auto even = fftWork_[k];
        const auto odd = fftWork_[k + 1];
        fftWork_[k] = even + odd;
        fftWork_[k + 1] = even - odd;
    }
    const auto stage = [&](int half) {
        for (int k = 0; k < hop_; k += 2 * half) {
            auto* even = fftWork_.data() + k;
            butterflies<Inverse>(even, even + half, twiddle_.data() + half, half);
        }
    };
    // Give the compiler fixed trip counts for the shortest stages.
    stage(2);
    stage(4);
    stage(8);
    for (int half = 16; half < hop_; half *= 2) stage(half);
}
