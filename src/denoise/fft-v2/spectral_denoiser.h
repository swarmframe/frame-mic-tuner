// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <complex>
#include <cstddef>

class SpectralDenoiserV2 {
public:
    explicit SpectralDenoiserV2(unsigned long sampleRate) noexcept;
    void reset() noexcept;
    void setStrengthDb(float db) noexcept;
    void process(const float* input, float* output, std::size_t count) noexcept;
    int latency() const noexcept { return frame_; }

private:
    static constexpr int kMaxFrame = 4096;
    static constexpr int kMaxBins = kMaxFrame / 2 + 1;
    static constexpr int kHistory = 6;
    static constexpr int kMaxBands = 8;
    static constexpr int kPitchSamples = 512;
    static constexpr int kBassPitchSamples = 1024;
    static constexpr int kCoherentHistory = 8;
    static constexpr int kCoherentBins = 128;
    static constexpr int kLowestRumbleHz = 34;
    static constexpr int kHighestRumbleHz = 63;
    static constexpr int kRumbleFrequencies = kHighestRumbleHz - kLowestRumbleHz + 3;
    using Bins = std::array<float, kMaxBins>;
    using Bands = std::array<float, kMaxBands>;
    using BandFlags = std::array<bool, kMaxBands>;

    struct LevelProfile {
        float lift = 0;
        float rise = 0;
        int observations = 0;
        int remaining = 0;

        void tick() noexcept;
        void observe(float peak, float riseShape, int lifetime) noexcept;
        bool resembles(float peak, float riseShape) const noexcept;
    };

    struct BandActivity {
        int hold = 0;
        int age = 0;
        int duration = 0;
        int quietHops = 0;
        float startFloor = 0;
        float earlyLift = 0;
        float peakLift = 0;
        bool voiced = false;
        bool noiseChange = false;
        bool localNoiseConfirmed = false;
        LevelProfile voice;
        LevelProfile breath;
        LevelProfile noise;

        void clearEpisode() noexcept;
        float riseShape() const noexcept;
    };

    struct CoherentBin {
        std::array<std::complex<float>, kCoherentHistory> history = {};
        std::complex<float> advance = {};
        std::complex<float> averageAdvance = {};
        std::complex<float> longAdvance = {};
        std::complex<float> estimate = {};
        float recentPower = 0;
        float power = 0;
        float longPower = 0;
        float evidence = 0;
    };

    struct HumLine {
        double feedback = 0;
        double delay1 = 0;
        double delay2 = 0;
        float power = 0;

        double filter(float input, double feed, double decay) noexcept;
    };

    struct RumbleTone {
        HumLine line;
        float frequency = 0;
        float gain = 0;
        float applied = 0;
        int confirmations = 0;
        int misses = 0;
        bool active = false;
    };

    struct MotorLine {
        HumLine line;
        float frequency = 0;
        float power = 0;
        float gain = 0;
        float applied = 0;
        int remaining = 0;
    };

    struct HumFamily {
        std::array<HumLine, 4> lines;
        int evidence = 0;
        float gain = 0;
        float applied = 0;
    };

    struct Whine {
        int bin = 0;
        std::complex<float> previous = {};
        std::complex<float> rotation = {};
        std::complex<float> fast = {};
    };

    void processFrame() noexcept;
    [[gnu::cold, gnu::noinline]] void applyColdNoiseGain(float balance) noexcept;
    [[gnu::cold, gnu::noinline]] void rememberMuteProfile() noexcept;
    [[gnu::cold, gnu::noinline]] void applyResumeGain() noexcept;
    void reduceCoherentNoise(bool transient) noexcept;
    void removeWhine() noexcept;
    void applyTransientGains() noexcept;
    int applyLowBedFeedback() noexcept;
    bool ringingPop(int center) const noexcept;
    void attenuatePop(int center) noexcept;
    void analyze() noexcept;
    void synthesize() noexcept;
    template <bool Inverse> void fft() noexcept;
    void resetNoiseEstimator() noexcept;
    void updateGains(bool completeLevelDrop) noexcept;
    void updateAirflow() noexcept;
    void updateMask(const Bins& power, const Bins& tone, const Bins& tonal, const Bins& stationary,
                    const Bands& attack, float fricative, float subBassShare) noexcept;
    void adaptNoiseDrop(const Bins& power) noexcept;
    void trackPitchSample(float sample) noexcept;
    bool hasVoicedPitch(float power) const noexcept;
    bool hasBassPitch(float power) const noexcept;
    bool hasPitchBandEnergy(float power, float cutoff) const noexcept;
    void trackUpperBandEpisode(BandActivity& activity, double level, double background, float lift) noexcept;
    BandFlags protectUnvoicedBands(const std::array<double, kMaxBins>& prefix) noexcept;
    void adaptNoiseBands(const Bins& tone, float power, const BandFlags& protectedBands) noexcept;
    int protectedPitchBins() const noexcept;
    float noiseFloorAt(int bin, int protectedBins) const noexcept;
    float suppressStationarySubBass(Bins& stationary) noexcept;
    void trackRumbleTone() noexcept;
    void removeRumbleTone() noexcept;
    void removeMotorLine() noexcept;
    void subtractResonance(const float* residue, float target, float& applied) noexcept;
    void suppressStationaryHarmonics(Bins& stationary) noexcept;
    void removeMainsHum() noexcept;
    void resetMainsHum() noexcept;
    float updateBandAttacks(const Bands& power, const Bands& weights, Bands& attack) noexcept;

