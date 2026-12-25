// 声のチェック: アプリに届く最終の音（既定の入力）を最大 10 秒録って、メモリの中に 5 件まで残し、既定の出力で再生する。
// libpipewire-0.3 の pw_stream をアプリの中で使う（pw-record / pw-play は使わない）。PipeWire のループは専用のスレッド。
// 音声は、履歴から明示的にエクスポートしたときだけディスクに書く。
#pragma once

#include "mic_state.h"

#include <atomic>
#include <cstdint>
#include <ctime>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

struct pw_thread_loop;
struct pw_stream;
struct pw_stream_events;

constexpr int kVoiceRate = 48000;          ///< 録音・再生のサンプリングレート（mono・int16）
constexpr double kVoiceMaxSec = 10.0;      ///< 1 回の録音の上限（秒）
constexpr double kVoiceRecordRequestSec = 3.0;
constexpr size_t kVoiceHistory = 5;        ///< 残す件数
constexpr int kWaveBins = 160;             ///< 小さい波形の本数

/** 録った 1 件。 */
struct VoiceClip {
    uint64_t id = 0;
    uint64_t number = 0;          ///< Sequence of retained test recordings in this session.
    std::time_t recordedAt = 0;   ///< 録り始めた時刻
    bool quickMode = false;       ///< The settings tab when recording started.
    bool echoKnown = false;       ///< Echo cancellation and auto gain verified on the recording path.
    bool echo = false;
    bool gain = true;             ///< 録ったときにエコー除去の自動音量調整がかかっていたか（オフでも、自動音量調整なしの方が動いていなければ true）
    NoiseMode noiseMode = NoiseMode::Off;
    bool noiseKnown = false;
    std::optional<NoiseMode> selectedNoiseMode;  ///< Setting at the start, if the live route cannot be confirmed.
    bool nsParamsKnown = false;   ///< 録ったときのノイズ除去の強さが読めていたか
    double nsVad = 0.0;           ///< 判定の厳しさ（%）
    double nsGrace = 0.0;         ///< 余韻（ms）
    bool steadyDbKnown = false;   ///< 録ったときの消す強さが読めていたか
    double steadyDb = 0.0;        ///< 消す強さ（dB）
    bool outputKnown = false;     ///< 録ったときの音の出口が分かっているか
    bool outputSpeaker = false;   ///< その出口が Frame のスピーカーか
    std::string outputName;       ///< その出口の機器の名前（Frame のスピーカーのときは使わない）
    bool inputKnown = false;
    bool externalMic = false;     ///< 外付けのマイクで録った（エコー除去・ノイズ除去はかかっていない）
    std::string micName;          ///< そのマイクの機器の名前
    std::vector<int16_t> samples;  ///< mono・int16・kVoiceRate
    std::vector<float> wave;       ///< kWaveBins 本の区間ごとのピーク（0〜1）
    float peakDb = -120.0f;        ///< 全体のピーク（dBFS）

    /** @return 長さ（秒） */
    double seconds() const { return static_cast<double>(samples.size()) / kVoiceRate; }
};

/** 声のチェックの失敗の種類。 */
enum class VoiceError {
    None,
    Record,  ///< 録音を始められない・途中で止まった
    Play,    ///< 再生できない
    Export,  ///< WAV を保存できない
};

/** 描画用の写し。 */
struct VoiceView {
    bool recording = false;
    double recordSec = 0.0;    ///< 録った長さ（秒）
    float levelDb = -120.0f;   ///< 前回の写しから今までのピーク（dBFS）
    bool playing = false;
    uint64_t playingId = 0;
    double playSec = 0.0;      ///< 再生位置（秒）
    std::vector<std::shared_ptr<const VoiceClip>> clips;  ///< 新しい順
    VoiceError error = VoiceError::None;
    std::string exportedDirectory;
};

/**
 * 録音・再生・履歴をまとめたもの。メインスレッドから呼ぶ。
 * PipeWire のスレッドとストリームは録音の準備か再生を始めたときに作り、shutdown() で片付ける
 * （パネルを閉じている間は何も作らない）。
 */
