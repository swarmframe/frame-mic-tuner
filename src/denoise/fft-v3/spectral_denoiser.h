// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <complex>
#include <cstddef>

class SpectralDenoiserV3 {
public:
    explicit SpectralDenoiserV3(unsigned long sampleRate) noexcept;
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
    static constexpr int kSpeechBins = 64;
    using Periodicity = std::array<float, kSpeechBins>;
    static constexpr int kCoherentBins = 128;
    static constexpr int kLowestRumbleHz = 34;
    static constexpr int kHighestRumbleHz = 63;
    static constexpr int kRumbleFrequencies = kHighestRumbleHz - kLowestRumbleHz + 3;
    using Bins = std::array<float, kMaxBins>;
    using Bands = std::array<float, kMaxBands>;
    using BandFlags = std::array<bool, kMaxBands>;

    struct NoiseProfile {
        Bins power = {};
        Bands bandPower = {};
        Bands variation = {};
        // One-hop autocovariance: magnitude estimates the line's power,
        // argument its angular advance. No absolute phase survives a mute.
        std::array<std::complex<float>, kCoherentBins> lineAdvance {};
        float rumble = 0;
        float harmonicHz = 0;
        unsigned long long revision = 0;
    };

    struct UnvoicedBand {
        int hold = 0;
        bool step = false;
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
        std::complex<float> noiseMode = {};
        float covariancePower = 0.0f;
        float covarianceInnovation = 0.0f;
        float noiseSupport = 0.0f;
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
    bool reduceCoherentNoise(bool transient) noexcept;
    void updateRotorLock(bool transient) noexcept;
    void updateMotorRotation() noexcept;
    void removeWhine() noexcept;
    void applyTransientGains(bool possibleHighFrequencyPop) noexcept;
    bool ringingPop(int center) const noexcept;
    void attenuatePop(int center) noexcept;
    void analyze() noexcept;
    void synthesize() noexcept;
    void fft(bool inverse) noexcept;
    void resetNoiseEstimator() noexcept;
    void updateGains(bool completeLevelDrop, bool motorStep) noexcept;
    void resetPhaseHistory() noexcept;
    int updatePeriodicity(const Bins& power, const Bins& recent, const Bins& stationary, Periodicity& periodic) noexcept;
    bool readyForEstimation() noexcept;
    int matchSource() const noexcept;
    void restoreProfile(int index) noexcept;
    void updateBootstrap(const Bins& power) noexcept;
    void updateAirflow() noexcept;
    void updateNoiseMemory(const Bins& tonal, const Bins& stationary, const Bands& attack) noexcept;
    void updateMask(const Bins& power, const Bins& tone, const Bins& tonal, const Bins& stationary,
                    const Bands& attack, float fricative) noexcept;
    void adaptNoiseDrop(const Bins& power) noexcept;
    void trackPitchSample(float sample) noexcept;
    bool hasVoicedPitch(float power) const noexcept;
    bool hasBassPitch(float power) const noexcept;
    bool hasPitchBandEnergy(float power, float cutoff) const noexcept;
    BandFlags protectUnvoicedBands(const std::array<double, kMaxBins>& prefix) noexcept;
    void adaptNoiseBands(const Bins& tone, float power, const BandFlags& protectedBands) noexcept;
    float noiseFloorAt(int bin) const noexcept;
    void suppressStationarySubBass(Bins& stationary) noexcept;
    void trackRumbleTone() noexcept;
    void removeRumbleTone(float* input) noexcept;
    void subtractResonance(float* input, const float* residue, float target, float& applied) noexcept;
    void suppressStationaryHarmonics(Bins& stationary) noexcept;
    void removeMainsHum(float* input) noexcept;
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
    int noiseProfileInterval_;
    int noiseProfileWarmup_;
    float noiseProfileStep_;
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
    double humFeed_ = 0;
    double humDecay_ = 0;

    float strengthDb_ = 20.0f;
    float floorGain_ = 0.1f;
    std::array<float, kMaxBins> window_;
    std::array<float, kMaxFrame> input_;
    std::array<float, kMaxFrame> residualInput_;
    std::array<float, kMaxFrame / 2> accum_;
    std::array<float, kMaxFrame / 2> ready_;
    std::array<std::complex<float>, kMaxBins> spectrum_;
    std::array<std::complex<float>, kMaxFrame / 2> fftWork_;
    std::array<std::complex<float>, kMaxFrame> twiddle_;
    std::array<unsigned short, kMaxFrame / 2> bitReverse_;
    std::array<unsigned char, kMaxBins> bandIndex_;
    std::array<Bins, kHistory> history_;
    std::array<NoiseProfile, 4> noiseProfiles_ = {};
    Bands pendingNoise_ = {};
    unsigned long long profileRevision_ = 0;
    int activeNoiseProfile_ = -1;
    int profileCountdown_ = 0;
    int quietProfileObservations_ = 0;
    float onsetTrust_ = 0;
    float lowRise_ = 0;
    bool provisionalProfile_ = false;
    bool verifyResume_ = false;
    int resumeFrames_ = 0;
    Bins smoothed_;
    Bins shortPower_;
    Bins ambient_;
    Bins noise_;
    Bins localFloor_;
    Bins gain_;
    Bins reference_;
    // The narrowest group spans four bins (2 * detailRadius_).
    using Groups = std::array<float, (kMaxBins + 3) / 4>;
    Groups breathPrior_;
    Groups persistence_;
    Groups whisperPrior_;
    struct Bootstrap {
        using Energy = std::array<float, 5>;
        std::array<Energy, 6> history {};
        Energy sum {};
        int count = 0;
        int next = 0;
        float uncertainty = 0;
        bool settled = false;
    } bootstrap_;
    std::array<std::complex<float>, kSpeechBins> previousSpeech_, olderSpeech_;
    float voicedSupport_ = 0;
    Bins voicePrior_;
    struct FrequencyWeights {
        Bins voice, detail, fricative, high, rumble, drift, mid;
    };
    FrequencyWeights weights_;
    Bins linePersistence_;
    Bins lineShape_;
    std::array<CoherentBin, kCoherentBins> coherentBins_;
    std::array<std::complex<float>, kCoherentBins> motorRotation_;
    // Short-lived complex estimates, separate from noise profiles.
    // A mute invalidates absolute phase even if the device is unchanged.
    struct RotorLock {
        int center = 0;
        int second = 0;
        float speed = 0;
        float strength = 0;
        float activity = 0;
        float mix = 0;
        float tracking = 0;
        std::array<std::complex<float>, 3> fundamental {}, harmonic {};

        bool covers(int bin) const noexcept;
        std::complex<float> prediction(int bin) const noexcept;
    } rotorLock_;
    float motorFrequency_ = 0;
    std::array<bool, kCoherentHistory> coherentFrameValid_;
    Bands bandLevel_;
    Bands bandBaseline_;
    std::array<int, kMaxBands + 1> noiseBandEdges_;
    std::array<int, kMaxBands> localRiseHops_;
    std::array<UnvoicedBand, kMaxBands> unvoicedBands_;
    std::array<float, kPitchSamples> pitchSignal_;
    std::array<float, kBassPitchSamples> bassPitchSignal_;
    std::array<float, kBassPitchSamples> rumbleWindow_;
    std::array<float, kRumbleFrequencies> rumbleFeedback_;
    std::array<HumFamily, 2> hum_;
    RumbleTone rumbleTone_;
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
};
