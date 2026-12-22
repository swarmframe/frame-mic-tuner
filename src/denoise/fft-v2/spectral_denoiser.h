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
    using Bins = std::array<float, kMaxBins>;
    using Bands = std::array<float, kMaxBands>;

    void processFrame() noexcept;
    void fft(bool inverse) noexcept;
    void resetNoiseEstimator() noexcept;
    void updateGains() noexcept;
    bool hasRelatedPeak(int bin) const noexcept;
    float updateBandAttacks(const Bands& power, const Bands& weights, Bands& attack) noexcept;

    int frame_;
    int hop_;
    int bins_;
    int bands_;
    int blockHops_;
    int startupHops_;
    int silenceHops_;
    int noiseStepHops_;
    float smoothStep_;
    float slowRise_;
    float fastRise_;
    float openStep_;
    float closeStep_;
    float broadbandStep_;
    float onsetStep_;
    float lineStep_;
    float onsetThresholdScale_;

    float strengthDb_ = 20.0f;
    float floorGain_ = 0.1f;
    std::array<float, kMaxFrame> window_;
    std::array<float, kMaxFrame> input_;
    std::array<float, kMaxFrame> accum_;
    std::array<float, kMaxFrame / 2> ready_;
    std::array<std::complex<float>, kMaxFrame> spectrum_;
    std::array<std::complex<float>, kMaxFrame / 2> twiddle_;
    std::array<int, kMaxFrame> bitReverse_;
    std::array<Bins, kHistory> history_;
    Bins smoothed_;
    Bins noise_;
    Bins gain_;
    Bins linePersistence_;
    Bands bandLevel_;
    Bands bandBaseline_;
    int position_ = 0;
    int block_ = 0;
    int blockAge_ = 0;
    int age_ = 0;
    int silent_ = 0;
    int bootstrapHops_ = 0;
    int elevatedHops_ = 0;
};