class VoiceCheck {
public:
    VoiceCheck();
    ~VoiceCheck();
    VoiceCheck(const VoiceCheck&) = delete;
    VoiceCheck& operator=(const VoiceCheck&) = delete;

    /** Prepare the stream and its recording buffer before enabling Record. */
    bool prepareRecording(const MicState& settings, std::optional<NoiseMode> requested = {}, bool prepareEarly = false,
                          const OutputProfile* profile = nullptr, double pressedAt = 0.0);
    void cancelPreparation();
    void reportRecordUnavailable() { error_ = VoiceError::Record; }

    /**
     * 録音を始める（再生中なら止める）。既定の入力につなぐ。node.virtual は付けない
     * （tracker にマイク使用中と数えてもらい、本番と同じフィルターを通った音で録るため）。
     * @param settings 録り始めたときの設定と音の出口・マイク
     * @param quickMode 録り始めたときに「かんたん」タブだったか
     * @return 始められたら true
     */
    bool startRecording(const MicState& settings, bool quickMode = false,
                        const std::function<bool()>& canRecord = {}, std::optional<NoiseMode> requested = {},
                        const OutputProfile* profile = nullptr, double pressedAt = 0.0);

    /**
     * 録音を止めて、録った音を履歴のいちばん上に入れる（6 件目ならいちばん古いものを消す）。
     */
    void stopRecording();

    /**
     * 履歴の 1 件を既定の出力で再生する（録音中なら録音を止める。再生中ならそちらに切り替える）。
     * @param id 履歴の id
     * @return 始められたら true
     */
    bool play(uint64_t id);

    /** Save an explicitly selected clip from the panel. */
    void exportRecording(const VoiceClip& clip);

    /** Remove a clip from memory, stopping playback of that clip first. */
    void deleteRecording(uint64_t id);

    /** 再生を止める。 */
    void stopPlayback();

    /**
     * 録音・再生を止めて、PipeWire のストリームとスレッドを片付ける（履歴は残す）。
     */
    void shutdown();

    /**
     * メインスレッドで毎回呼ぶ: 10 秒に達した録音の締めくくり、終わった再生の片付け、ストリームの失敗の処理。
     * @return 状態が変わった（描き直しが要る）なら true
     */
    bool update();

    /** @return 録音中か再生中なら true（描き直しを速くする） */
    bool busy() const { return recording() || playStream_ != nullptr; }

    /** @return 録音中なら true */
    bool recording() const { return recordingId_ != 0; }

    /** @return 再生中の id（再生していなければ 0） */
    uint64_t playingId() const { return playStream_ != nullptr && playClip_ ? playClip_->id : 0; }

    /**
     * 描画用の写しを取る（音量のピークは、前回の写しから今までの分を返して空にする）。
     * @return 写し
     */
    VoiceView view();

    /** @return 履歴（新しい順） */
    const std::deque<std::shared_ptr<const VoiceClip>>& clips() const { return clips_; }

private:
    class RecordingNoiseRoute;
    class EarlyRecording;
    class CaptureHistory;
    struct StreamFailure {
        const char* reason = nullptr;
        char detail[160] = {};
    };
    pw_thread_loop* loop_ = nullptr;
    VoiceError error_ = VoiceError::None;
    std::string exportedDirectory_;
    std::deque<std::shared_ptr<const VoiceClip>> clips_;
    uint64_t nextId_ = 1;
    uint64_t nextClipNumber_ = 1;