    int frame_;
    int hop_;
    int bins_;
    int bands_;
    int blockHops_;
    int startupHops_;
    int startupHoldHops_;
    int fricativeFadeHops_;
    int silenceHops_;
    int noiseStepHops_;
    int gradualRiseHops_;
    float binHz_;
    float pitchRate_;
    int localStepHops_;
    int unvoicedHoldHops_;
    int unvoicedMaxHops_;
    int foregroundMemoryHops_;
    int transientSamples_;
    int popUnit_;
    int popCenter_ = 0;
    float popVoice_ = 0;
    using PopKernel = std::array<float, kMaxFrame / 32 + 1>;
    std::array<PopKernel, 2> popKernels_;
    float popPresence_ = 0;
    std::array<float, 7 * (kMaxFrame / 32)> popContext_;
    int pitchDecimation_;
    int pitchMinLag_;
    int pitchMaxLag_;
    int bassMinLag_;
    int bassMaxLag_;
    int humHoldHops_;
    int coherentDelay_;
    int numNoiseBands_ = 0;
    int detailRadius_;
    int lowBedFirstBin_;
    int lowBedEndBin_;
    int lowBedFeedbackEndBin_;
    int pitchProtectionBin_;
    int bassProtectionBin_;
    float smoothStep_;
    float shortPowerStep_;
    float ambientStep_;
    float releaseStep_;
    float slowRise_;
    float fastRise_;
    float openStep_;
    float closeStep_;
    float broadbandStep_;
    float gradualNoiseScaleLimit_;
    float onsetStep_;
    float lineStep_;
    float onsetThresholdScale_;
    float pitchLowPassStep_;
    float humPowerStep_;
    float coherentPhaseStep_;
    float coherentEvidenceStep_;
    float coherentLearnStep_;
    float coherentRise_;
    float lowBedLearnStep_;
    float lowBedTargetPower_;
    double humFeed_ = 0;
    double humDecay_ = 0;

    float strengthDb_ = 20.0f;
    float floorGain_ = 0.1f;
    // Retain the profile across speech and mute gaps on this input.
    std::array<float, kCoherentBins> lowBedProfile_ {};
    float lowBedEvidence_ = 0;
    float lowBedResidual_ = 0;
    float lowBedCorrection_ = 1;
    bool lowBedDominant_ = false;
    std::array<float, kMaxBins> window_;
    std::array<float, kMaxFrame> input_;
    std::array<float, kMaxFrame / 2> accum_;
    std::array<float, kMaxFrame / 2> ready_;
    std::array<std::complex<float>, kMaxBins> spectrum_;
    std::array<std::complex<float>, kMaxFrame / 2> fftWork_;
    std::array<std::complex<float>, kMaxFrame> twiddle_;
    std::array<unsigned short, kMaxFrame / 2> bitReverse_;
    std::array<unsigned char, kMaxBins> bandIndex_;
    std::array<Bins, kHistory> history_;
    Bins smoothed_;
    Bins shortPower_;
    Bins ambient_;
    Bins noise_;
    Bins localFloor_;
    Bins gain_;
    Bins linePersistence_;
    Bins lineShape_;
    std::array<CoherentBin, kCoherentBins> coherentBins_;
    std::array<bool, kCoherentHistory> coherentFrameValid_;
    Bands bandLevel_;
    Bands bandBaseline_;
    std::array<int, kMaxBands + 1> noiseBandEdges_;
    std::array<int, kMaxBands> localRiseHops_;
    std::array<BandActivity, kMaxBands> unvoicedBands_;
    std::array<float, kPitchSamples> pitchSignal_;
    std::array<float, kBassPitchSamples> bassPitchSignal_;
    std::array<float, kBassPitchSamples> rumbleWindow_;
    std::array<float, kRumbleFrequencies> rumbleFeedback_;
    std::array<HumFamily, 2> hum_;
    RumbleTone rumbleTone_;
    MotorLine motorLine_;
    Whine whine_;
    float humReference_ = 0;
    float pitchSum_ = 0;
    float pitchLow_ = 0;
    float pitchHigh_ = 0;
    float pitchBias_ = 0;
    float bassDc_ = 0;
    float bassFilterFeed_ = 0;
    float bassFilterFeedback1_ = 0;
    float bassFilterFeedback2_ = 0;
    float bassFilterDelay1_ = 0;
    float bassFilterDelay2_ = 0;
    float subBassLevel_ = 0;
    float subBassPersistence_ = 0;
    float rumbleBedPersistence_ = 0;
    float stationaryPitchHz_ = 0;
    float motorPresence_ = 0;
    float airflowScale_ = 1;
    float motorDrift_ = 0;
    int stationaryPitchBlocks_ = 0;
    float confirmedStationaryPitchHz_ = 0;
    int stationaryPitchMemoryBlocks_ = 0;
    int coherentPosition_ = 0;
    int pitchCount_ = 0;
    int pitchPosition_ = 0;
    int bassPosition_ = 0;
    int pitchCheckCountdown_ = 0;
    int pitchHold_ = 0;
    int bassHold_ = 0;
    int position_ = 0;
    int block_ = 0;
    int blockAge_ = 0;
    int age_ = 0;
    int silent_ = 0;
    int bootstrapHops_ = 0;
    float broadbandRiseHops_ = 0.0f;
    int abruptRiseHops_ = 0;
    int stationaryRiseHops_ = 0;
    bool fastBroadbandRise_ = false;
    float frameEnergy_ = 0.0f;
    bool levelDropChecked_ = false;
    int muteResumeHops_ = 0;
    bool muteProfileKnown_ = false;
    bool coldAfterSilence_ = false;
    Bins muteGain_;
    Bands muteNoise_;
    struct MaskWeights {
        float air;
        float body;
        float pitch;
        float rumble;
        float low;
        float localScale;
        float wideScale;
    };
    std::array<MaskWeights, kMaxBins> maskWeights_;
};