    // A built-in standby stream can be reused while the panel remains open.
    std::atomic<pw_stream*> captureStream_ {nullptr};
    std::atomic<uint64_t> recordingId_ {0};
    std::atomic<bool> recordWriterActive_ {false};
    std::atomic<unsigned> captureBuffers_ {0};
    unsigned lastCaptureBuffers_ = 0;
    unsigned captureMatchBuffers_ = 0;
    std::optional<NoiseMode> captureMatchingMode_;
    double captureMatchAt_ = 0.0;
    double captureProgressAt_ = 0.0;
    bool captureOnDemand_ = false;
    std::string standbySourceName_;
    double nextRecordPrepare_ = 0.0;
    std::vector<int16_t> recordBuffer_;
    std::unique_ptr<CaptureHistory> captureHistory_;
    std::atomic<double> recordPressedAt_ {0.0};
    std::atomic<size_t> recordFrames_ {0};
    size_t lastRecordFrames_ = 0;
    StreamFailure recordFailure_;
    double recordProgressAt_ = 0.0;
    double recordDeadline_ = 0.0;
    std::unique_ptr<RecordingNoiseRoute> recordRoute_;
    std::atomic<pw_stream*> tapStream_ {nullptr};
    std::atomic<bool> recordFromTap_ {false};
    std::atomic<unsigned> tapBuffers_ {0};
    unsigned lastTapBuffers_ = 0;
    double tapProgressAt_ = 0.0;
    double tapRetryAt_ = 0.0;
    std::string tapSource_;
    std::unique_ptr<CaptureHistory> tapPreroll_;
    size_t tapWarmEnd_ = 0;
    size_t tapMeteredFrames_ = 0;
    double nextEarlyPrepare_ = 0.0;
    std::optional<NoiseMode> earlyPrepareMode_;
    std::unique_ptr<EarlyRecording> earlyRecording_;
    std::atomic<int> tapMute_ {-1};  // Unknown, unmuted, or muted on the public Frame source.
    std::vector<uint8_t> tapMuteMask_;
    std::unique_ptr<RecordingNoiseRoute> tapRoute_;
    std::atomic<int> levelPeak_ {0};  // Absolute PCM peak since the last UI snapshot.
    VoiceClip pending_;          ///< 録っている 1 件の設定と時刻
    std::string recordSourceName_;

    // ---- 再生 ----
    std::atomic<pw_stream*> playStream_ {nullptr};
    std::shared_ptr<const VoiceClip> playClip_;
    std::atomic<size_t> playPos_ {0};
    size_t lastPlayPos_ = 0;
    bool playDrained_ = false;
    StreamFailure playFailure_;
    double playProgressAt_ = 0.0;
    double playDeadline_ = 0.0;

    /**
     * PipeWire のスレッドを用意する（無ければ作る）。
     * @return 使えるなら true
     */
    bool ensureLoop();
    pw_stream* connectRecording(bool standby);  // Called with the control loop locked.
    void destroyStandbyRecording();  // Called with the control loop locked.
    void updateRecordingTap(const std::string& target, double now);
    void destroyRecordingTap();
    void recordProcess(bool tap);
    bool prepareEarlyCapture(const VoiceClip& clip, size_t historyEnd);
    bool processEarlyCapture(size_t frames, bool finish);
    std::optional<NoiseMode> captureReady(NoiseMode mode, double now, double pressedAt);  // Control loop locked.
    bool tapReady(const std::string& target, double now);  // Control loop locked.

    void finishRecording(const char* reason, bool failed);
    void finishPlayback(const char* reason, bool failed);

    /**
     * 録音のストリームのイベント（process・状態の変化。PipeWire のスレッドで呼ばれる）。
     * @return イベントの表
     */
    static const pw_stream_events& recordEvents(bool tap);

    /**
     * 再生のストリームのイベント（process・出し切った・状態の変化）。
     * @return イベントの表
     */
    static const pw_stream_events& playEvents();

    /**
     * mono・int16・kVoiceRate のストリームを作ってつなぐ（ループのロックを持って呼ぶ）。
     * @param name ノードの名前
     * @param capture 録音なら true、再生なら false
     * @return ストリーム。失敗したら nullptr
     */
    pw_stream* connectStream(const char* name, bool capture, bool standby = true, bool tap = false);
};

/**
 * 0〜1 のピークを dBFS にする。
 * @param peak ピーク
 * @return dBFS（無音は -120）
 */
float peakToDb(float peak);
