// Frame Mic Tuner: Steam Frame のマイクのエコー除去・ノイズ除去を、SteamVR のダッシュボードから切り替えるパネル。
// 切り替えは「wpctl settings --save」だけで行う（PipeWire・WirePlumber の再起動・amixer の書き換えはしない）。
#include "command.h"
#include "config.h"
#include "diagnostics.h"
#include "draw.h"
#include "i18n.h"
#include "keep_awake.h"
#include "mic_panel.h"
#include "mic_state.h"
#include "mic_worker.h"
#include "noise_route.h"
#include "output_sync.h"
#include "outputs.h"
#include "self_test.h"
#include "theme.h"
#include "voice_check.h"
#include "vr_overlay.h"

#include "project_repository.h"
#include "update_check.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef FRAME_MIC_AUDIO_LAB
#include "../tests/audio_lab.h"
#endif

namespace {

volatile std::sig_atomic_t gStopRequested = 0;
volatile std::sig_atomic_t gShowRequested = 0;  ///< SIGUSR1（2 つ目の起動から）でパネルを開く

/** 「終了」「閉じる」で終わったときの終了コード（systemd の RestartPreventExitStatus= に書く）。 */
constexpr int kExitCodeUserQuit = 3;

constexpr int kThumbnailSize = 256;         ///< ダッシュボードのサムネイルの一辺（px）
constexpr double kPanelPollSec = 0.033;     ///< パネルが見えている間のイベント確認の間隔
constexpr double kClosedPollSec = 0.25;     ///< パネルが見えていない間のイベント確認の間隔
constexpr double kVoiceFrameSec = 1.0 / 15; ///< 録音中・再生中の描き直しの間隔
constexpr double kOverlayCheckSec = 3.0;    ///< 自己修復: 自分のオーバーレイがまだあるかを確かめる間隔（閉じている間も）
constexpr double kUpdateRestartCheckSec = 0.5;

// 新しい版の確認・更新（vendor/frame-updater）。frame-update.sh は install.sh が置く場所を読む
constexpr const char* kUpdateAppName = "frame-mic-tuner";
constexpr const char* kUpdateAssetPattern = "frame-mic-tuner-{version}.tar.gz";

/** コマンドラインの内容。 */
struct Options {
    enum class Mode { Overlay, Print, DumpPng, Probe, SwitchAway, TestRecord, ContrastReport, SelfTest, Version, Help };
    Mode mode = Mode::Overlay;
    std::string configPath;
    std::string pngPath;
    std::string thumbnailPngPath;
    int thumbnailSize = 256;       ///< --thumbnail-png で書き出す一辺（px）
    std::string language;          ///< 空でなければ PNG の書き出しで設定の言語の代わりに使う（ja / en）
    bool previewQuit = false;      ///< 「もう一度押すと終了」の状態で描く
    bool previewLanguageMenu = false;  ///< 言語の一覧を開いた状態で描く
    bool previewNoiseMenu = false;
    std::vector<MicCommand> sets;  ///< --set-echo などの書き込み（--print の前に実行する）
    // 見た目の確認用のダミーの状態（どれか 1 つでも付けると、実際の値を読まずにダミーで描く）
    bool fake = false;
    bool fakeEcho = true;
    bool fakeNs = false;
    std::optional<NoiseMode> fakeNoiseMode;
    bool fakeIdle = false;
    bool fakeLoading = false;
    bool fakeMuted = false;
    Autostart fakeAutostart = Autostart::Disabled;
    MicError fakeError = MicError::None;
    // 声のチェックのダミー（--dump-png 用）
    bool fakeRecording = false;
    int fakeHistory = 0;       ///< 履歴の件数（0〜5）
    int fakePlaying = -1;      ///< 再生中の行（新しい順の何件目か。-1 でなし）
    VoiceError fakeVoiceError = VoiceError::None;
    std::string previewPressed;  ///< 押している見た目にするボタン（earphone / speaker / record）
    double testRecordSec = 3.0;  ///< --test-record の秒数
    bool debugRecordOnOpen = false;  ///< 確認用: パネルが開いたら自動で録音を始める
    double switchAwaySec = 3.0;      ///< --probe-switch-away で切り替えたままにする秒数
    // ノイズ除去の強さ（--set-ns-vad / --set-ns-grace。その場でかけるだけで、設定ファイルには保存しない）
    bool setNsVad = false;
    double nsVad = 0.0;
    bool setNsGrace = false;
    double nsGrace = 0.0;
    // 一定の雑音を消す（--set-steady / --set-steady-db。強さはその場でかけるだけで、設定ファイルには保存しない）
    bool setSteady = false;
    bool steady = false;
    bool setSteadyDb = false;
    double steadyDb = 0.0;
    // 一定の雑音を消すのダミー（--dump-png 用）
    bool fakeSteady = false;
    double fakeSteadyDb = kSteadyDbDefault;
    bool fakeSteadyMissing = false;   ///< 設定がまだ無い（入れたあと Frame を再起動していない）
    bool fakeDenoiseStopped = false;  ///< ノードが無い（frame-mic-tuner-denoise.service が動いていない）
    // 自動音量調整のダミー（--dump-png 用）
    bool fakeGain = true;
    bool fakeGainMissing = false;     ///< 設定がまだ無い（入れたあと Frame を再起動していない）
    // ノイズ除去の強さのダミーと、バーをドラッグしている見た目（--dump-png 用）
    double fakeNsVad = kNsVadDefault;
    double fakeNsGrace = kNsGraceDefault;
    PanelAction previewDrag = PanelAction::None;
    double previewDragValue = 0.0;
    std::string tab;  ///< 空でなければ PNG の書き出しで設定のタブの代わりに使う（quick / fine）
    // 版の行のダミー（--dump-png 用）
    std::string fakeUpdate;         ///< unknown/uptodate/checking/available/manual/installing/installed/checkfailed/installfailed
    bool previewUpdateConfirm = false;  ///< 「更新する」の確認の表示にする（available と組み合わせる）
    bool fakeEchoGiven = false;     ///< --fake-echo を付けた（付けなければ今の出口のプリセットに合わせる）
    // 音の出口・マイクのダミー（--dump-png 用）
    std::string fakeOutput = "speaker";  ///< 今の出口: speaker（Frame のスピーカー）/ earphones（AB13X）
    int fakePastOutputs = 3;        ///< 前に使った（いまはつながっていない）出口の数（多いと一覧がスクロールする）
    bool fakeSwitched = false;      ///< 自動で切り替えた知らせ（元に戻す）を出す
    bool fakeExternalMic = false;   ///< 外付けのマイク（AB13X）を使っている
    std::string fakeViewing;        ///< 設定を表示する出口: 空 = 今の出口、ab13x、past（前に使った出口の 1 つ目）
    std::string view;               ///< settings / updates
    std::string overlay;            ///< output / mic
    std::string previewScroll;      ///< 重ねた画面の一覧のスクロール（px か end）
};

/**
 * SIGTERM / SIGINT を受けたら止める印をつける。
 * @param signal 受けたシグナル
 */
void onSignal(int signal) {
    gStopRequested = signal;
}

/**
 * SIGUSR1 を受けたら、パネルを開く印をつける（2 つ目の起動が送ってくる）。
 * @param signal 受けたシグナル（使わない）
 */
void onShowSignal(int /*signal*/) {
    gShowRequested = 1;
}

/**
 * SIGTERM / SIGINT で行儀よく終われるようにし、SIGUSR1 でパネルを開けるようにする。
 */
void installSignalHandlers() {
    struct sigaction show {};
    show.sa_handler = onShowSignal;
    sigemptyset(&show.sa_mask);
    sigaction(SIGUSR1, &show, nullptr);

    struct sigaction action {};
    action.sa_handler = onSignal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, nullptr);
    sigaction(SIGINT, &action, nullptr);
}

/**
 * 単調増加の時計で今の時刻を秒で返す。
 * @return 秒
 */
double nowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

/**
 * 止める印・パネルを開く印がつくまで、または指定時間が経つまで待つ。
 * @param seconds 待つ秒数
 */
void sleepInterruptible(double seconds) {
    const double end = nowSeconds() + seconds;
    while (!gStopRequested && !gShowRequested) {
        const double left = end - nowSeconds();
        if (left <= 0) break;
        std::this_thread::sleep_for(std::chrono::duration<double>(std::fmin(left, 0.5)));
    }
}

/** 使い方を表示する。 */
void printUsage() {
    std::printf(
        "使い方: frame-mic-tuner [オプション]\n"
        "  （なし）              SteamVR のダッシュボードにパネルを出して常駐する（SteamVR が無ければ待つ）\n"
        "                        すでに常駐していれば、そちらのパネルを開いて終わる\n"
        "  --print               OpenVR なしで、今の値・マイク使用中か・つながりを表示して終わる\n"
        "  --set-echo on|off     エコー除去を切り替えてから --print と同じ表示をする\n"
        "  --set-gain on|off     エコー除去の自動音量調整（frame-mic.auto-gain）を切り替えてから表示する\n"
        "  --set-ns on|off       ノイズ除去を切り替えてから表示する\n"
        "  --set-autostart on|off  SteamVR と一緒に起動（systemctl --user enable/disable）を切り替えてから表示する\n"
        "  --set-ns-vad N        ノイズ除去の判定の厳しさ（0〜99%%）をその場でかけてから表示する（保存はしない）\n"
        "  --set-ns-grace N      ノイズ除去の余韻（0〜1000ms）をその場でかけてから表示する（保存はしない）\n"
        "  --set-steady on|off   一定の雑音を消す（frame-mic.steady-noise）を切り替えてから表示する\n"
        "                        （on のときは先にノイズ除去をオフにし、--set-ns on のときは先にこちらをオフにする）\n"
        "  --set-steady-db N     一定の雑音を消す強さ（0〜40 dB）をその場でかけてから表示する（保存はしない）\n"
        "  --dump-png PATH       OpenVR なしでパネルの画像を PNG に書き出して終わる（今の値で描く）\n"
        "  --thumbnail-png PATH  ダッシュボードのサムネイル（＋のアイコンと同じ絵）を PNG に書き出す\n"
        "      --thumbnail-size N  そのサムネイルの一辺（既定 256）\n"
        "      --language en|sc  設定の言語の代わりにこの言語で描く\n"
        "      --preview-quit    「もう一度押すと終了」の状態で描く\n"
        "      --tab quick|fine  設定のタブの代わりに、このタブ（かんたん / 細かく調整）で描く\n"
        "      --fake            実際の値を読まず、ダミーの状態（スピーカー・使用中）で描く。次の --fake-* も同じ\n"
        "      --fake-echo on|off / --fake-ns on|off   ダミーのエコー除去・ノイズ除去\n"
        "      --fake-noise-mode off|steamos-rnn|fft-legacy|fft-v2|fft-v3|xiphrnn  ダミーのノイズ除去モード\n"
        "      --fake-idle       マイク未使用\n"
        "      --fake-loading    まだ読んでいない状態\n"
        "      --fake-muted      既定のマイクがミュートされている（ミュート中のバッジと帯）\n"
        "      --fake-autostart on|off|missing|unknown  自動起動の状態（missing = ユニットファイルが無い）\n"
        "      --fake-error read|not-installed|links|write|write-echo|write-ns|write-steady|write-gain|write-steady-db|\n"
        "                   write-mute|write-mute-on|write-output|write-input|autostart  赤い失敗の表示（write-mute は解除の失敗）\n"
        "      --fake-recording  録音中（メーター・経過）の見た目\n"
        "      --fake-history N  ダミーの履歴を N 件（0〜5）\n"
        "      --fake-playing I  履歴の I 件目（0 が最新）を再生中にする\n"
        "      --fake-voice-error record|play  声のチェックの失敗の表示\n"
        "      --fake-update STATE  版の行のダミー（unknown/uptodate/checking/available/manual/installing/\n"
        "                        installed/checkfailed/installfailed）\n"
        "      --preview-update-confirm  「更新する」を確認の表示にする（--fake-update available と組み合わせる）\n"
        "      --preview-pressed earphone|speaker|record|mute|updates  押している間の見た目\n"
        "      --preview-language-menu  言語の一覧を開いた見た目\n"
        "      --preview-noise-menu     詳細設定のノイズ除去メニューを開いた見た目\n"
        "      --fake-ns-vad N / --fake-ns-grace N  ダミーのノイズ除去の強さ（既定 23 / 500）\n"
        "      --preview-drag-vad N / --preview-drag-grace N  そのバーを N までドラッグしている見た目\n"
        "      --fake-steady on|off  ダミーの一定の雑音を消す（on なら --fake-ns より優先）\n"
        "      --fake-steady-db N    ダミーの消す強さ（既定 20）\n"
        "      --fake-steady-missing  一定の雑音を消すの設定がまだ無い（入れたあと Frame を再起動していない）\n"
        "      --fake-denoise-stopped  一定の雑音を消すのノードが無い（frame-mic-tuner-denoise.service が止まっている）\n"
        "      --fake-gain on|off    ダミーの自動音量調整（既定 on）\n"
        "      --fake-gain-missing   自動音量調整の設定がまだ無い（入れたあと Frame を再起動していない）\n"
        "      --preview-drag-steady N  消す強さのバーを N までドラッグしている見た目\n"
        "      --fake-output speaker|earphones  今の音の出口（Frame のスピーカー / AB13X USB Audio）\n"
        "      --fake-past-outputs N  前に使った（いまはつながっていない）出口の数（既定 3。多いと一覧がスクロールする）\n"
        "      --fake-switched   出口をつないで自動で切り替えた知らせ（元に戻す）を出す\n"
        "      --fake-external-mic  外付けのマイク（AB13X）を使っている\n"
        "      --fake-viewing ab13x|past  今の出口ではなく、その出口の設定を表示する\n"
        "      --view settings|updates  画面（マイクの設定 / 更新）\n"
        "      --overlay output|mic  重ねて出す画面（音の出口を選ぶ / 使うマイク）\n"
        "      --preview-scroll PX|end  重ねた画面の一覧のスクロール\n"
        "  --test-record [S]     OpenVR なしで、既定の入力から S 秒（既定 3）録音 → ピークと長さを表示 → 既定の出力で再生\n"
        "                        （録音中と後に pw-metadata -n filters も表示する。音声はメモリの中だけ）\n"
        "  --contrast-report     画面の文字色・部品の色と背景の組み合わせごとに、WCAG のコントラスト比と合否を出す\n"
        "  --self-test           OpenVR なしで、判定の関数（自己修復のオーバーレイの判定・出力の読み取り）を試して結果を出す\n"
        "  --probe-switch-away [S]  確認用: 一時的なダッシュボードのオーバーレイに S 秒（既定 3）切り替えて、Mic のパネルを閉じた状態にする\n"
        "  --debug-record-on-open   確認用（常駐）: パネルが開いたら自動で録音を始める（閉じたら止まることのログ確認用）\n"
        "  --probe               診断用: SteamVR に Background 型でつなぎ、常駐しているパネルを探して状態を出す\n"
        "  --version             版を表示して終わる\n"
        "  --config PATH         設定ファイル（既定 ~/.config/frame-mic-tuner/config.json）\n");
}

/**
 * on / off を読む。
 * @param text 引数
 * @param value 読めたときの書き込み先
 * @return 読めたら true
 */
bool parseOnOff(const std::string& text, bool& value) {
    if (text == "on" || text == "true") {
        value = true;
        return true;
    }
    if (text == "off" || text == "false") {
        value = false;
        return true;
    }
    std::fprintf(stderr, "on か off で指定してください: %s\n", text.c_str());
    return false;
}

/**
 * コマンドラインを読む。
 * @param argc 引数の数
 * @param argv 引数
 * @param options 書き込み先
 * @return 正しく読めたら true
 */
bool parseOptions(int argc, char** argv, Options& options) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool hasNext = i + 1 < argc;
        bool value = false;
        if (arg == "--print") {
            options.mode = Options::Mode::Print;
        } else if ((arg == "--set-echo" || arg == "--set-gain" || arg == "--set-ns" || arg == "--set-autostart") && hasNext) {
            if (!parseOnOff(argv[++i], value)) return false;
            const MicCommand::Kind kind = arg == "--set-echo"   ? MicCommand::Kind::SetEcho
                                          : arg == "--set-gain" ? MicCommand::Kind::SetGain
                                          : arg == "--set-ns"   ? MicCommand::Kind::SetNs
                                                                : MicCommand::Kind::SetAutostart;
            options.sets.push_back({kind, value});
            options.mode = Options::Mode::Print;
        } else if (arg == "--dump-png" && hasNext) {
            options.mode = Options::Mode::DumpPng;
            options.pngPath = argv[++i];
        } else if (arg == "--thumbnail-png" && hasNext) {
            options.mode = Options::Mode::DumpPng;
            options.thumbnailPngPath = argv[++i];
        } else if (arg == "--thumbnail-size" && hasNext) {
            options.thumbnailSize = std::max(16, std::min(1024, std::atoi(argv[++i])));
        } else if (arg == "--language" && hasNext) {
            options.language = argv[++i];
            Language check;
            if (!parseLanguage(options.language, check)) {
                std::fprintf(stderr, "--language は en / sc です: %s\n", options.language.c_str());
                return false;
            }
        } else if (arg == "--preview-quit") {
            options.previewQuit = true;
        } else if (arg == "--preview-language-menu") {
            options.previewLanguageMenu = true;
        } else if (arg == "--preview-noise-menu") {
            options.previewNoiseMenu = true;
        } else if (arg == "--tab" && hasNext) {
            options.tab = argv[++i];
            if (options.tab != "quick" && options.tab != "fine") {
                std::fprintf(stderr, "--tab は quick か fine です: %s\n", options.tab.c_str());
                return false;
            }
        } else if (arg == "--set-ns-vad" && hasNext) {
            options.setNsVad = true;
            options.nsVad = clampNsVad(std::atof(argv[++i]));
            options.mode = Options::Mode::Print;
        } else if (arg == "--set-ns-grace" && hasNext) {
            options.setNsGrace = true;
            options.nsGrace = clampNsGrace(std::atof(argv[++i]));
            options.mode = Options::Mode::Print;
        } else if (arg == "--set-steady" && hasNext) {
            if (!parseOnOff(argv[++i], options.steady)) return false;
            options.setSteady = true;
            options.mode = Options::Mode::Print;
        } else if (arg == "--set-steady-db" && hasNext) {
            options.setSteadyDb = true;
            options.steadyDb = clampSteadyDb(std::atof(argv[++i]));
            options.mode = Options::Mode::Print;
        } else if (arg == "--fake-noise-mode" && hasNext) {
            const std::string name = argv[++i];
            options.fakeNoiseMode.reset();
            for (NoiseMode mode : kNoiseModes) {
                if (name == noiseModeName(mode)) {
                    options.fakeNoiseMode = mode;
                    break;
                }
            }
            if (!options.fakeNoiseMode) {
                std::fprintf(stderr, "Unknown preview noise mode: %s\n", name.c_str());
                return false;
            }
            options.fake = true;
        } else if (arg == "--fake-steady" && hasNext) {
            if (!parseOnOff(argv[++i], options.fakeSteady)) return false;
            options.fake = true;
        } else if (arg == "--fake-steady-db" && hasNext) {
            options.fakeSteadyDb = clampSteadyDb(std::atof(argv[++i]));
            options.fake = true;
        } else if (arg == "--fake-steady-missing") {
            options.fakeSteadyMissing = true;
            options.fake = true;
        } else if (arg == "--fake-denoise-stopped") {
            options.fakeDenoiseStopped = true;
            options.fake = true;
        } else if (arg == "--fake-gain" && hasNext) {
            if (!parseOnOff(argv[++i], options.fakeGain)) return false;
            options.fake = true;
        } else if (arg == "--fake-gain-missing") {
            options.fakeGainMissing = true;
            options.fake = true;
        } else if (arg == "--preview-drag-steady" && hasNext) {
            options.previewDrag = PanelAction::SteadySlider;
            options.previewDragValue = std::atof(argv[++i]);
        } else if (arg == "--fake-ns-vad" && hasNext) {
            options.fakeNsVad = clampNsVad(std::atof(argv[++i]));
            options.fake = true;
        } else if (arg == "--fake-ns-grace" && hasNext) {
            options.fakeNsGrace = clampNsGrace(std::atof(argv[++i]));
            options.fake = true;
        } else if ((arg == "--preview-drag-vad" || arg == "--preview-drag-grace") && hasNext) {
            options.previewDrag = arg == "--preview-drag-vad" ? PanelAction::NsVadSlider : PanelAction::NsGraceSlider;
            options.previewDragValue = std::atof(argv[++i]);
        } else if (arg == "--fake") {
            options.fake = true;
        } else if (arg == "--fake-echo" && hasNext) {
            if (!parseOnOff(argv[++i], options.fakeEcho)) return false;
            options.fakeEchoGiven = true;
            options.fake = true;
        } else if (arg == "--fake-output" && hasNext) {
            options.fakeOutput = argv[++i];
            if (options.fakeOutput != "speaker" && options.fakeOutput != "earphones") {
                std::fprintf(stderr, "--fake-output は speaker か earphones です: %s\n", options.fakeOutput.c_str());
                return false;
            }
            options.fake = true;
        } else if (arg == "--fake-past-outputs" && hasNext) {
            options.fakePastOutputs = std::max(0, std::min(20, std::atoi(argv[++i])));
            options.fake = true;
        } else if (arg == "--fake-switched") {
            options.fakeSwitched = true;
            options.fake = true;
        } else if (arg == "--fake-external-mic") {
            options.fakeExternalMic = true;
            options.fake = true;
        } else if (arg == "--fake-viewing" && hasNext) {
            options.fakeViewing = argv[++i];
            if (options.fakeViewing != "ab13x" && options.fakeViewing != "past") {
                std::fprintf(stderr, "--fake-viewing は ab13x か past です: %s\n", options.fakeViewing.c_str());
                return false;
            }
            options.fake = true;
        } else if (arg == "--view" && hasNext) {
            options.view = argv[++i];
            if (options.view == "apps") options.view = "updates";
            if (options.view != "settings" && options.view != "updates") {
                std::fprintf(stderr, "--view は settings か updates です: %s\n", options.view.c_str());
                return false;
            }
        } else if (arg == "--overlay" && hasNext) {
            options.overlay = argv[++i];
            if (options.overlay != "output" && options.overlay != "mic") {
                std::fprintf(stderr, "--overlay は output / mic です: %s\n", options.overlay.c_str());
                return false;
            }
        } else if (arg == "--preview-scroll" && hasNext) {
            options.previewScroll = argv[++i];
        } else if (arg == "--fake-ns" && hasNext) {
            if (!parseOnOff(argv[++i], options.fakeNs)) return false;
            options.fake = true;
        } else if (arg == "--fake-idle") {
            options.fakeIdle = true;
            options.fake = true;
        } else if (arg == "--fake-loading") {
            options.fakeLoading = true;
            options.fake = true;
        } else if (arg == "--fake-muted") {
            options.fakeMuted = true;
            options.fake = true;
        } else if (arg == "--fake-autostart" && hasNext) {
            const std::string state = argv[++i];
            if (state == "on") {
                options.fakeAutostart = Autostart::Enabled;
            } else if (state == "off") {
                options.fakeAutostart = Autostart::Disabled;
            } else if (state == "missing") {
                options.fakeAutostart = Autostart::Missing;
            } else if (state == "unknown") {
                options.fakeAutostart = Autostart::Unknown;
            } else {
                std::fprintf(stderr, "--fake-autostart は on / off / missing / unknown です: %s\n", state.c_str());
                return false;
            }
            options.fake = true;
        } else if (arg == "--fake-error" && hasNext) {
            const std::string kind = argv[++i];
            if (kind == "read") {
                options.fakeError = MicError::ReadSettings;
            } else if (kind == "not-installed") {
                options.fakeError = MicError::NotInstalled;
            } else if (kind == "links") {
                options.fakeError = MicError::ReadLinks;
            } else if (kind == "write") {
                options.fakeError = MicError::WriteSettings;
            } else if (kind == "write-echo") {
                options.fakeError = MicError::WriteEcho;
            } else if (kind == "write-ns") {
                options.fakeError = MicError::WriteNs;
            } else if (kind == "write-steady") {
                options.fakeError = MicError::WriteSteady;
            } else if (kind == "write-gain") {
                options.fakeError = MicError::WriteGain;
            } else if (kind == "write-steady-db") {
                options.fakeError = MicError::WriteSteadyDb;
            } else if (kind == "write-mute") {
                options.fakeError = MicError::WriteMute;
            } else if (kind == "write-mute-on") {
                options.fakeError = MicError::WriteMuteOn;
            } else if (kind == "write-output") {
                options.fakeError = MicError::WriteOutput;
            } else if (kind == "write-input") {
                options.fakeError = MicError::WriteInput;
            } else if (kind == "autostart") {
                options.fakeError = MicError::WriteAutostart;
            } else {
                std::fprintf(stderr,
                             "--fake-error は read / not-installed / links / write / write-echo / write-ns / write-steady / "
                             "write-gain / write-steady-db / write-mute / "
                             "write-mute-on / write-output / write-input / autostart です: %s\n",
                             kind.c_str());
                return false;
            }
            options.fake = true;
        } else if (arg == "--fake-recording") {
            options.fakeRecording = true;
        } else if (arg == "--fake-history" && hasNext) {
            options.fakeHistory = std::max(0, std::min(static_cast<int>(kVoiceHistory), std::atoi(argv[++i])));
        } else if (arg == "--fake-playing" && hasNext) {
            options.fakePlaying = std::atoi(argv[++i]);
        } else if (arg == "--fake-voice-error" && hasNext) {
            const std::string kind = argv[++i];
            if (kind != "record" && kind != "play") {
                std::fprintf(stderr, "--fake-voice-error は record / play です: %s\n", kind.c_str());
                return false;
            }
            options.fakeVoiceError = kind == "record" ? VoiceError::Record : VoiceError::Play;
        } else if (arg == "--fake-update" && hasNext) {
            options.fakeUpdate = argv[++i];
            static const char* kKnown[] = {"unknown",  "uptodate",     "checking",     "available",
                                           "manual",   "installing",   "installed",    "checkfailed",
                                           "installfailed"};
            bool known = false;
            for (const char* name : kKnown) known |= options.fakeUpdate == name;
            if (!known) {
                std::fprintf(stderr,
                             "--fake-update は unknown/uptodate/checking/available/manual/installing/installed/"
                             "checkfailed/installfailed です: %s\n",
                             options.fakeUpdate.c_str());
                return false;
            }
        } else if (arg == "--preview-update-confirm") {
            options.previewUpdateConfirm = true;
        } else if (arg == "--preview-pressed" && hasNext) {
            options.previewPressed = argv[++i];
        } else if (arg == "--test-record") {
            options.mode = Options::Mode::TestRecord;
            if (hasNext && argv[i + 1][0] != '-') {
                options.testRecordSec = std::max(0.5, std::min(kVoiceMaxSec, std::atof(argv[++i])));
            }
        } else if (arg == "--contrast-report") {
            options.mode = Options::Mode::ContrastReport;
        } else if (arg == "--self-test") {
            options.mode = Options::Mode::SelfTest;
        } else if (arg == "--probe-switch-away") {
            options.mode = Options::Mode::SwitchAway;
            if (hasNext && argv[i + 1][0] != '-') options.switchAwaySec = std::max(0.5, std::atof(argv[++i]));
        } else if (arg == "--debug-record-on-open") {
            options.debugRecordOnOpen = true;
        } else if (arg == "--probe") {
            options.mode = Options::Mode::Probe;
        } else if (arg == "--config" && hasNext) {
            options.configPath = argv[++i];
        } else if (arg == "--version") {
            options.mode = Options::Mode::Version;
        } else if (arg == "--help" || arg == "-h") {
            options.mode = Options::Mode::Help;
        } else {
            std::fprintf(stderr, "知らない引数です: %s\n", arg.c_str());
            return false;
        }
    }
    if (options.configPath.empty()) options.configPath = defaultConfigPath();
    return true;
}

/**
 * 自動起動の状態を日本語にする（--print 用）。
 * @param autostart 状態
 * @return 文言
 */
const char* autostartName(Autostart autostart) {
    switch (autostart) {
        case Autostart::Enabled: return "オン（enabled）";
        case Autostart::Disabled: return "オフ（disabled）";
        case Autostart::Missing: return "ユニットファイルなし（not-found）";
        case Autostart::Unknown: break;
    }
    return "読めません";
}

/**
 * ノイズ除去の強さを短い日本語にする（ログ・--print 用）。
 * @param ns 値
 * @return 例:「判定の厳しさ 23%・余韻 500ms（ns_capture の id 53）」
 */
std::string describeNsParams(const NsParams& ns) {
    if (!ns.nodeKnown) return std::string(kNsNodeName) + " が見つかりません";
    char text[160];
    std::snprintf(text, sizeof(text), "判定の厳しさ %s・余韻 %s（%s の id %d）",
                  ns.vadKnown ? (std::to_string(static_cast<int>(std::lround(ns.vad))) + "%").c_str() : "?",
                  ns.graceKnown ? (std::to_string(static_cast<int>(std::lround(ns.grace))) + "ms").c_str() : "?",
                  kNsNodeName, ns.nodeId);
    return text;
}

/**
 * 一定の雑音を消す強さを短い日本語にする（ログ・--print 用）。
 * @param p 値
 * @return 例:「消す強さ 20 dB（frame_mic_denoise_capture の id 88）」
 */
std::string describeSteadyParams(const SteadyParams& p, NoiseMode mode) {
    const char* node = noisePluginNode(mode);
    if (!p.nodeKnown) return std::string(node) + " が見つかりません（" + kDenoiseServiceName + " が動いていない）";
    char text[160];
    std::snprintf(text, sizeof(text), "消す強さ %s（%s の id %d）",
                  p.dbKnown ? (std::to_string(static_cast<int>(std::lround(p.db))) + " dB").c_str() : "?", node,
                  p.nodeId);
    return text;
}

/**
 * 一定の雑音を消すの設定の値を日本語にする（ログ・--print 用）。
 * @param state 状態
 * @param onWord オンのときの言葉
 * @param offWord オフのときの言葉
 * @return 文言（設定が無いときは、Frame の再起動が要る旨）
 */
std::string steadyValueText(const MicState& state, const char* onWord, const char* offWord) {
    if (state.steadyKnown) return state.steady ? onWord : offWord;
    if (state.steadyMissing) return "設定がありません（入れたあと Frame を再起動すると使えます）";
    return "読めません";
}

/**
 * 自動音量調整の設定の値を日本語にする（ログ・--print 用）。
 * @param state 状態
 * @param onWord オンのときの言葉
 * @param offWord オフのときの言葉
 * @return 文言（設定が無いときは、Frame の再起動が要る旨）
 */
std::string gainValueText(const MicState& state, const char* onWord, const char* offWord) {
    if (state.gainKnown) return state.gain ? onWord : offWord;
    if (state.gainMissing) return "設定がありません（入れたあと Frame を再起動すると使えます。それまではオン）";
    return "読めません";
}

/**
 * 表示する状態が変わったときに、ログへ 1 行出す（外から変えられたときの追従をあとで確かめるため）。
 * @param state 状態
 */
void logState(const MicState& state) {
    const auto onOff = [](bool known, bool value) { return known ? (value ? "オン" : "オフ") : "?"; };
    const UiText& text = uiText(Language::En);
    const MicError error = state.writeError != MicError::None ? state.writeError : state.readError;
    const NsParams& ns = state.nsParams;
    std::fprintf(stderr,
                 "[マイク] 表示を更新: エコー除去 %s・自動音量調整 %s・ノイズ除去 %s（%s）・一定の雑音を消す %s（%s）・%s・%s・%s・自動起動 %s%s%s\n",
                 onOff(state.echoKnown, state.echo), gainValueText(state, "オン", "オフ").c_str(), onOff(state.nsKnown, state.ns),
                 describeNsParams(ns).c_str(), steadyValueText(state, "オン", "オフ").c_str(),
                 describeSteadyParams(state.steadyParams, state.noiseMode()).c_str(),
                 !state.linksKnown ? "使用中か不明" : (state.inUse ? "使用中" : "未使用"),
                 !state.muteKnown ? "ミュート不明" : (state.muted ? "ミュート中" : "ミュートなし"),
                 describeChain(state).c_str(), autostartName(state.autostart), error != MicError::None ? "・失敗: " : "",
                 errorText(error, text).c_str());
}

/**
 * 出口ごとの設定を短い日本語にする（--print 用）。
 * @param p 設定
 * @return 例:「エコー除去オン・自動音量調整オン・ノイズ除去オフ・23%/500ms・一定の雑音を消すオフ・20dB・頭切れ防止オフ（スピーカー、最後に使った日 2026-10-10）」
 */
std::string describeProfile(const OutputProfile& p) {
    char text[352];
    const NoiseMode mode = p.noiseMode();
    std::snprintf(text, sizeof(text),
                  "エコー除去%s・自動音量調整%s・ノイズ除去 %s・%.0f%%/%.0fms・FFT %.0fdB・頭切れ防止%s（%s、最後に使った日 %s）",
                  p.echo ? "オン" : "オフ", p.autoGain ? "オン" : "オフ", noiseModeName(mode), p.nsVad,
                  p.nsGrace, p.steadyDb, p.keepAwake ? "オン" : "オフ",
                  p.kind == OutputKind::Speaker ? "スピーカー" : "イヤホン", p.lastUsed.empty() ? "不明" : p.lastUsed.c_str());
    return text;
}

/**
 * 音の出口・マイクの一覧と、出口ごとに覚えている設定を書き出す（--print 用。読むだけで、設定ファイルは書かない）。
 * @param state 状態（devices）
 * @param config 設定ファイルの中身
 */
void printOutputs(const MicState& state, const Config& config) {
    const AudioDevices& d = state.devices;
    if (!d.known) std::printf("音の出口とマイク: 一覧を読めません（pw-dump）\n");
    std::printf("既定の出力（default.audio.sink）: %s → キー %s\n", d.defaultSinkName.empty() ? "（なし）" : d.defaultSinkName.c_str(),
                d.defaultOutputKey.empty() ? "（なし）" : d.defaultOutputKey.c_str());
    std::printf("既定の入力（default.audio.source）: %s → キー %s%s\n",
                d.defaultSourceName.empty() ? "（なし）" : d.defaultSourceName.c_str(),
                d.defaultInputKey.empty() ? "（なし）" : d.defaultInputKey.c_str(),
                d.defaultInputKey.empty() ? "" : (isBuiltinMic(d.defaultInputKey) ? "（Frame 内蔵マイク）" : "（外付けのマイク）"));
    std::printf("つながっている音の出口:\n");
    for (const AudioEndpoint& e : d.outputs) {
        std::printf("  %s %s  キー %s  既定にするノード %s（id %d）%s\n", e.key == d.defaultOutputKey ? "*" : " ",
                    e.name.c_str(), e.key.c_str(), e.nodeName.c_str(), e.nodeId,
                    isBuiltinSpeaker(e.key) ? "  Frame のスピーカー" : "");
    }
    std::printf("つながっているマイク:\n");
    for (const AudioEndpoint& e : d.inputs) {
        std::printf("  %s %s  キー %s  既定にするノード %s（id %d）%s\n", e.key == d.defaultInputKey ? "*" : " ",
                    e.name.c_str(), e.key.c_str(), e.nodeName.c_str(), e.nodeId, isBuiltinMic(e.key) ? "  Frame 内蔵" : "");
    }
    std::printf("出口ごとに覚えている設定（%s）:\n", config.outputsSaved ? "config.json の outputs" : "まだ無い。次の起動で今の設定を今の出口へ移す");
    for (const auto& entry : config.outputs) {
        std::printf("  %s %s（%s）: %s%s\n", entry.first == d.defaultOutputKey ? "*" : " ", entry.second.name.c_str(),
                    entry.first.c_str(), describeProfile(entry.second).c_str(),
                    d.findOutput(entry.first) != nullptr ? "" : "  いまはつながっていない");
    }
    if (!d.defaultOutputKey.empty() && config.outputs.count(d.defaultOutputKey) == 0) {
        if (config.outputsSaved) {
            const OutputProfile first = firstProfile(d.defaultOutputKey, "");
            std::printf("  今の出口はまだ覚えていません（常駐がこの出口を見つけると %s から始めます）\n",
                        describeProfile(first).c_str());
        } else {
            std::printf("  今の出口はまだ覚えていません（常駐が起動すると、今かかっている設定をこの出口の設定として移します）\n");
        }
    }
    // 常駐が聞こえない音を流す先（今の出口の頭切れ防止がオンで、Frame のスピーカー以外のとき）
    const std::string keepAwake = keepAwakeTarget(d, config.outputs);
    std::printf("音の頭切れを防ぐ（常駐が聞こえない音を流す先）: %s\n", keepAwake.empty() ? "流さない" : keepAwake.c_str());
}

/**
 * 状態を端末向けに書き出す（--print 用）。
 * @param state 状態
 */
void printState(const MicState& state) {
    const auto onOff = [](bool known, bool value) { return known ? (value ? "オン（true）" : "オフ（false）") : "読めません"; };
    std::printf("エコー除去 (%s): %s\n", kEchoCancelKey, onOff(state.echoKnown, state.echo));
    std::printf("エコー除去の自動音量調整 (%s): %s\n", kAutoGainKey, gainValueText(state, "オン（true）", "オフ（false）").c_str());
    if (state.gainKnown && !state.gain && state.echoKnown && state.echo && !state.ownEchoKnown) {
        std::printf("自動音量調整なしのエコー除去が動いていません（%s）。自動音量調整はオフです\n",
                    kDenoiseServiceName);
    }
    if (state.hasNoiseSelector) {
        std::printf("ノイズ除去 (%s): %s\n", kNoiseModeKey, noiseModeName(state.noiseMode()));
    } else {
        std::printf("ノイズ除去 (%s): %s\n", kNoiseSuppressionKey, onOff(state.nsKnown, state.ns));
        std::printf("FFT-Legacy (%s): %s\n", kSteadyNoiseKey, steadyValueText(state, "オン（true）", "オフ（false）").c_str());
    }
    std::printf("SteamOS RNN: %s\n", describeNsParams(state.nsParams).c_str());
    if (isFft(state.noiseMode()) || !state.hasNoiseSelector) {
        std::printf("FFT: %s\n", describeSteadyParams(state.steadyParams, state.noiseMode()).c_str());
    }
    if (state.echoKnown && state.nsKnown) {
        const bool custom = state.noiseMode() != NoiseMode::Off;
        const char* preset = custom ? "細かく調整した設定（どちらのプリセットとも違う）"
                                    : (state.echo ? "スピーカー" : "イヤホン");
        std::printf("プリセット: %s\n", preset);
    }
    std::printf("マイク: %s\n", !state.linksKnown ? "読めません" : (state.inUse ? "使用中" : "未使用"));
    std::printf("ミュート（既定のマイク、wpctl get-volume @DEFAULT_AUDIO_SOURCE@）: %s\n",
                !state.muteKnown ? "読めません" : (state.muted ? "ミュート中" : "ミュートなし"));
    std::printf("つながり: %s\n", describeChain(state).c_str());
    if (!state.users.empty()) {
        std::printf("マイクから音を取っているノード:");
        for (const auto& user : state.users) std::printf(" %s", user.c_str());
        std::printf("\n");
    }
    std::printf("SteamVR と一緒に起動 (%s): %s\n", kServiceName, autostartName(state.autostart));
    const UiText& text = uiText(Language::En);
    if (state.readError != MicError::None) std::printf("失敗: %s\n", errorText(state.readError, text).c_str());
    if (state.writeError != MicError::None) std::printf("失敗: %s\n", errorText(state.writeError, text).c_str());
    std::printf("-- pw-link -l のうちマイクの通り道 --\n%s", state.rawLinks.c_str());
}

/**
 * --print（と --set-*）: OpenVR なしで、書き込みをしてから今の状態を表示する。
 * @param options コマンドライン
 * @return 終了コード（書き込みか読み取りに失敗したら 1）
 */
int runPrint(const Options& options) {
    MicError writeError = MicError::None;
    for (const MicCommand& command : options.sets) {
        bool ok = false;
        switch (command.kind) {
            case MicCommand::Kind::SetEcho: ok = writeSetting(kEchoCancelKey, command.value); break;
            case MicCommand::Kind::SetGain: ok = writeSetting(kAutoGainKey, command.value); break;
            case MicCommand::Kind::SetNs: {
                const MicState now = readMicState(false);
                if (command.value || now.noiseMode() == NoiseMode::Valve) {
                    ok = writeNoiseMode(command.value ? NoiseMode::Valve : NoiseMode::Off, now) == MicError::None;
                } else {
                    ok = now.nsKnown;
                }
                break;
            }
            case MicCommand::Kind::SetAutostart: ok = writeAutostart(command.value); break;
            case MicCommand::Kind::SetNsParams: break;  // 下でまとめて扱う
            // --print からは使わない（常駐のパネルだけが使う）
            case MicCommand::Kind::SetNoiseMode:
            case MicCommand::Kind::SetSteadyDb:
            case MicCommand::Kind::ApplySettings:
            case MicCommand::Kind::SetMute:
            case MicCommand::Kind::SetDefaultOutput:
            case MicCommand::Kind::SetDefaultInput: break;
        }
        if (!ok) {
            writeError = command.kind == MicCommand::Kind::SetAutostart ? MicError::WriteAutostart
                         : command.kind == MicCommand::Kind::SetGain    ? MicError::WriteGain
                                                                        : MicError::WriteSettings;
            if (command.kind == MicCommand::Kind::SetGain) {
                std::fprintf(stderr, "[自動音量調整] 切り替えられませんでした（設定 %s が無いときは、Frame の再起動が要ります）\n",
                             kAutoGainKey);
            }
        }
    }
    if (options.setNsVad || options.setNsGrace) {
        // 指定しなかったほうは今の値のまま。その場でかけるだけで、設定ファイルには保存しない
        const NsParams now = readMicState(false).nsParams;
        const double vad = options.setNsVad ? options.nsVad : (now.vadKnown ? now.vad : kNsVadDefault);
        const double grace = options.setNsGrace ? options.nsGrace : (now.graceKnown ? now.grace : kNsGraceDefault);
        if (!now.nodeKnown || !writeNsParams(now.nodeId, vad, grace)) writeError = MicError::WriteNsParams;
    }
    if (options.setSteady) {
        const MicState now = readMicState(false);
        bool ok = now.nsKnown;
        if (!options.steady && !now.hasNoiseSelector) {
            // Clear the saved legacy flag even when the running tracker cannot use the filter yet.
            ok = writeSetting(kSteadyNoiseKey, false);
        } else if (options.steady || now.noiseMode() == NoiseMode::FftLegacy) {
            ok = writeNoiseMode(options.steady ? NoiseMode::FftLegacy : NoiseMode::Off, now) == MicError::None;
        }
        if (!ok) {
            writeError = MicError::WriteSteady;
            std::fprintf(stderr, "[一定の雑音] 切り替えられませんでした（設定 %s が無いときは、Frame の再起動が要ります）\n",
                         kSteadyNoiseKey);
        }
    }
    if (options.setSteadyDb) {
        // その場でかけるだけで、設定ファイルには保存しない
        const MicState state = readMicState(false);
        const NoiseMode mode = state.noiseMode();
        const SteadyParams now = readSteadyParams(isFft(mode) ? mode : NoiseMode::FftLegacy, state.liveNoise);
        if (!now.nodeKnown || !writeSteadyParams(now.nodeId, options.steadyDb, now.control)) {
            writeError = MicError::WriteSteadyDb;
            if (!now.nodeKnown) {
                std::fprintf(stderr, "[一定の雑音] %s が見つかりません（%s が動いていない）\n", kSteadyNodeName,
                             kDenoiseServiceName);
            }
        }
    }
    MicState state = readMicState();
    state.devices = readAudioDevices();
    state.writeError = writeError;
    printState(state);
    // 設定ファイルは読むだけ（--print は出口の設定を移したり、かけたりしない）
    printOutputs(state, loadConfigOrDefault(options.configPath));
    return (state.readError != MicError::None || writeError != MicError::None) ? 1 : 0;
}

// ダミーの音の出口とマイク（--dump-png・--self-test。名前は Frame で見た AB13X と、よくある機器の例）
constexpr const char* kFakeAb13xOut = "alsa_output.usb-Generic_AB13X_USB_Audio_202405280846-00.analog-stereo";
constexpr const char* kFakeAb13xIn = "alsa_input.usb-Generic_AB13X_USB_Audio_202405280846-00.analog-stereo";
constexpr const char* kFakeBluetooth = "bluez_output.AA_BB_CC_DD_EE_FF";

/**
 * ダミーの音の出口とマイクの一覧（Frame のスピーカー・AB13X・Bluetooth のイヤホンがつながっている）。
 * @param earphones 今の出口を AB13X にするか（false なら Frame のスピーカー）
 * @param externalMic 今のマイクを AB13X にするか
 * @return 一覧
 */
AudioDevices fakeDevices(bool earphones, bool externalMic) {
    AudioDevices d;
    d.known = d.defaultsKnown = true;
    d.outputs = {{kBuiltinSpeakerKey, "alsa_loopback_device.stereo.alsa_output.platform-sound.HiFi__Speaker__sink", 126,
                  "Built-in Audio", true},
                 {kFakeAb13xOut, kFakeAb13xOut, 65, "AB13X USB Audio", false},
                 {kFakeBluetooth, "bluez_output.AA_BB_CC_DD_EE_FF.1", 141, "WH-1000XM4", false}};
    d.inputs = {{kBuiltinMicKey, "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source", 69, "Built-in Audio", true},
                {kFakeAb13xIn, kFakeAb13xIn, 114, "AB13X USB Audio", false}};
    d.defaultOutputKey = earphones ? kFakeAb13xOut : kBuiltinSpeakerKey;
    d.defaultSinkName = d.findOutput(d.defaultOutputKey)->nodeName;
    d.defaultInputKey = externalMic ? kFakeAb13xIn : kBuiltinMicKey;
    d.defaultSourceName = d.findInput(d.defaultInputKey)->nodeName;
    return d;
}

/**
 * ダミーの出口ごとの設定（つながっている 3 つと、前に使った出口 past 個）。
 * @param past 前に使った出口の数
 * @return 出口ごとの設定
 */
std::map<std::string, OutputProfile> fakeProfiles(int past) {
    std::map<std::string, OutputProfile> outputs;
    OutputProfile speaker = firstProfile(kBuiltinSpeakerKey, "Built-in Audio");
    speaker.lastUsed = "2026-10-10";
    outputs[kBuiltinSpeakerKey] = speaker;
    OutputProfile ab13x = firstProfile(kFakeAb13xOut, "AB13X USB Audio");
    ab13x.lastUsed = "2026-10-10";
    outputs[kFakeAb13xOut] = ab13x;
    OutputProfile bluetooth = firstProfile(kFakeBluetooth, "WH-1000XM4");
    bluetooth.setNoiseMode(NoiseMode::Valve);
    bluetooth.lastUsed = "2026-10-09";
    outputs[kFakeBluetooth] = bluetooth;
    // 前に使った出口（いまはつながっていない）。日付の新しい順に並ぶ
    const struct {
        const char* key;
        const char* name;
        const char* date;
        bool ns;
    } examples[] = {
        {"bluez_output.11_22_33_44_55_66", "Galaxy Buds2 Pro", "2026-10-08", false},
        {"alsa_output.usb-Logitech_PRO_X_Wireless_Gaming_Headset-00.analog-stereo", "PRO X Wireless Gaming Headset",
         "2026-09-30", true},
        {"alsa_output.usb-Apple_USB-C_to_3.5mm_Headphone_Jack_Adapter-00.analog-stereo",
         "USB-C to 3.5mm Headphone Jack Adapter", "2026-09-12", false},
        {"bluez_output.77_88_99_AA_BB_CC", "AirPods Pro", "2026-09-03", false},
        {"bluez_output.DD_EE_FF_00_11_22", "Soundcore Liberty 4", "2026-08-21", true},
        {"alsa_output.usb-Creative_Sound_BlasterX_G1-00.analog-stereo", "Sound BlasterX G1", "2026-08-02", false},
    };
    for (int i = 0; i < past; ++i) {
        const auto& e = examples[i % 6];
        const std::string key = i < 6 ? std::string(e.key) : std::string(e.key) + "_" + std::to_string(i);
        OutputProfile p = firstProfile(key, i < 6 ? e.name : std::string(e.name) + " " + std::to_string(i / 6 + 1));
        p.setNoiseMode(noiseModeOf(e.ns, false));
        p.lastUsed = e.date;
        outputs[key] = p;
    }
    return outputs;
}

/**
 * 見た目の確認用のダミーの状態を作る。
 * @param options コマンドライン（--fake-*）
 * @return 状態
 */
MicState fakeState(const Options& options) {
    MicState state;
    if (options.fakeLoading) return state;
    const bool earphones = options.fakeOutput == "earphones";
    state.loaded = true;
    state.echoKnown = true;
    // --fake-echo を付けなければ、今の出口のプリセット（スピーカー = オン、イヤホン = オフ）に合わせる
    state.echo = options.fakeEchoGiven ? options.fakeEcho : !earphones;
    state.nsKnown = true;
    state.hasNoiseSelector = !options.fakeSteadyMissing;
    state.hasNoiseTrial = state.hasNoiseSelector;
    state.hasNoiseDeferral = state.hasNoiseSelector;
    if (state.hasNoiseSelector) {
        state.noiseModeMax = state.noiseTrialMax = static_cast<int>(NoiseMode::FftV3);
    }
    state.ns = options.fakeNs && !options.fakeSteady;  // パネルと同じく、2 つはどちらか 1 つ
    // 自動音量調整の設定が無い（0.4.0 からの再起動前）なら、一定の雑音を消すも無い扱い（parseSettingsList と同じ）
    state.steadyMissing = options.fakeSteadyMissing || options.fakeGainMissing;
    state.steadyKnown = !state.steadyMissing;
    state.steady = state.steadyKnown && options.fakeSteady;
    if (options.fakeNoiseMode && state.hasNoiseSelector) state.noiseSelection = static_cast<int>(*options.fakeNoiseMode);
    const NoiseMode mode = state.noiseMode();
    state.gainMissing = options.fakeGainMissing;
    state.gainKnown = !options.fakeGainMissing;
    state.gain = !state.gainKnown || options.fakeGain;
    state.devices = fakeDevices(earphones, options.fakeExternalMic);
    state.linksKnown = true;
    state.inUse = !options.fakeIdle;
    const bool frameCapture = state.inUse && !options.fakeExternalMic;
    if (checksNoiseRoute(mode)) {
        state.noiseRoute = options.fakeDenoiseStopped ? NoiseRoute::Unavailable
                                                    : frameCapture ? NoiseRoute::Active : NoiseRoute::Idle;
    }
    state.muteKnown = true;
    state.muted = options.fakeMuted;
    if (frameCapture) {
        // tracker と同じ: 使用中は EQ が必ず入り、エコー除去・ノイズ除去は設定しだい
        state.chain.push_back({ChainStage::Kind::Eq, "eq"});
        if (state.echo) {
            // 自動音量調整がオフで別プロセスが動いていれば、自動音量調整なしの方（tracker と同じ）
            const bool own = !state.gain && !options.fakeDenoiseStopped;
            state.chain.push_back({ChainStage::Kind::EchoCancel, own ? kOwnEchoStagePrefix : "echo_cancel"});
        }
        if (mode == NoiseMode::Valve) {
            state.chain.push_back({ChainStage::Kind::NoiseSuppression, "ns"});
        } else if (mode != NoiseMode::Off && !options.fakeDenoiseStopped) {
            constexpr std::string_view captureSuffix = "_capture";
            const std::string capture = noisePluginNode(mode);
            state.chain.push_back({ChainStage::Kind::SteadyNoise,
                                   capture.substr(0, capture.size() - captureSuffix.size())});
        }
    }
    state.autostart = options.fakeAutostart;
    state.nsParams.nodeKnown = true;
    state.nsParams.nodeId = 53;
    state.nsParams.vadKnown = true;
    state.nsParams.vad = options.fakeNsVad;
    state.nsParams.graceKnown = true;
    state.nsParams.grace = options.fakeNsGrace;
    // 別プロセスは、この版の tracker が動いてから（Frame を再起動してから）動く（install.sh）
    if (state.steadyKnown && state.gainKnown && mode != NoiseMode::XiphRnn && !options.fakeDenoiseStopped) {
        state.steadyParams.nodeKnown = true;
        state.steadyParams.nodeId = 88;
        state.steadyParams.dbKnown = true;
        state.steadyParams.db = options.fakeSteadyDb;
    }
    // 自動音量調整なしのエコー除去も同じプロセス（readMicState と同じく、自動音量オフ・エコー除去オンのときだけ読む）
    state.ownEchoKnown = state.gainKnown && !state.gain && state.echo && !options.fakeDenoiseStopped;
    const MicError error = options.fakeError;
    if (error == MicError::WriteSettings || error == MicError::WriteAutostart || error == MicError::WriteEcho ||
        error == MicError::WriteNs || error == MicError::WriteSteady || error == MicError::WriteGain ||
        error == MicError::WriteSteadyDb ||
        error == MicError::WriteMute || error == MicError::WriteMuteOn || error == MicError::WriteOutput ||
        error == MicError::WriteInput) {
        state.writeError = error;
    } else if (error != MicError::None) {
        state.readError = error;
        if (error == MicError::ReadSettings || error == MicError::NotInstalled) {
            state.echoKnown = false;
            state.nsKnown = false;
            state.steadyKnown = false;
            state.steadyMissing = false;
            state.gainKnown = false;
            state.gainMissing = false;
        }
        if (error == MicError::ReadLinks) {
            state.linksKnown = false;
            state.inUse = false;
            state.chain.clear();
        }
    }
    return state;
}

/**
 * 見た目の確認用のダミーの声のチェックの状態を作る。
 * @param options コマンドライン（--fake-recording・--fake-history など）
 * @return 状態（履歴の音声は無音、波形だけそれらしく作る）
 */
VoiceView fakeVoiceView(const Options& options) {
    VoiceView view;
    view.recording = options.fakeRecording;
    view.recordSec = 3.4;
    view.levelDb = -14.2f;
    view.error = options.fakeVoiceError;
    // 新しい順。録ったときの出口・マイク・設定をいろいろにして、聞き比べの様子にする（見本と同じ並び）
    const double lengths[] = {3.2, 5.0, 4.1, 2.4, 8.1};
    const NoiseMode modes[] = {NoiseMode::Valve, NoiseMode::Off, NoiseMode::Off, NoiseMode::XiphRnn, NoiseMode::FftV2};
    const bool speakers[] = {false, true, false, true, true};
    const bool externals[] = {false, false, true, false, false};
    const std::time_t now = std::time(nullptr);
    for (int i = 0; i < options.fakeHistory; ++i) {
        auto clip = std::make_shared<VoiceClip>();
        clip->number = static_cast<uint64_t>(options.fakeHistory - i);
        clip->id = clip->number;
        clip->recordedAt = now - 90 * (i + 1);
        clip->quickMode = i == 1;
        clip->echoKnown = i != 2 && i != 3;
        clip->echo = i != 1;
        clip->gain = i == 0;
        clip->noiseMode = modes[i];
        clip->noiseKnown = i != 2 && i != 3;
        if (i == 3) clip->selectedNoiseMode = modes[i];
        clip->outputKnown = true;
        clip->outputSpeaker = speakers[i];
        clip->outputName = speakers[i] ? "Built-in Audio" : "AB13X USB Audio";
        clip->inputKnown = i != 3;
        clip->externalMic = externals[i];
        clip->micName = "AB13X USB Audio";
        clip->nsParamsKnown = true;
        clip->nsVad = i == 3 ? 10.0 : kNsVadDefault;      // 4 件目は強さを変えて録った例
        clip->nsGrace = i == 3 ? 800.0 : kNsGraceDefault;
        clip->steadyDbKnown = true;
        clip->steadyDb = kSteadyDbDefault;
        clip->samples.assign(static_cast<size_t>(lengths[i] * kVoiceRate), 0);
        clip->wave.resize(kWaveBins);
        for (int b = 0; b < kWaveBins; ++b) {
            // 話し声らしく、ふくらみと切れ目のある包絡にする
            const double t = static_cast<double>(b) / kWaveBins;
            const double envelope = std::fabs(std::sin(t * (9 + i * 2))) * (0.35 + 0.65 * std::fabs(std::sin(t * 3.1 + i)));
            clip->wave[b] = static_cast<float>(0.02 + 0.5 * envelope * envelope);
        }
        clip->peakDb = -6.0f - i;
        view.clips.push_back(clip);
    }
    if (options.fakePlaying >= 0 && options.fakePlaying < static_cast<int>(view.clips.size())) {
        view.playing = true;
        view.playingId = view.clips[options.fakePlaying]->id;
        view.playSec = view.clips[options.fakePlaying]->seconds() * 0.4;
    }
    return view;
}

/**
 * 見た目の確認用のダミーの更新の状態を作る（--dump-png 用）。
 * @param options コマンドライン（--fake-update）
 * @return 状態
 */
frame_updater::UpdateStatus fakeUpdateStatus(const Options& options) {
    using frame_updater::UpdateState;
    frame_updater::UpdateStatus status;
    status.current = FRAME_MIC_TUNER_VERSION;
    const std::string& state = options.fakeUpdate;
    if (state == "uptodate") {
        status.state = UpdateState::UpToDate;
    } else if (state == "checking") {
        status.state = UpdateState::UpToDate;
        status.checking = true;
    } else if (state == "available") {
        status.state = UpdateState::Available;
        status.latest = "9.9.9";
        status.url = "https://github.com/" + std::string(kProjectRepository) + "/releases/tag/v9.9.9";
        status.installable = true;
    } else if (state == "manual") {
        status.state = UpdateState::Available;
        status.latest = "9.9.9";
        status.url = "https://github.com/" + std::string(kProjectRepository) + "/releases/tag/v9.9.9";
        status.installable = false;
        status.reason = "no-checksums";
    } else if (state == "installing") {
        status.state = UpdateState::Installing;
        status.step = "download";
        status.version = "9.9.9";
    } else if (state == "installed") {
        status.state = UpdateState::Installed;
        status.version = "9.9.9";
    } else if (state == "checkfailed") {
        status.state = UpdateState::CheckFailed;
        status.error = "network";
    } else if (state == "installfailed") {
        status.state = UpdateState::InstallFailed;
        status.error = "checksum-mismatch";
    } else {
        status.state = UpdateState::Unknown;  // "unknown" か、指定なし
    }
    return status;
}

/**
 * --dump-png / --thumbnail-png: OpenVR なしでパネル（とサムネイル）を描いて PNG に書き出す。
 * @param options コマンドライン
 * @return 終了コード
 */
int runDumpPng(const Options& options) {
    Config config = loadConfigOrDefault(options.configPath);
    if (!options.language.empty()) parseLanguage(options.language, config.language);
    if (!options.tab.empty()) config.tab = options.tab == "fine" ? PanelTab::Fine : PanelTab::Quick;
    FontSet fonts;
    fonts.load(kFontPath, kBoldFontPath);
    if (!options.pngPath.empty()) {
        // 設定ファイルは読むだけ（ダミーのときは出口ごとの設定もダミーにする。どちらも書かない）
        PanelModel model;
        if (options.fake) {
            model.state = fakeState(options);
            config.outputs = fakeProfiles(options.fakePastOutputs);
            config.outputsSaved = true;
            if (model.state.loaded) {
                // 今の出口の覚えた設定は、今かかっている値と同じにしておく（自動でかけたあとの状態）
                OutputProfile& active = config.outputs[model.state.devices.defaultOutputKey];
                active.echo = model.state.echo;
                active.autoGain = !model.state.gainKnown || model.state.gain;
                active.setNoiseMode(model.state.noiseMode());
                active.nsVad = model.state.nsParams.vad;
                active.nsGrace = model.state.nsParams.grace;
                active.steadyDb = options.fakeSteadyDb;
                model.activeOutputKey = model.state.devices.defaultOutputKey;
            }
        } else {
            model.state = readMicState();
            model.state.devices = readAudioDevices();
            model.activeOutputKey = model.state.devices.defaultOutputKey;
        }
        model.voice = fakeVoiceView(options);
        model.update = fakeUpdateStatus(options);
        model.updateNeedsRestart = options.fake ? model.update.state == frame_updater::UpdateState::Installed
                                                : panelUpdateNeedsRestart();
        if (options.fakeSwitched) {
            model.switchNotice = true;
            model.switchKey = model.activeOutputKey;
        }
        MicPanel panel(fonts);
        panel.showForPreview(options.view == "updates" ? PanelView::Updates : PanelView::Settings,
                             options.overlay == "output" ? PanelOverlay::OutputPicker
                             : options.overlay == "mic"  ? PanelOverlay::MicPicker
                                                         : PanelOverlay::None);
        if (options.fakeViewing == "ab13x") panel.setViewedOutputForPreview(kFakeAb13xOut);
        if (options.fakeViewing == "past") panel.setViewedOutputForPreview("bluez_output.11_22_33_44_55_66");
        if (!options.previewScroll.empty()) {
            panel.setListScrollForPreview(options.previewScroll == "end" ? 1e9 : std::atof(options.previewScroll.c_str()));
        }
        if (options.previewQuit) panel.armQuitForPreview();
        if (options.previewLanguageMenu && !options.previewNoiseMenu) panel.openLanguageMenuForPreview();
        if (options.previewDrag != PanelAction::None) panel.setDragForPreview(options.previewDrag, options.previewDragValue);
        if (options.previewUpdateConfirm) panel.armUpdateForPreview();
        panel.render(config, model);
        if (options.previewNoiseMenu) {
            double x = 0.0;
            double y = 0.0;
            if (!panel.buttonCenter(PanelAction::NoiseModeMenu, x, y)) {
                std::fprintf(stderr, "--preview-noise-menu requires Advanced Mode with the built-in microphone\n");
                return 2;
            }
            panel.pointerDown(x, y, 0.0);
            panel.pointerUp();
            panel.pointerLeave();
            panel.render(config, model);
        }
        if (!options.previewPressed.empty()) {
            // 押している見た目: 1 回描いてボタンの位置を知り、そこにポインターを置いて描き直す
            const std::string& p = options.previewPressed;
            const PanelAction action = p == "earphone" ? PanelAction::Earphone
                                       : p == "speaker" ? PanelAction::Speaker
                                       : p == "record"  ? PanelAction::Record
                                       : p == "mute"    ? PanelAction::MuteToggle
                                       : (p == "updates" || p == "apps") ? PanelAction::ShowUpdates
                                                        : PanelAction::None;
            double x = 0.0;
            double y = 0.0;
            if (panel.buttonCenter(action, x, y)) {
                panel.setPointerForPreview(x, y, true);
                panel.render(config, model);
            } else {
                std::fprintf(stderr, "--preview-pressed のボタンが見つかりません: %s\n", p.c_str());
            }
        }
        if (!panel.writePng(options.pngPath)) {
            std::fprintf(stderr, "PNG を書き出せませんでした: %s\n", options.pngPath.c_str());
            return 1;
        }
        std::printf("PNG を書き出しました: %s（%dx%d）\n", options.pngPath.c_str(), panel.width(), panel.height());
    }
    if (!options.thumbnailPngPath.empty()) {
        std::vector<uint8_t> rgba;
        renderThumbnail(options.thumbnailSize, rgba, options.thumbnailPngPath);
        std::printf("サムネイルを書き出しました: %s（%dx%d）\n", options.thumbnailPngPath.c_str(), options.thumbnailSize,
                    options.thumbnailSize);
    }
    return 0;
}

/**
 * pw-metadata -n filters の filter.smart.disabled を 1 行にまとめて表示する（--test-record 用）。
 * @param when いつの表示か
 */
void printFilterMetadata(const char* when) {
    const CommandResult result = runCommand({"pw-metadata", "-n", "filters"});
    std::string line;
    size_t pos = 0;
    while ((pos = result.out.find("id:", pos)) != std::string::npos) {
        const size_t end = result.out.find('\n', pos);
        const std::string entry = result.out.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        const size_t id = entry.find(' ');
        const size_t value = entry.find("value:'");
        if (id != std::string::npos && value != std::string::npos) {
            line += " " + entry.substr(0, id) + "=" + entry.substr(value + 7, entry.find('\'', value + 7) - value - 7);
        }
        pos = end == std::string::npos ? result.out.size() : end;
    }
    if (line.empty()) line = " （読めません: " + describeCommand({"pw-metadata", "-n", "filters"}, result) + "）";
    std::printf("  [%s] pw-metadata -n filters の filter.smart.disabled:%s\n", when, line.c_str());
}

/**
 * --test-record: OpenVR なしで、既定の入力から録音 → ピークと長さを表示 → メモリから既定の出力へ再生。
 * 音声はメモリの中だけで、ファイルにもログにも書かない。
 * @param options コマンドライン
 * @return 終了コード
 */
int runTestRecord(const Options& options) {
    MicState settings = readMicState(false);
    settings.devices = readAudioDevices();
    VoiceCheck voice;
    const double deadline = nowSeconds() + 5.0;
    while (!gStopRequested && nowSeconds() < deadline) {
        if (voice.prepareRecording(settings)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        settings = readMicState(false);
        settings.devices = readAudioDevices();
    }
    if (gStopRequested) return 1;
    std::printf("録ったときの設定: %s\n", describeChain(settings).c_str());
    printFilterMetadata("録音前");
    if (!voice.startRecording(settings)) {
        std::printf("録音を始められませんでした\n");
        return 1;
    }
    const double start = nowSeconds();
    bool checked = false;
    float loudest = -120.0f;
    int ticks = 0;
    while (!gStopRequested && voice.recording() && nowSeconds() - start < options.testRecordSec) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        voice.update();
        const VoiceView view = voice.view();
        loudest = std::max(loudest, view.levelDb);
        if (++ticks % 5 == 0) std::printf("  %.1f 秒: メーター %.1f dBFS\n", view.recordSec, view.levelDb);
        if (!checked && nowSeconds() - start > 1.2) {
            checked = true;
            printFilterMetadata("録音中");
            const MicState during = readMicState(false);
            std::printf("  [録音中] つながり: %s\n  [録音中] マイクから音を取っているノード:", describeChain(during).c_str());
            for (const auto& user : during.users) std::printf(" %s", user.c_str());
            std::printf("\n");
        }
    }
    voice.stopRecording();
    if (voice.clips().empty()) {
        std::printf("録れた音がありません（短すぎるか失敗）\n");
        voice.shutdown();
        return 1;
    }
    const VoiceClip& clip = *voice.clips().front();
    std::printf("録音: %.2f 秒（%zu サンプル・%d Hz・mono int16）・全体のピーク %.1f dBFS・メーターの最大 %.1f dBFS\n",
                clip.seconds(), clip.samples.size(), kVoiceRate, clip.peakDb, loudest);
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    printFilterMetadata("録音後 1.5 秒");

    if (!voice.play(clip.id)) {
        std::printf("再生を始められませんでした\n");
        voice.shutdown();
        return 1;
    }
    const double playStart = nowSeconds();
    double lastPos = 0.0;
    while (!gStopRequested && voice.playingId() != 0 && nowSeconds() - playStart < clip.seconds() + 5.0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        lastPos = std::max(lastPos, voice.view().playSec);
        voice.update();
    }
    std::printf("再生: %.2f 秒かかって終わりました（渡した位置 %.2f 秒）\n", nowSeconds() - playStart, lastPos);
    voice.shutdown();
    return 0;
}

/**
 * バーのドラッグを終わらせ、最後の値を返す（離したとき・タブを切り替えたとき・パネルを閉じたとき）。
 * 値を送って保存するのは呼び出し側。
 * @param panel パネル
 * @param vad 判定の厳しさ（%）の書き込み先
 * @param grace 余韻（ms）の書き込み先
 * @return ドラッグしていたら true
 */
bool finishDrag(MicPanel& panel, double& vad, double& grace) {
    if (!panel.dragging() || panel.dragAction() == PanelAction::SteadySlider) return false;
    panel.displayedNsValues(vad, grace);  // ドラッグ中のバーはその値、もう 1 本は表示していた値
    panel.endDrag();                      // ドラッグと押している見た目を終わらせる
    return true;
}

/**
 * 「消す強さ」のバーのドラッグを終わらせ、最後の値を返す（finishDrag と同じ。値を送って保存するのは呼び出し側）。
 * @param panel パネル
 * @param db 消す強さ（dB）の書き込み先
 * @return 消す強さのバーをドラッグしていたら true
 */
bool finishSteadyDrag(MicPanel& panel, double& db) {
    if (panel.dragAction() != PanelAction::SteadySlider) return false;
    db = panel.displayedSteadyDb();
    panel.endDrag();
    return true;
}

/**
 * --self-test: OpenVR も外部コマンドも使わずに、判定の関数を決まった入力で試す。
 * 自己修復のオーバーレイの判定（FindOverlay の結果の読み方）と、wpctl・pw-link・systemctl・pw-dump の出力の読み取り。
 * @return すべて合えば 0、1 つでも違えば 1
 */
int runSelfTest() {
    int failures = 0;
    int total = 0;
    /**
     * 1 つの確かめの結果を出す。
     * @param what 何を確かめたか
     * @param ok 合っていれば true
     */
    const auto expect = [&](const char* what, bool ok) {
        ++total;
        if (!ok) ++failures;
        std::printf("%s  %s\n", ok ? "合格  " : "不合格", what);
    };

    // 自己修復: FindOverlay の結果から、自分のオーバーレイがまだあるか
    expect("オーバーレイ: 見つかり、自分のハンドル → ある",
           judgeOverlay(true, 0x1234, 0x1234) == OverlayHealth::Alive);
    expect("オーバーレイ: 見つからない（UnknownOverlay）→ 消えている",
           judgeOverlay(false, 0, 0x1234) == OverlayHealth::Missing);
    expect("オーバーレイ: 見つかるが別のハンドル → 別のものがキーを持っている",
           judgeOverlay(true, 0x9999, 0x1234) == OverlayHealth::Replaced);
    expect("オーバーレイ: 自分がハンドルを持っていない（前の作り直しに失敗）→ 消えている扱いで作り直す",
           judgeOverlay(true, 0x9999, 0) == OverlayHealth::Missing);
    expect("オーバーレイ: 見つからず、ハンドルも無い → 消えている", judgeOverlay(false, 0, 0) == OverlayHealth::Missing);

    VrEvents inputs;
    inputs.addPointer({PointerInput::Type::Down});
    inputs.setPanelVisible(false);
    inputs.addPointer({PointerInput::Type::Down});
    expect("オーバーレイ: 非表示になった回のクリックを捨てる",
           inputs.panelWasHidden && inputs.pointer.empty() && !inputs.isPanelVisible(true));
    inputs.setPanelVisible(true);
    inputs.addPointer({PointerInput::Type::Down, 1.0, 2.0});
    expect("オーバーレイ: 同じ回で開き直しても、閉じたことを通知して新しいクリックだけを残す",
           inputs.panelWasHidden && inputs.isPanelVisible(true) && inputs.pointer.size() == 1 &&
               inputs.pointer.front().x == 1.0);
    inputs.setPanelVisible(true);
    expect("オーバーレイ: 表示の通知が重なっても、新しいクリックを残す", inputs.pointer.size() == 1);
    expect("オーバーレイ: 表示イベントがあっても実際に見えていなければ入力を処理しない",
           !inputs.isPanelVisible(false));
    expect("オーバーレイ: 表示イベントがなければ実際の表示状態を使う",
           VrEvents{}.isPanelVisible(true) && !VrEvents{}.isPanelVisible(false));

    // wpctl settings の出力
    bool value = false;
    expect("wpctl: 「Value: true (Saved: true)」→ true",
           parseSettingValue("Value: true (Saved: true)\n", value) && value);
    expect("wpctl: 「Setting '...' not found」→ 読めない",
           !parseSettingValue("Setting 'frame-mic.echo-cancel' not found\n", value));
    expect("wpctl: an invalid boolean is not accepted", !parseSettingValue("Value: truebroken\n", value));
    expect("wpctl: a missing value cannot come from the next setting",
           !parseSettingFromList("- Id: frame-mic.echo-cancel\n- Name: another-setting\n  Value: true\n",
                                 kEchoCancelKey, value));
    const std::string list =
        "Settings:\n\n- Id: frame-mic.echo-cancel\n  Value: false\t[Saved: false]\n\n"
        "- Id: frame-mic.noise-suppression\n  Default: false\n  Value: true\t[Saved: true]\n";
    bool echo = true;
    bool ns = false;
    expect("wpctl: 一覧からエコー除去 = false・ノイズ除去 = true",
           parseSettingFromList(list, kEchoCancelKey, echo) && !echo &&
               parseSettingFromList(list, kNoiseSuppressionKey, ns) && ns);
    {
        // 一定の雑音を消す: 一覧にある（入れて Frame を再起動した）とき・無い（再起動前）とき・切り替えの仕組みが無いとき
        std::string nameList = list;
        for (size_t at = nameList.find("- Id: "); at != std::string::npos; at = nameList.find("- Id: ", at + 1)) {
            nameList.replace(at, 6, "- Name: ");
        }
        MicState selectedNoise;
        parseSettingsList(nameList + "\n- Name: frame-mic.noise-mode\n  Default: 0\t[Min: 0, Max: 5]\n"
                                      "  Value: 5\t[Saved: 5]\n", selectedNoise);
        expect("Noise mode: read current value from older wpctl list format",
               selectedNoise.echoKnown && selectedNoise.nsKnown && selectedNoise.hasNoiseSelector &&
                   selectedNoise.noiseMode() == NoiseMode::XiphRnn && selectedNoise.noiseModeMax == 5);
        parseSettingsList(list + "\n- Id: frame-mic.noise-mode\n  Value: 6\t[Saved: 6]\n"
                               "\n- Id: frame-mic.noise-trial\n  Value: 6\n", selectedNoise);
        expect("Noise mode and trial recognize FFT-v3",
               selectedNoise.hasNoiseSelector && selectedNoise.hasNoiseTrial && selectedNoise.noiseMode() == NoiseMode::FftV3);
        parseSettingsList(list + "\n- Id: frame-mic.noise-mode\n  Value: 6\n"
                               "\n- Id: frame-mic.noise-deferred\n  Value: 6\n", selectedNoise);
        expect("A saved FFT-v3 selection can still be waiting for the recording to end",
               selectedNoise.hasNoiseDeferral && selectedNoise.noiseRoute == NoiseRoute::Deferred);
        parseSettingsList(list + "\n- Id: frame-mic.noise-mode\n  Value: 4\n"
                               "\n- Id: frame-mic.noise-deferred\n  Value: 6\n", selectedNoise);
        expect("An uncommitted FFT-v3 trial does not change the state of the saved FFT-v2 mode",
               selectedNoise.hasNoiseDeferral && selectedNoise.noiseMode() == NoiseMode::FftV2 &&
                   selectedNoise.noiseRoute != NoiseRoute::Deferred);
        const std::string steadyLine = "\n- Id: frame-mic.steady-noise\n  Default: false\n  Value: true\t[Saved: true]\n";
        const std::string gainOnLine = "\n- Id: frame-mic.auto-gain\n  Default: true\n  Value: true\t[Saved: true]\n";
        MicState withSteady;
        parseSettingsList(list + steadyLine + gainOnLine, withSteady);
        expect("wpctl: 一覧から一定の雑音を消す = true（設定がある）",
               withSteady.steadyKnown && withSteady.steady && !withSteady.steadyMissing &&
                   withSteady.readError == MicError::None && withSteady.nsKnown && withSteady.ns);
        MicState oldConfig;
        parseSettingsList(list, oldConfig);
        expect("wpctl: 一定の雑音を消すだけが無い（Frame の再起動前）→ 失敗にせず「再起動が要る」印",
               oldConfig.steadyMissing && !oldConfig.steadyKnown && !oldConfig.steady &&
                   oldConfig.readError == MicError::None && oldConfig.echoKnown && oldConfig.nsKnown);
        MicState none;
        parseSettingsList("Settings:\n\n- Id: device.restore-profile\n  Value: true\t[Saved: true]\n", none);
        expect("wpctl: エコー除去・ノイズ除去も無い → 切り替えの仕組みが入っていない（再起動の印は立てない）",
               none.readError == MicError::NotInstalled && !none.steadyMissing && !none.steadyKnown);
        // 自動音量調整: 一覧にある（オフ）とき・無い（Frame の再起動前。そのあいだ tracker は Valve のエコー除去 = オン）とき
        MicState withGain;
        parseSettingsList(list + "\n- Id: frame-mic.auto-gain\n  Default: true\n  Value: false\t[Saved: false]\n", withGain);
        expect("wpctl: 一覧から自動音量調整 = false（設定がある）",
               withGain.gainKnown && !withGain.gain && !withGain.gainMissing && withGain.readError == MicError::None);
        expect("wpctl: 自動音量調整が無い（Frame の再起動前）→ 失敗にせず「再起動が要る」印・値はオンのまま",
               oldConfig.gainMissing && !oldConfig.gainKnown && oldConfig.gain && oldConfig.readError == MicError::None);
        expect("wpctl: 切り替えの仕組みも無い → 自動音量調整の「再起動が要る」印は立てない", !none.gainMissing);
        // 0.4.0 から更新して再起動する前: 一定の雑音を消すは 0.4.0 の tracker が知っているが、サービスは止まっている
        MicState from040;
        parseSettingsList(list + steadyLine, from040);
        expect("wpctl: 一定の雑音を消すはあるが自動音量調整が無い（0.4.0 からの再起動前）→ 一定の雑音を消すも「再起動が要る」",
               from040.gainMissing && from040.steadyMissing && !from040.steadyKnown && !from040.steady &&
                   from040.readError == MicError::None);
        MicState from040Off;
        parseSettingsList(list + "\n- Id: frame-mic.steady-noise\n  Default: false\n  Value: false\t[Saved: false]\n",
                          from040Off);
        expect("wpctl: 0.4.0 で一定の雑音を消すをオンにしたまま → オフに書く印、オフなら印なし、再起動後は印なし",
               from040.steadyLeftOn && !from040Off.steadyLeftOn && from040Off.steadyMissing && !withSteady.steadyLeftOn);
    }

    {
        const std::string dump = R"([
            {"type":"PipeWire:Interface:Metadata","props":{"metadata.name":"persistent-sm-settings"},"metadata":[
                {"subject":0,"key":"frame-mic.noise-mode","value":3}]},
            {"type":"PipeWire:Interface:Metadata","props":{"metadata.name":"schema-sm-settings"},"metadata":[
                {"subject":0,"key":"frame-mic.echo-cancel","value":{"default":true}},
                {"subject":0,"key":"frame-mic.noise-suppression","value":{"default":true}},
                {"subject":0,"key":"frame-mic.auto-gain","value":{"default":true}},
                {"subject":0,"key":"frame-mic.noise-mode","value":{"max":6}},
                {"subject":0,"key":"frame-mic.noise-trial","value":{"max":6}},
                {"subject":0,"key":"frame-mic.noise-deferred","value":{"max":6}}]},
            {"type":"PipeWire:Interface:Metadata","props":{"metadata.name":"sm-settings"},"metadata":[
                {"subject":0,"key":"frame-mic.echo-cancel","value":true},
                {"subject":0,"key":"frame-mic.noise-suppression","value":false},
                {"subject":0,"key":"frame-mic.auto-gain","value":false},
                {"subject":0,"key":"frame-mic.noise-mode","value":6},
                {"subject":0,"key":"frame-mic.noise-trial","value":0},
                {"subject":0,"key":"frame-mic.noise-deferred","value":6}]}])";
        MicState snapshot;
        expect("PipeWire metadata: live values, schema bounds and deferred state",
               parseSettingsDump(dump, snapshot) && snapshot.readError == MicError::None && snapshot.echo &&
                   snapshot.nsKnown && !snapshot.ns && snapshot.gainKnown && !snapshot.gain &&
                   snapshot.noiseMode() == NoiseMode::FftV3 && snapshot.noiseRoute == NoiseRoute::Deferred &&
                   snapshot.noiseSchemaFor(NoiseMode::FftV3) == NoiseSchema::Supported);
        std::string incomplete = dump;
        const std::string gain = R"({"subject":0,"key":"frame-mic.auto-gain","value":false},)";
        incomplete.erase(incomplete.find(gain), gain.size());
        expect("PipeWire metadata: an advertised setting missing its live value invalidates the snapshot",
               !parseSettingsDump(incomplete, snapshot) && snapshot.gainKnown && !snapshot.gain);
        expect("PipeWire metadata: absent registries do not look like a missing installation",
               !parseSettingsDump("[]", snapshot));
        expect("PipeWire metadata: both ready registries without Frame keys confirm no settings installed",
               parseSettingsDump(R"([
                   {"type":"PipeWire:Interface:Metadata","props":{"metadata.name":"schema-sm-settings"},"metadata":[]},
                   {"type":"PipeWire:Interface:Metadata","props":{"metadata.name":"sm-settings"},"metadata":[]}])",
                   snapshot) && snapshot.readError == MicError::NotInstalled);

        SteadyParams params;
        params.nodeKnown = true;
        params.nodeId = 114;
        expect("FFT status identifies the selected plugin capture node",
               describeSteadyParams(params, NoiseMode::FftV2).find("frame_mic_fft_v2_capture") != std::string::npos &&
               describeSteadyParams(params, NoiseMode::FftV3).find("frame_mic_fft_v3_capture") != std::string::npos &&
               describeSteadyParams(params, NoiseMode::FftLegacy).find(kSteadyNodeName) != std::string::npos);
    }

    // systemctl --user is-enabled の出力
    expect("systemctl: not-found → ユニットファイルなし", parseAutostart("not-found\n") == Autostart::Missing);
    expect("systemctl: enabled → 有効", parseAutostart("enabled\n") == Autostart::Enabled);

    // pw-link -l の出力（イヤホン: EQ → 出力 → 録音アプリ）
    const std::string frameRecorderLink =
        "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source:capture_MONO\n"
        "  |-> pw-record:input_MONO\n";
    const std::string links =
        "alsa_input.platform-sound.HiFi__Mic__source:capture_FL\n"
        "  |-> eq_capture:input_FL\n"
        "eq_source:capture_MONO\n"
        "  |-> alsa_loopback_stream.alsa_input.platform-sound.HiFi__Mic__source:input_MONO\n";
    MicState state;
    parseLinks(links + frameRecorderLink, state);
    expect("pw-link: マイク → EQ → 出力、使用中",
           state.linksKnown && state.inUse && state.chain.size() == 1 &&
               state.chain[0].kind == ChainStage::Kind::Eq);

    // 既定のマイクが外付け（tracker はフィルターを入れない）で、アプリがそこから録っているとき（Frame で取ったもの）
    const std::string externalLinks =
        "alsa_input.platform-sound.HiFi__Mic__source:capture_FL\n"
        "  |-> alsa_loopback_stream.alsa_input.platform-sound.HiFi__Mic__source:input_FL\n"
        "alsa_input.usb-Samsung_USBC_Headset_20190816-00.mono-fallback:capture_MONO\n"
        "  |-> alsa_loopback_stream.alsa_input.usb-Samsung_USBC_Headset_20190816-00.mono-fallback:input_MONO\n"
        "alsa_loopback_device.alsa_input.usb-Samsung_USBC_Headset_20190816-00.mono-fallback:capture_MONO\n"
        "  |-> pw-record:input_MONO\n";
    MicState external;
    parseLinks(externalLinks, external);
    expect("pw-link: 外付けのマイクから録っている → フィルターなしでも使用中",
           external.linksKnown && external.inUse && external.chain.empty() && external.users.size() == 1);

    // 一定の雑音を消すが入っているとき（frame-mic-tracker.lua はアプリ寄りの最後に置く）
    const std::string steadyLinks =
        "alsa_input.platform-sound.HiFi__Mic__source:capture_FL\n"
        "  |-> eq_capture:input_FL\n"
        "eq_source:capture_MONO\n"
        "  |-> frame_mic_denoise_capture:input_MONO\n"
        "frame_mic_denoise_source:capture_MONO\n"
        "  |-> alsa_loopback_stream.alsa_input.platform-sound.HiFi__Mic__source:input_MONO\n";
    MicState steadyChain;
    parseLinks(steadyLinks, steadyChain);
    expect("pw-link: a prepared passive filter chain is idle without a recorder",
           steadyChain.linksKnown && !steadyChain.inUse && steadyChain.users.empty());
    parseLinks(steadyLinks + frameRecorderLink, steadyChain);
    expect("pw-link: マイク → EQ → 一定の雑音を消す → 出力（新しい段の種類）",
           steadyChain.linksKnown && steadyChain.inUse && steadyChain.chain.size() == 2 &&
               steadyChain.chain[0].kind == ChainStage::Kind::Eq &&
               steadyChain.chain[1].kind == ChainStage::Kind::SteadyNoise &&
               steadyChain.chain[1].name == "frame_mic_denoise" &&
               describeChain(steadyChain) == "マイク → EQ → fft-legacy → 出力");
    steadyChain.chain.back().name = "frame_mic_live_noise";
    expect("Shared filter: missing readback is not Off", describeChain(steadyChain) == "マイク → EQ → unknown → 出力");
    steadyChain.activeLiveNoise = NoiseMode::FftV2;
    expect("Shared filter: report the active DSP", describeChain(steadyChain) == "マイク → EQ → fft-v2 → 出力");

    // 自動音量調整オフのエコー除去（frame-mic-tracker.lua が Valve の echo_cancel の代わりに入れる）
    const std::string ownEchoLinks =
        "alsa_input.platform-sound.HiFi__Mic__source:capture_FL\n"
        "  |-> eq_capture:input_FL\n"
        "eq_source:capture_MONO\n"
        "  |-> frame_mic_ec_capture:input_MONO\n"
        "frame_mic_ec_source:capture_MONO\n"
        "  |-> alsa_loopback_stream.alsa_input.platform-sound.HiFi__Mic__source:input_MONO\n";
    MicState ownEcho;
    parseLinks(ownEchoLinks + frameRecorderLink, ownEcho);
    expect("pw-link: マイク → EQ → 自動音量調整オフのエコー除去 → 出力（エコー除去の段として数える）",
           ownEcho.inUse && ownEcho.chain.size() == 2 && ownEcho.chain[1].kind == ChainStage::Kind::EchoCancel &&
               ownEcho.chain[1].name == kOwnEchoStagePrefix);

    // 誰も録っていないとき（マイクから出力へ直接）
    const std::string idleLinks =
        "alsa_input.platform-sound.HiFi__Mic__source:capture_FL\n"
        "  |-> alsa_loopback_stream.alsa_input.platform-sound.HiFi__Mic__source:input_FL\n"
        "alsa_input.usb-Samsung_USBC_Headset_20190816-00.mono-fallback:capture_MONO\n"
        "  |-> alsa_loopback_stream.alsa_input.usb-Samsung_USBC_Headset_20190816-00.mono-fallback:input_MONO\n";
    MicState idle;
    parseLinks(idleLinks, idle);
    expect("pw-link: 誰も録っていない → 未使用", idle.linksKnown && !idle.inUse && idle.users.empty());
    parseLinks(idleLinks + "alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source:capture_MONO\n"
                          "  |-> frame-mic-tuner-capture-health:input_MONO\n", idle);
    expect("pw-link: the capture health probe is not a recorder", idle.linksKnown && !idle.inUse && idle.users.empty());

    {
        const std::string nodes = R"json(
            {"id":1,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"alsa_input.platform-sound.HiFi__Mic__source"}}},
            {"id":2,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"alsa_loopback_stream.alsa_input.platform-sound.HiFi__Mic__source"}}},
            {"id":3,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"alsa_loopback_device.alsa_input.platform-sound.HiFi__Mic__source","object.serial":301}}},
            {"id":4,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"recorder","media.class":"Stream/Input/Audio"}}})json";
        const std::string filter = R"json(,
            {"id":5,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"frame_mic_xiphrnn_capture","media.class":"Stream/Input/Audio","node.virtual":true}}},
            {"id":6,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"frame_mic_xiphrnn_source"}}})json";
        const auto link = [](int from, int to, const char* state = "active") {
            return ",{\"id\":" + std::to_string(from * 100 + to) +
                   ",\"type\":\"PipeWire:Interface:Link\",\"info\":{\"output-node-id\":" + std::to_string(from) +
                   ",\"input-node-id\":" + std::to_string(to) + ",\"state\":\"" + state + "\"}}";
        };
        const std::string graph = "[" + nodes + filter;
        {
            std::string stereo = graph;
            stereo.insert(stereo.find("\"props\"", stereo.find("\"id\":2")), "\"n-input-ports\":2,");
            stereo.insert(stereo.find("\"props\"", stereo.find("\"id\":6")), "\"n-output-ports\":2,");
            stereo += link(1, 5) + link(3, 4);
            const auto channel = [&](int output, int input, const char* state = "active") {
                auto edge = link(6, 2, state);
                edge.insert(edge.find("\"state\""), "\"output-port-id\":" + std::to_string(output) +
                            ",\"input-port-id\":" + std::to_string(input) + ",");
                return edge;
            };
            const auto left = channel(31, 41);
            const auto right = channel(32, 42);
            const auto valid = stereo + left + right + "]";
            expect("A stereo filter can feed a mono recorder through both loopback ports",
                   parseNoiseRoute(NoiseMode::XiphRnn, valid) == NoiseRoute::Active &&
                   parseRecordingNoiseMode(valid, 4) == NoiseMode::XiphRnn);
            for (const auto& partial : {left, right, left + channel(32, 42, "paused"),
                                        left + channel(32, 41), left + channel(31, 42)}) {
                const auto broken = stereo + partial + "]";
                expect("A missing, paused or duplicated stereo port cannot verify a recording",
                       parseNoiseRoute(NoiseMode::XiphRnn, broken) == NoiseRoute::Unfiltered &&
                       !parseRecordingNoiseMode(broken, 4));
            }
        }
        const std::string otherSources = R"json(,
            {"id":7,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"eq_capture","media.class":"Stream/Input/Audio","node.virtual":true,"node.link-group":"eq"}}},
            {"id":8,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"eq_source","node.link-group":"eq"}}},
            {"id":9,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"alsa_input.usb-mic","object.serial":901}}})json";
        expect("XiphRNN: a saved selection requires both filter nodes",
               parseNoiseRoute(NoiseMode::XiphRnn, "[" + nodes + link(1, 2) + link(3, 4) + "]") == NoiseRoute::Unavailable);
        expect("XiphRNN: available filter nodes alone leave the route idle",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + link(1, 2) + "]") == NoiseRoute::Idle);
        expect("XiphRNN: the complete passive path is prepared before a recorder opens",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + link(1, 5, "paused") + link(6, 2, "paused") + "]") ==
                   NoiseRoute::Prepared);
        const std::string warmPolicy = R"json(,{"id":10,"type":"PipeWire:Interface:Metadata","props":{"metadata.name":"filters"},
            "metadata":[{"subject":0,"key":"frame-mic.capture-warm","value":true}]})json";
        const std::string warmPath = graph + warmPolicy + link(1, 5) + link(6, 2);
        expect("XiphRNN: a requested warm route needs PCM as well as links",
               parseNoiseRoute(NoiseMode::XiphRnn, warmPath + "]") == NoiseRoute::Idle);
        const std::string warmProbe = R"json(,{"id":11,"type":"PipeWire:Interface:Node","info":{"state":"running","props":{
            "node.name":"frame-mic-tuner-capture-health","media.class":"Stream/Input/Audio","node.virtual":true,
            "frame-mic.capture-warm":true,"frame-mic.capture-health":"flowing"}}})json";
        expect("XiphRNN: flowing PCM from the public mic confirms a warm route without a recorder",
               parseNoiseRoute(NoiseMode::XiphRnn, warmPath + warmProbe + link(3, 11) + "]") == NoiseRoute::Prepared);
        expect("Noise off: an older warm tracker can confirm its raw path without custom modules",
               parseNoiseRoute(NoiseMode::Off, "[" + nodes + warmPolicy + warmProbe + link(1, 2) + link(3, 11) + "]") ==
                   NoiseRoute::Prepared);
        expect("XiphRNN: a warm route needs active upstream links",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + warmPolicy + warmProbe + link(1, 5, "paused") +
                   link(6, 2) + link(3, 11) + "]") == NoiseRoute::Idle);
        expect("XiphRNN: PCM from a disconnected probe does not confirm the warm route",
               parseNoiseRoute(NoiseMode::XiphRnn, warmPath + warmProbe + "]") == NoiseRoute::Idle);
        const auto certifiedWarmPath = [&](const std::string& epoch, const std::string& acknowledgement,
                                           const char* upstreamState = "active", const char* status = "ready") {
            std::string policy = warmPolicy;
            policy.insert(policy.rfind(']'), ",{\"subject\":0,\"key\":\"frame-mic.capture-epoch\",\"value\":\"" + epoch + "\"}");
            policy.insert(policy.rfind(']'), std::string(",{\"subject\":0,\"key\":\"frame-mic.capture-status\",\"value\":\"") +
                          status + "\"}");
            std::string probe = warmProbe;
            probe.insert(probe.find("}}}"), ",\"frame-mic.capture-epoch\":\"" + acknowledgement + "\"");
            return graph + policy + probe + link(1, 5, upstreamState) + link(6, 2) + link(3, 11) + "]";
        };
        const std::string epoch = "5/2/105,311,602";
        expect("XiphRNN: current links need an acknowledgement from the same epoch",
               parseNoiseRoute(NoiseMode::XiphRnn, certifiedWarmPath(epoch, epoch)) == NoiseRoute::Prepared &&
               parseNoiseRoute(NoiseMode::XiphRnn, certifiedWarmPath(epoch, "5/1/105,311,602")) == NoiseRoute::Idle &&
               parseNoiseRoute(NoiseMode::XiphRnn, certifiedWarmPath("pending", epoch)) == NoiseRoute::Idle);
        const std::string replaced = "5/2/106,311,602";
        expect("XiphRNN: even an acknowledged epoch expires when a link is replaced or stops",
               parseNoiseRoute(NoiseMode::XiphRnn, certifiedWarmPath(replaced, replaced)) == NoiseRoute::Idle &&
               parseNoiseRoute(NoiseMode::XiphRnn, certifiedWarmPath(epoch, epoch, "paused")) == NoiseRoute::Idle);
        expect("XiphRNN: an acknowledged probe alone can't certify a pending route",
               parseNoiseRoute(NoiseMode::XiphRnn, certifiedWarmPath(epoch, epoch, "active", "pending")) == NoiseRoute::Idle);
        expect("XiphRNN: a broken link never confirms an idle mode switch",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + link(1, 5, "paused") + link(6, 2, "error") + "]") ==
                   NoiseRoute::Idle);
        expect("XiphRNN: the active SteamOS loopback recording passes through the filter",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + link(1, 5) + link(6, 2) + link(3, 4) + "]") == NoiseRoute::Active);
        expect("XiphRNN: direct recording works when both filter links are active",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + link(1, 5) + link(6, 4) + "]") == NoiseRoute::Active);
        expect("XiphRNN: a raw or parallel loopback feed is unfiltered",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + link(1, 5) + link(6, 2) + link(1, 2) + link(3, 4) + "]") == NoiseRoute::Unfiltered);
        expect("XiphRNN: a paused filter input does not confirm the recording path",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + link(1, 5, "paused") + link(6, 4) + "]") == NoiseRoute::Unfiltered);
        const std::string runningRecorder = R"json(,{"id":15,"type":"PipeWire:Interface:Node","info":{"state":"running","props":
            {"node.name":"running-recorder","media.class":"Stream/Input/Audio"}}})json";
        expect("XiphRNN: a paused link on a running recorder is still reconnecting",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + runningRecorder + link(1, 2) + link(3, 15, "paused") + "]") ==
                   NoiseRoute::Unfiltered);
        const std::string pausedRecorder = R"json(,{"id":16,"type":"PipeWire:Interface:Node","info":{"state":"suspended","props":
            {"node.name":"paused-recorder","media.class":"Stream/Input/Audio"}}})json";
        expect("XiphRNN: a suspended recorder with a paused mic link leaves the route idle",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + pausedRecorder + link(1, 2) + link(3, 16, "paused") + "]") ==
                   NoiseRoute::Idle);
        const std::string idleTargeted = R"json(,{"id":10,"type":"PipeWire:Interface:Node","info":{"state":"suspended","props":
            {"node.name":"idle-targeted","media.class":"Stream/Input/Audio","target.object":"alsa_input.platform-sound.HiFi__Mic__source"}}})json";
        expect("XiphRNN: an unlinked suspended recorder can target the built-in mic without blocking the switch",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + idleTargeted + "]") == NoiseRoute::Idle);
        expect("XiphRNN: a running recorder with no link is still waiting for its input",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + runningRecorder + "]") == NoiseRoute::Unfiltered);
        const auto serialTargeted = [](const std::string& target) {
            return R"json(,{"id":17,"type":"PipeWire:Interface:Node","info":{"state":"running","props":
                {"node.name":"serial-targeted","media.class":"Stream/Input/Audio","target.object":)json" + target + "}}}";
        };
        expect("XiphRNN: a reconnecting recorder can target the Frame mic by serial",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + serialTargeted("301") + "]") == NoiseRoute::Unfiltered &&
               parseNoiseRoute(NoiseMode::XiphRnn, graph + serialTargeted("\"301\"") + "]") == NoiseRoute::Unfiltered);
        expect("XiphRNN: an unlinked recorder targeting a USB mic by serial leaves the Frame route idle",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + otherSources + serialTargeted("901") + "]") == NoiseRoute::Idle);
        expect("XiphRNN: confirm the Frame microphone through upstream filters",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + otherSources + link(1, 7) + link(8, 5) + link(6, 2) + link(3, 4) + "]") ==
                   NoiseRoute::Active);
        expect("XiphRNN: a non-Frame source routed through the filter is unverified",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + otherSources + link(9, 7) + link(8, 5) + link(6, 2) + link(3, 4) + "]") ==
                   NoiseRoute::Unfiltered);
        expect("XiphRNN: an unrelated external recording leaves the Frame route idle",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + otherSources + link(9, 4) + "]") == NoiseRoute::Idle);
        expect("XiphRNN: a paused Frame link does not count after a live switch to USB",
               parseNoiseRoute(NoiseMode::XiphRnn, graph + otherSources + runningRecorder +
                   link(3, 15, "paused") + link(9, 15) + "]") == NoiseRoute::Idle);
        const std::string fftFilter = R"json(,
            {"id":11,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"frame_mic_fft_v2_capture"}}},
            {"id":12,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"frame_mic_fft_v2_source"}}})json";
        expect("FFT-v2: require its own filter nodes before switching",
               parseNoiseRoute(NoiseMode::FftV2, graph + "]") == NoiseRoute::Unavailable);
        expect("FFT-v2: verify the linked filter instead of just the setting",
               parseNoiseRoute(NoiseMode::FftV2, graph + fftFilter + link(1, 11) + link(12, 2) + link(3, 4) + "]") ==
                   NoiseRoute::Active &&
               parseNoiseRoute(NoiseMode::FftV2, graph + fftFilter + link(1, 2) + link(3, 4) + "]") ==
                   NoiseRoute::Unfiltered);
        expect("FFT-v2: idle and paused recorders do not invalidate another app's filtered recording",
               parseNoiseRoute(NoiseMode::FftV2, graph + fftFilter + idleTargeted + pausedRecorder +
                   link(1, 11) + link(12, 2) + link(3, 4) + link(3, 16, "paused") + "]") == NoiseRoute::Active);
        const std::string secondRecorder = R"json(,{"id":40,"type":"PipeWire:Interface:Node","info":{"state":"running",
            "props":{"node.name":"second-recorder","media.class":"Stream/Input/Audio"}}})json";
        const std::string filteredFrame = graph + fftFilter + otherSources + link(1, 11) + link(12, 2) + link(3, 4);
        expect("FFT-v2: one complete recording confirms the shared filter while other apps reconnect",
               parseNoiseRoute(NoiseMode::FftV2, filteredFrame + runningRecorder + secondRecorder + link(8, 40) + "]") ==
                   NoiseRoute::Active);
        expect("FFT-v2: only a complete recording path can confirm the filter",
               parseNoiseRoute(NoiseMode::FftV2, filteredFrame + link(8, 4) + "]") == NoiseRoute::Unfiltered);
        expect("FFT-v2: a recorder directly using the raw mic leaves the shared filter idle",
               parseNoiseRoute(NoiseMode::FftV2, graph + fftFilter + link(1, 4) + "]") == NoiseRoute::Idle);
        const std::string fftV3Filter = R"json(,
            {"id":18,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"frame_mic_fft_v3_capture"}}},
            {"id":19,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"frame_mic_fft_v3_source"}}})json";
        const std::string fftV3Route = graph + fftFilter + fftV3Filter + link(1, 18) + link(19, 2) + link(3, 4) + "]";
        const std::string stackedFft = graph + fftFilter + fftV3Filter + link(1, 11) + link(12, 18) + link(19, 2) + link(3, 4) + "]";
        expect("FFT-v3 verifies its own route, with exactly one noise filter",
               parseNoiseRoute(NoiseMode::FftV3, filteredFrame + "]") == NoiseRoute::Unavailable &&
                   parseNoiseRoute(NoiseMode::FftV3, fftV3Route) == NoiseRoute::Active &&
                   parseNoiseRoute(NoiseMode::FftV2, fftV3Route) == NoiseRoute::Unfiltered &&
                   parseNoiseRoute(NoiseMode::FftV3, stackedFft) == NoiseRoute::Unfiltered &&
                   parseRecordingNoiseMode(fftV3Route, 4) == NoiseMode::FftV3);
        const std::string pendingFftV3 = R"json(,{"id":20,"type":"PipeWire:Interface:Metadata",
            "props":{"metadata.name":"sm-settings"},
            "metadata":[{"subject":0,"key":"frame-mic.noise-deferred","value":6}]})json";
        const std::string pendingFftV3Route = filteredFrame + fftV3Filter + pendingFftV3 + "]";
        expect("A deferred FFT-v3 switch preserves the recording's actual FFT-v2 route",
               parseNoiseRoute(NoiseMode::FftV3, pendingFftV3Route) == NoiseRoute::Deferred &&
                   parseNoiseRoute(NoiseMode::FftV2, pendingFftV3Route) == NoiseRoute::Active &&
                   parseNoiseRoute(NoiseMode::FftV3, filteredFrame + pendingFftV3 + "]") == NoiseRoute::Unavailable &&
                   parseRecordingNoiseMode(pendingFftV3Route, 4) == NoiseMode::FftV2);
        const std::string builtinRnn = R"json(,
            {"id":13,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"ns_capture"}}},
            {"id":14,"type":"PipeWire:Interface:Node","info":{"props":{"node.name":"ns_source"}}})json";
        expect("Voice Check: identify the recorder's active filter even when another filter is available",
               parseRecordingNoiseMode(graph + builtinRnn + link(1, 13) + link(14, 2) + link(3, 4) + "]", 4) ==
                   NoiseMode::Valve);
        expect("Voice Check: distinguish a raw route from an unverified route",
               parseRecordingNoiseMode(graph + link(1, 2) + link(3, 4) + "]", 4) == NoiseMode::Off &&
               !parseRecordingNoiseMode(graph + link(1, 5, "paused") + link(6, 4) + "]", 4));
        const auto pendingNoise = LiveNoiseRequest::make(static_cast<int>(NoiseMode::FftV2), 2);
        const LiveNoiseState previousNoise{(uint64_t{1} << 16) | (uint64_t{1} << 8)};
        const LiveNoiseState selectedNoise{(uint64_t{2} << 16) | (uint64_t{4} << 8)};
        const RecordingRoute previousRoute{NoiseMode::Off, {}, {}, true};
        const RecordingRoute selectedRoute{NoiseMode::FftV2, {}, {}, true};
        const auto newerRequest = LiveNoiseRequest::make(static_cast<int>(NoiseMode::FftV2), 3);
        expect("Voice Check: Record requires the selected live mode and its matching acknowledgement",
               !previousRoute.matchesRequestedNoise(NoiseMode::Off, pendingNoise, previousNoise) &&
               !previousRoute.matchesRequestedNoise(NoiseMode::FftV2, pendingNoise, previousNoise) &&
               !selectedRoute.matchesRequestedNoise(NoiseMode::FftV2, newerRequest, selectedNoise) &&
               selectedRoute.matchesRequestedNoise(NoiseMode::FftV2, pendingNoise, selectedNoise));
        const auto requestedXiph = LiveNoiseRequest::make(static_cast<int>(NoiseMode::XiphRnn), 3);
        const LiveNoiseState failedXiph{(uint64_t{3} << 16) | (uint64_t{5} << 12) | (uint64_t{4} << 8)};
        expect("Voice Check: a failed switch can record with the acknowledged healthy filter",
               selectedRoute.recordableNoise(NoiseMode::XiphRnn, requestedXiph, failedXiph) == NoiseMode::FftV2 &&
                   !selectedRoute.recordableNoise(NoiseMode::XiphRnn, requestedXiph, selectedNoise) &&
                   !selectedRoute.recordableNoise(NoiseMode::FftV2, requestedXiph, failedXiph));

        NoiseRouteNodes liveNodes;
        liveNodes["recorder"].recorder = true;
        liveNodes["usb"].name = "alsa_input.usb-mic";
        liveNodes["usb"].audioSource = true;
        liveNodes["frame"].name = "alsa_input.platform-sound.HiFi__Mic__source";
        liveNodes["frame"].audioSource = true;
        const NoiseRouteLink usbLink{"usb", "recorder", true};
        const NoiseRouteLink frameLink{"frame", "recorder", true};
        const auto external = traceRecordingRoute(liveNodes, {usbLink}, "recorder");
        const auto builtin = traceRecordingRoute(liveNodes, {frameLink}, "recorder");
        liveNodes["valve-capture"].name = "echo_cancel_capture";
        liveNodes["valve-source"].name = "echo_cancel_source";
        liveNodes["custom-capture"].name = "frame_mic_ec_capture";
        liveNodes["custom-source"].name = "frame_mic_ec_source";
        const auto valve = traceRecordingRoute(liveNodes,
            {{"frame", "valve-capture", true}, {"valve-source", "recorder", true}}, "recorder");
        const auto custom = traceRecordingRoute(liveNodes,
            {{"frame", "custom-capture", true}, {"custom-source", "recorder", true}}, "recorder");
        expect("Voice Check: echo and auto gain come from the linked echo canceller",
               builtin && builtin->echoMode == RecordingEchoMode::Off &&
                   valve && valve->echoMode == RecordingEchoMode::Valve &&
                   custom && custom->echoMode == RecordingEchoMode::NoAutoGain);
        liveNodes["rnn-capture"].name = liveNodes["idle-rnn-capture"].name = "ns_capture";
        liveNodes["rnn-source"].name = "ns_source";
        for (const char* id : {"rnn-capture", "idle-rnn-capture", "rnn-source"}) liveNodes[id].group = "rnn";
        const auto echoAndRnn = traceRecordingRoute(liveNodes,
            {{"frame", "valve-capture", true}, {"valve-source", "rnn-capture", true},
             {"frame", "idle-rnn-capture", false, true}, {"rnn-source", "recorder", true}}, "recorder");
        expect("Voice Check: identify RNN and echo through the active capture when another is paused",
               echoAndRnn && echoAndRnn->noiseMode == NoiseMode::Valve &&
                   echoAndRnn->echoMode == RecordingEchoMode::Valve);
        RecordingRouteHistory echoFallback;
        echoFallback.observe(custom);
        echoFallback.observe(valve);
        const auto mixedEcho = echoFallback.takeVerified();
        expect("Voice Check: falling back to Valve mid-clip leaves echo unknown and preserves verified noise mode",
               mixedEcho && !mixedEcho->echoMode && mixedEcho->noiseMode == NoiseMode::Off);
        RecordingRouteHistory history;
        history.observe(external);
        history.observe(builtin);
        history.observe(external);
        expect("Voice Check: switching input mid-clip invalidates the external bypass label",
               external && external->externalSource == "alsa_input.usb-mic" && !external->noiseMode &&
                   builtin && builtin->noiseMode == NoiseMode::Off && !history.takeVerified() &&
                   !traceRecordingRoute(liveNodes, {usbLink, frameLink}, "recorder"));
        RecordingRouteHistory stable;
        stable.observe(external);
        stable.observe(external);
        expect("Voice Check: a stable external input retains its bypass classification",
               stable.takeVerified() == external);
    }

    // pw-dump ns_capture の出力（ノードの id と、判定の厳しさ・余韻）
    // param 名に「)"」が入るので、区切り付きの生の文字列にする
    const std::string dump = R"json([{"id": 53, "type": "PipeWire:Interface:Node", "info": {
        "props": {"node.name": "ns_capture"},
        "params": {"Props": [{"volume": 1.0},
            {"params": ["noise_suppressor_mono:VAD Threshold (%)", 23.0,
                        "noise_suppressor_mono:VAD Grace Period (ms)", 500.0]}]}}}])json";
    const NsParams params = parseNsDump(dump);
    expect("pw-dump: ns_capture の id 53・23%・500ms",
           params.nodeKnown && params.nodeId == 53 && params.vadKnown && params.vad == 23.0 && params.graceKnown &&
               params.grace == 500.0);
    expect("ノイズ除去の強さ: 範囲外を丸める（150% → 99%、-5ms → 0ms、512ms → 510ms）",
           clampNsVad(150) == 99.0 && clampNsGrace(-5) == 0.0 && clampNsGrace(512) == 510.0);
    {
        // pw-dump frame_mic_denoise_capture の出力（ノードの id と消す強さ。contrib/denoise/frame-mic-denoise.conf の control）
        const std::string steadyDump = R"json([{"id": 88, "type": "PipeWire:Interface:Node", "info": {
            "props": {"node.name": "frame_mic_denoise_capture"},
            "params": {"Props": [{"volume": 1.0},
                {"params": ["denoise:Strength (dB)", 20.0]}]}}}])json";
        const SteadyParams steadyParams = parseSteadyDump(steadyDump);
        expect("pw-dump: frame_mic_denoise_capture の id 88・20 dB",
               steadyParams.nodeKnown && steadyParams.nodeId == 88 && steadyParams.dbKnown && steadyParams.db == 20.0);
        const auto steadyWithSerial = [](const char* serial) {
            return parseSteadyDump(std::string(R"([{"id":88,"info":{"props":{"node.name":"frame_mic_denoise_capture","object.serial":)") +
                                   serial + "}}}]");
        };
        const SteadyParams oldNode = steadyWithSerial("9007199254740992");
        const SteadyParams newNode = steadyWithSerial("9007199254740993");
        expect("一定の雑音を消す: id が同じでも object.serial が変われば別のノード",
               sameSteadyNode(oldNode, oldNode) && !sameSteadyNode(oldNode, newNode) && oldNode.nodeId == newNode.nodeId);
        expect("pw-dump: サービスが動いていない（[]）・ns_capture だけ → 一定の雑音を消すのノードは無い",
               !parseSteadyDump("[]\n").nodeKnown && !parseSteadyDump(dump).nodeKnown && !parseNsDump(steadyDump).nodeKnown);
        // pw-dump frame_mic_ec_source（自動音量調整なしのエコー除去。Props に LADSPA の control は無い）
        const std::string ownEchoDump = R"json([{"id": 40, "type": "PipeWire:Interface:Node", "info": {
            "props": {"node.name": "frame_mic_ec_source", "filter.smart.name": "frame-mic-tuner-ec-source"}}}])json";
        expect("pw-dump: frame_mic_ec_source があればある、[]・一定の雑音を消すのノードだけなら無い（nofail で読めなかったとき）",
               parseNodePresent(ownEchoDump, kOwnEchoNodeName) && !parseNodePresent("[]\n", kOwnEchoNodeName) &&
                   !parseNodePresent(steadyDump, kOwnEchoNodeName));
        expect("一定の雑音を消す強さ: 範囲外と端数を丸める（55 → 40、-3 → 0、12.4 → 12）",
               clampSteadyDb(55) == 40.0 && clampSteadyDb(-3) == 0.0 && clampSteadyDb(12.4) == 12.0);
        // 書いた値が読み返しに出ない（PipeWire 1.6、一度も動いていないフィルター）ときの扱いは、ノイズ除去と同じ
        SteadyHiddenWrite hidden = noteSteadyWrite(steadyParams, 88, 30);
        SteadyParams read = steadyParams;
        showHiddenSteady(read, hidden, 30);
        expect("一定の雑音を消す: 書いた直後の読み返しが前の値（20 dB）なら、書いた値（30 dB）を見せる",
               hidden.nodeId == 88 && hidden.staleDb == 20.0 && read.db == 30.0);
        expect("一定の雑音を消す: 隠れているノードには、読み返しと同じ強さでも書く・隠れていなければ同じなら書かない",
               needSteadyWrite(steadyParams, 20, true, hidden) &&
                   !needSteadyWrite(steadyParams, 20, true, SteadyHiddenWrite()) &&
                   needSteadyWrite(steadyParams, 25, true, SteadyHiddenWrite()));
        read = steadyParams;
        read.nodeId = 89;
        showHiddenSteady(read, hidden, 30);
        expect("一定の雑音を消す: サービスが起動し直した（ノードの id が変わった）ら、印を消して読んだ値を出す",
               hidden.nodeId < 0 && read.db == 20.0);
    }
    {
        // PipeWire 1.6: 一度も動いていないフィルターに書くと、読み返しは前の値（23% / 500ms）のまま
        NsHiddenWrite hidden = noteNsWrite(params, 53, 5, 70);
        expect("隠れた書き込み: 書いた直後の読み返しが前の値なら、隠れていると覚える",
               hidden.nodeId == 53 && hidden.staleVad == 23.0 && hidden.staleGrace == 500.0);
        expect("隠れた書き込み: 読み返しが書いた値と同じなら、隠れていない", noteNsWrite(params, 53, 23, 500).nodeId < 0);
        NsParams read = params;
        showHiddenNs(read, hidden, 5, 70);
        expect("隠れた書き込み: 前の値を読んだら、書いた値を見せる",
               read.vad == 5.0 && read.grace == 70.0 && hidden.nodeId == 53);
        showHiddenNs(read, hidden, 5, 70);
        expect("隠れた書き込み: 書いた値を読んだら（見せた値の写し・マイクを使い始めた）、そのまま", hidden.nodeId == 53);
        read = params;
        read.vad = 40.0;
        showHiddenNs(read, hidden, 5, 70);
        expect("隠れた書き込み: ほかの値を読んだら、読んだ値を出して印を消す", read.vad == 40.0 && hidden.nodeId < 0);
        hidden = noteNsWrite(params, 53, 5, 70);
        read = params;
        read.nodeId = 54;
        showHiddenNs(read, hidden, 5, 70);
        expect("隠れた書き込み: ノードが作り直されたら、印を消す", read.vad == 23.0 && hidden.nodeId < 0);
        expect("出口の設定をかける: 今と同じ強さなら書かない", !needNsWrite(params, 23, 500, true, hidden));
        hidden = noteNsWrite(params, 53, 5, 70);
        expect("出口の設定をかける: 書いた値が隠れているノードには、読み返しと同じ強さでも書く",
               needNsWrite(params, 23, 500, true, hidden));
    }

    // wpctl get-volume @DEFAULT_AUDIO_SOURCE@ の出力（ミュート）
    bool muted = true;
    expect("wpctl get-volume: 「Volume: 1.00」→ ミュートなし", parseMute("Volume: 1.00\n", muted) && !muted);
    muted = false;
    expect("wpctl get-volume: 「Volume: 1.00 [MUTED]」→ ミュート中", parseMute("Volume: 1.00 [MUTED]\n", muted) && muted);
    muted = false;
    expect("wpctl get-volume: 「Volume: 0.35 [MUTED]」（音量が 1 以外）→ ミュート中",
           parseMute("Volume: 0.35 [MUTED]\n", muted) && muted);
    muted = true;
    expect("wpctl get-volume: 不正な出力（空・エラー文・数字なし・知らない印）→ 読めない（値は変えない）",
           !parseMute("", muted) && !parseMute("Translate ID error: '@DEFAULT_AUDIO_SOURCE@' is not a valid ID\n", muted) &&
               !parseMute("Volume: \n", muted) && !parseMute("Volume: 1.00 [WHAT]\n", muted) && muted);

    // 設定ファイル: タブ（と言語・ノイズ除去の強さ）を保存して読み直すと同じになる（一時ファイルで試して消す）
    {
        char path[] = "/tmp/frame-mic-tuner-selftest-XXXXXX";
        const int fd = ::mkstemp(path);
        bool ok = fd >= 0;
        if (fd >= 0) ::close(fd);
        Config saved;
        saved.language = Language::En;
        saved.tab = PanelTab::Fine;
        saved.hasNsParams = true;
        saved.nsVad = 30;
        saved.nsGrace = 600;
        std::string error;
        std::vector<std::string> warnings;
        Config loaded;
        ok = ok && saveConfig(path, saved, error) && loadConfig(path, loaded, warnings, error);
        expect("設定ファイル: タブ「細かく調整」・English・30%/600ms を保存して読み直すと同じ",
               ok && loaded.tab == PanelTab::Fine && loaded.language == Language::En && loaded.hasNsParams &&
                   loaded.nsVad == 30 && loaded.nsGrace == 600 && warnings.empty());
        saved.tab = PanelTab::Quick;
        ok = saveConfig(path, saved, error) && loadConfig(path, loaded, warnings, error);
        expect("設定ファイル: タブ「かんたん」を保存して読み直すと同じ", ok && loaded.tab == PanelTab::Quick);
        ::unlink(path);
        Config fresh;
        expect("設定ファイル: タブが無いときは「かんたん」", fresh.tab == PanelTab::Quick);
    }

    // ---- パネル（OpenVR なしで描いて、当たり判定を試す） ----
    FontSet fonts;
    fonts.load(kFontPath, kBoldFontPath);

    // 文言の表: どの言語も、どのフィールドも空でない（表の並びの数の食い違いに気づく）
    for (const Language language : kLanguages) {
        const UiText& t = uiText(language);
        const char* const* field = reinterpret_cast<const char* const*>(&t);
        bool filled = true;
        for (size_t i = 0; i < sizeof(UiText) / sizeof(const char*); ++i) {
            filled = filled && field[i] != nullptr && field[i][0] != '\0';
        }
        const std::string what = std::string("文言の表: ") + languageCode(language) + " のどのフィールドも空でない";
        expect(what.c_str(), filled);
        expect("FFT-Experimental keeps the saved fft-v3 mode",
               t.nsModeFftV3 && std::string(t.nsModeFftV3) == "FFT-Experimental" &&
                   std::string(noiseModeName(NoiseMode::FftV3)) == "fft-v3");
        Language parsed = Language::En;
        expect((std::string("言語: ") + languageCode(language) + " を読み直すと同じ").c_str(),
               parseLanguage(languageCode(language), parsed) && parsed == language && languageEndonym(language)[0] != '\0');
    }

    /**
     * 読み込んだあとの、ふつうの状態（Frame のスピーカー・内蔵マイク・使用中・ノイズ除去の強さ 23%/500ms）。
     */
    const auto loadedModel = [](bool external) {
        PanelModel model;
        MicState& s = model.state;
        s.loaded = s.echoKnown = s.nsKnown = s.linksKnown = s.inUse = s.muteKnown = true;
        s.echo = true;
        s.nsParams.nodeKnown = s.nsParams.vadKnown = s.nsParams.graceKnown = true;
        s.nsParams.nodeId = 53;
        s.nsParams.vad = kNsVadDefault;
        s.nsParams.grace = kNsGraceDefault;
        s.devices = fakeDevices(false, external);
        model.activeOutputKey = s.devices.defaultOutputKey;
        return model;
    };

    {
        MicPanel panel(fonts);
        Config config;
        config.tab = PanelTab::Fine;
        PanelModel model = loadedModel(false);
        double x = 0.0;
        double y = 0.0;
        model.recordWaiting = true;
        panel.render(config, model);
        expect("Voice Check: a warming path can accept a Record request", panel.buttonCenter(PanelAction::Record, x, y, "start"));
        model.recordWaiting = false;
        panel.render(config, model);
        expect("Voice Check: a ready path can start recording", panel.buttonCenter(PanelAction::Record, x, y, "start"));
        model.recordWaiting = true;
        model.voice.recording = true;
        panel.render(config, model);
        expect("Voice Check: an active clip can still be stopped", panel.buttonCenter(PanelAction::Record, x, y, "stop"));
    }

    {
        MicPanel panel(fonts);
        Config config;
        PanelModel model = loadedModel(false);
        auto clip = std::make_shared<VoiceClip>();
        clip->id = 1;
        model.voice.clips = {clip};
        panel.render(config, model);
        panel.submitInputLayout();
        expect("Overlay: an uploaded frame cannot receive clicks before presentation", !panel.inputMatchesPresented(1.0));
        panel.presentInputLayout(1.0);
        expect("Overlay: the first presented recording row is actionable", panel.inputMatchesPresented(1.1));

        auto next = std::make_shared<VoiceClip>();
        next->id = 2;
        model.voice.clips.front() = next;
        panel.render(config, model);
        panel.submitInputLayout();
        expect("Overlay: a new clip in the same row cannot receive the old frame's click", !panel.inputMatchesPresented(1.9));
        panel.presentInputLayout(2.0);
        expect("Overlay: a queued click cannot act on a layout presented after it", !panel.inputMatchesPresented(1.9));
        panel.submitInputLayout();
        panel.presentInputLayout(2.2);
        expect("Overlay: drawing the same controls does not invalidate clicks", panel.inputMatchesPresented(2.1));
        panel.clearPresentedInput();
        expect("Overlay: a discarded panel's controls cannot receive clicks", !panel.inputMatchesPresented(2.3));
    }

    // バーのドラッグ: 細かく調整のタブで判定の厳しさのバーをつかんで動かし、タブを切り替える（= ドラッグを終わらせる）と、
    // 最後の値が返り、ドラッグは終わっている
    {
        MicPanel panel(fonts);
        Config config;
        config.tab = PanelTab::Fine;
        PanelModel model = loadedModel(false);
        model.state.ns = true;
        panel.render(config, model);
        double x = 0.0;
        double y = 0.0;
        const bool found = panel.trackCenter(PanelAction::NsVadSlider, x, y);
        const PanelHit hit = panel.pointerDown(x, y, 0.0);  // 溝の真ん中を押す → 50% 前後へ飛ぶ
        panel.pointerMove(x + 60, y);                        // 右へドラッグ
        const bool draggingBefore = panel.dragging();
        double vad = 0.0;
        double grace = 0.0;
        const bool finished = finishDrag(panel, vad, grace);
        expect("ドラッグ: 溝を押すとドラッグが始まる", found && hit.action == PanelAction::NsVadSlider && draggingBefore);
        expect("ドラッグ: タブの切り替えで終わらせると、最後の値（右へ動かした 60% 以上）と今の余韻が返る",
               finished && vad >= 60 && vad <= kNsVadMax && grace == kNsGraceDefault);
        expect("ドラッグ: 終わらせたあとはドラッグしていない", !panel.dragging());
        double again = 0.0;
        expect("ドラッグ: ドラッグしていなければ何も返さない", !finishDrag(panel, again, again));
        config.tab = PanelTab::Quick;
        panel.render(config, model);
        double qx = 0.0;
        double qy = 0.0;
        expect("タブ: かんたんのタブではバーを描かない", !panel.trackCenter(PanelAction::NsVadSlider, qx, qy));
    }

    // 音の頭切れを防ぐ: 音の出口を選ぶ画面の行のスイッチ（Frame のスピーカーの行には出さない）。細かく調整のタブには出さない
    {
        MicPanel panel(fonts);
        Config config;
        config.tab = PanelTab::Fine;
        config.outputs = fakeProfiles(3);
        config.outputsSaved = true;
        PanelModel model = loadedModel(false);
        model.state.devices = fakeDevices(true, false);  // 今の出口は AB13X（つながっている: スピーカー・AB13X・WH-1000XM4）
        model.activeOutputKey = model.state.devices.defaultOutputKey;
        model.state.echo = false;
        double x = 0.0;
        double y = 0.0;
        panel.render(config, model);
        expect("頭切れ防止: 細かく調整のタブには出さず、配置は前のまま（標準に戻すは y 514）",
               !panel.buttonCenter(PanelAction::KeepAwakeOn, x, y) && panel.buttonRect(PanelAction::NsReset).y == 514);

        panel.showForPreview(PanelView::Settings, PanelOverlay::OutputPicker);
        panel.render(config, model);
        const std::string past = "bluez_output.11_22_33_44_55_66";  // 前に使った出口の 1 つ目
        expect("頭切れ防止: Frame のスピーカーの行には出さない",
               !panel.buttonCenter(PanelAction::KeepAwakeOn, x, y, kBuiltinSpeakerKey) &&
                   !panel.buttonCenter(PanelAction::KeepAwakeOff, x, y, kBuiltinSpeakerKey));
        expect("頭切れ防止: USB の行（AB13X）・ほかのつながっている行・前に使った出口の行には出す",
               panel.buttonCenter(PanelAction::KeepAwakeOn, x, y, kFakeAb13xOut) &&
                   panel.buttonCenter(PanelAction::KeepAwakeOff, x, y, kFakeBluetooth) &&
                   panel.buttonCenter(PanelAction::KeepAwakeOn, x, y, past));

        // 押す: 一覧の中なので離したときに返す。行（設定を表示）ではなく、その出口のキー付きのスイッチの操作
        panel.buttonCenter(PanelAction::KeepAwakeOff, x, y, kFakeAb13xOut);
        const PanelHit down = panel.pointerDown(x, y, 0.0);
        const PanelHit up = panel.pointerUp();
        panel.buttonCenter(PanelAction::KeepAwakeOn, x, y, past);
        panel.pointerDown(x, y, 0.1);
        const PanelHit upPast = panel.pointerUp();
        expect("頭切れ防止: スイッチを押して離すと、その出口のキー付きの操作だけを返す（設定の表示にはしない）",
               down.action == PanelAction::None && up.action == PanelAction::KeepAwakeOff && up.key == kFakeAb13xOut &&
                   upPast.action == PanelAction::KeepAwakeOn && upPast.key == past &&
                   panel.overlay() == PanelOverlay::OutputPicker && panel.viewedOutputKey() == kFakeAb13xOut);

        // スクロール: スイッチを押したまま動かすとスクロールになり、離しても押したことにならない
        panel.buttonCenter(PanelAction::KeepAwakeOn, x, y, kFakeBluetooth);
        panel.pointerDown(x, y, 0.2);
        panel.pointerMove(x, y - 40);
        const PanelHit dragged = panel.pointerUp();
        expect("頭切れ防止: スイッチの上から一覧をドラッグしたら、押したことにならない", dragged.action == PanelAction::None);

        // 重ならない: スイッチは右のボタン（ここから音を出す・忘れる）の左に収まり、オンとオフは並ぶ
        panel.setListScrollForPreview(0);
        panel.render(config, model);
        const frame_ui::Rect on = panel.buttonRect(PanelAction::KeepAwakeOn, kFakeBluetooth);
        const frame_ui::Rect off = panel.buttonRect(PanelAction::KeepAwakeOff, kFakeBluetooth);
        const frame_ui::Rect use = panel.buttonRect(PanelAction::OutputUse, kFakeBluetooth);
        const frame_ui::Rect pastOff = panel.buttonRect(PanelAction::KeepAwakeOff, past);
        const frame_ui::Rect forget = panel.buttonRect(PanelAction::OutputForget, past);
        expect("頭切れ防止: スイッチは右のボタンと重ならない",
               on.w > 0 && off.w > 0 && use.w > 0 && forget.w > 0 && on.right() <= off.x && off.right() < use.x &&
                   on.y >= use.y - 8 && on.bottom() <= use.bottom() + 8 && pastOff.right() < forget.x);
    }

    // 更新: 「更新する」の 1 回目は確認の表示（「やめる」が出る）だけ、「やめる」で元に戻る。確認中に「更新する」で更新する
    {
        MicPanel panel(fonts);
        const Config config;
        PanelModel model = loadedModel(false);
        model.update.state = frame_updater::UpdateState::Available;
        model.update.current = "0.3.0";
        model.update.latest = "9.9.9";
        model.update.installable = true;
        panel.showForPreview(PanelView::Updates, PanelOverlay::None);
        double x = 0.0;
        double y = 0.0;
        panel.render(config, model);
        const bool noConfirmFirst = !panel.buttonCenter(PanelAction::UpdateConfirmNo, x, y);
        panel.buttonCenter(PanelAction::UpdateInstall, x, y);
        const PanelHit first = panel.pointerDown(x, y, 0.0);
        panel.pointerUp();
        panel.render(config, model);
        const bool confirmShown = panel.buttonCenter(PanelAction::UpdateConfirmNo, x, y);
        const PanelHit cancel = panel.pointerDown(x, y, 0.1);
        panel.pointerUp();
        panel.render(config, model);
        const bool confirmGone = !panel.buttonCenter(PanelAction::UpdateConfirmNo, x, y) &&
                                 panel.buttonCenter(PanelAction::UpdateInstall, x, y);
        expect("更新: 「更新する」の 1 回目は何も返さず「やめる」を出す",
               noConfirmFirst && first.action == PanelAction::None && confirmShown);
        expect("更新: 「やめる」を押すと何も返さず確認が消える", cancel.action == PanelAction::None && confirmGone);
        panel.pointerDown(x, y, 0.2);
        panel.pointerUp();
        panel.render(config, model);
        panel.buttonCenter(PanelAction::UpdateConfirmYes, x, y);
        const PanelHit second = panel.pointerDown(x, y, 0.3);
        expect("更新: 確認の「更新する」で UpdateConfirmYes を返す", second.action == PanelAction::UpdateConfirmYes);
        panel.pointerUp();

        model.updateNeedsRestart = true;  // GitHub's cached answer can still be Available.
        panel.render(config, model);
        expect("更新: ヘッドセットを再起動するまでは再度更新できない",
               !panel.buttonCenter(PanelAction::UpdateInstall, x, y) &&
                   !panel.buttonCenter(PanelAction::UpdateConfirmYes, x, y) &&
                   !panel.buttonCenter(PanelAction::UpdateDismiss, x, y));

        model.updateNeedsRestart = false;
        model.update.state = frame_updater::UpdateState::Installed;
        model.update.version = model.update.latest;
        panel.render(config, model);
        expect("更新: インストール後の再起動案内は閉じられない",
               !panel.buttonCenter(PanelAction::UpdateInstall, x, y) &&
                   !panel.buttonCenter(PanelAction::UpdateDismiss, x, y));

        model.update.state = frame_updater::UpdateState::InstallFailed;
        model.update.error = "install-failed";
        panel.render(config, model);
        expect("更新: 失敗したときは再試行できる", panel.buttonCenter(PanelAction::UpdateRetry, x, y));
    }

    // 言語: 足のドロップダウンを開くと選べて、もう一度押すと閉じる
    {
        MicPanel panel(fonts);
        Config config;
        PanelModel model = loadedModel(false);
        panel.render(config, model);
        double x = 0.0;
        double y = 0.0;
        const bool hasMenu = panel.buttonCenter(PanelAction::LanguageMenu, x, y);
        const PanelHit opened = panel.pointerDown(x, y, 0.0);
        panel.pointerUp();
        panel.render(config, model);
        double dx = 0.0;
        double dy = 0.0;
        const bool hasEnglish = panel.buttonCenter(PanelAction::LanguagePick, dx, dy, "en");
        const bool hasChinese = panel.buttonCenter(PanelAction::LanguagePick, dx, dy, "sc");
        bool hasRemovedLanguage = false;
        double unusedX = 0.0;
        double unusedY = 0.0;
        for (const char* code : {"ja", "de", "fr", "es", "it"}) {
            hasRemovedLanguage = panel.buttonCenter(PanelAction::LanguagePick, unusedX, unusedY, code) || hasRemovedLanguage;
        }
        const PanelHit picked = panel.pointerDown(dx, dy, 0.1);
        panel.pointerUp();
        panel.render(config, model);
        expect("言語: メニューには English と 简体中文 だけがあり、简体中文 を選べる",
               hasMenu && opened.action == PanelAction::None && hasEnglish && hasChinese && !hasRemovedLanguage &&
                   picked.action == PanelAction::LanguagePick && picked.key == "sc");
        panel.render(config, model);
        const bool closed = !panel.buttonCenter(PanelAction::LanguagePick, dx, dy, "sc");
        panel.buttonCenter(PanelAction::LanguageMenu, x, y);
        panel.pointerDown(x, y, 0.2);
        panel.pointerUp();
        panel.render(config, model);
        const bool reopened = panel.buttonCenter(PanelAction::LanguagePick, dx, dy, "sc");
        panel.buttonCenter(PanelAction::LanguageMenu, x, y);
        panel.pointerDown(x, y, 0.3);
        panel.pointerUp();
        panel.render(config, model);
        expect("言語: もう一度押すと一覧が閉じる", closed && reopened && !panel.buttonCenter(PanelAction::LanguagePick, dx, dy, "sc"));
    }

    // ミュート: 「ミュートする」「ミュートを解除」は同じ位置・同じ幅（どの言語でも）。確認なしの 1 回で返す。読めないときは押せない
    {
        MicPanel panel(fonts);
        Config config;
        PanelModel model = loadedModel(false);
        bool same = true;
        bool fits = true;
        bool appsSame = true;
        for (const Language language : kLanguages) {
            config.language = language;
            for (const bool muted : {false, true}) {
                model.state.muted = muted;
                panel.render(config, model);
                const frame_ui::Rect r = panel.buttonRect(PanelAction::MuteToggle);
                const frame_ui::Rect apps = panel.buttonRect(PanelAction::ShowUpdates);
                same = same && r.x == 324 && r.y == 22 && r.w == 220 && r.h == 56;
                fits = fits && apps.w > 0 && r.right() <= apps.x - 12;  // 右の「更新」に届かない
                appsSame = appsSame && panel.width() == 1400 && apps.x == 1164 && apps.y == 22 && apps.w == 208 && apps.h == 56;
            }
        }
        expect("ミュート: ボタンはミュートしてもしなくても同じ位置・幅（324, 22, 220×56）", same);
        expect("ミュート: どの言語でもボタンが「更新」に届かない", fits);
        expect("更新: パネルは幅 1400、ボタンは 1164, 22, 208×56", appsSame);
        double x = 0.0;
        double y = 0.0;
        panel.buttonCenter(PanelAction::MuteToggle, x, y);
        const PanelHit hit = panel.pointerDown(x, y, 0.0);
        panel.pointerUp();
        expect("ミュート: 確認なしの 1 回で MuteToggle を返す", hit.action == PanelAction::MuteToggle);
        model.state.muteKnown = false;
        panel.render(config, model);
        expect("ミュート: 読めていない間は押せない", panel.buttonRect(PanelAction::MuteToggle).w == 0);
        MicState other = model.state;
        other.muteKnown = true;
        MicState unmuted = other;
        unmuted.muted = !other.muted;
        expect("ミュート: 読めたかどうか・ミュートかどうかが変わると描き直す",
               !sameMicState(model.state, other) && !sameMicState(other, unmuted) && sameMicState(other, other));
    }

    {
        MicPanel panel(fonts);
        Config config;
        PanelModel model = loadedModel(false);
        model.state.devices.defaultOutputKey = model.activeOutputKey = kFakeBluetooth;
        model.state.devices.defaultSinkName = model.state.devices.findOutput(kFakeBluetooth)->nodeName;
        panel.showForPreview(PanelView::Settings, PanelOverlay::OutputPicker);
        panel.render(config, model);
        double x = 0, y = 0;
        const bool found = panel.buttonCenter(PanelAction::OutputUse, x, y, kBuiltinSpeakerKey);
        panel.pointerDown(x, y, 0.0);
        panel.pointerMove(x, y + 70);
        expect("Output picker: release outside the original button cancels", panel.pointerUp().action == PanelAction::None);
        const auto down = panel.pointerDown(x, y, 1.0);
        panel.pointerMove(x, y + 14);
        const auto up = panel.pointerUp();
        expect("Output picker: a single unscrollable speaker click tolerates controller drift",
               found && down.action == PanelAction::None && up.action == PanelAction::OutputUse &&
               up.key == kBuiltinSpeakerKey && panel.pointerUp().action == PanelAction::None);
    }

    // 音の出口を選ぶ画面: 後ろは押せない。行は離したときに返す（ドラッグならスクロールで、何も返さない）
    {
        MicPanel panel(fonts);
        Config config;
        config.outputs = fakeProfiles(6);
        config.outputsSaved = true;
        const PanelModel model = loadedModel(false);
        panel.showForPreview(PanelView::Settings, PanelOverlay::OutputPicker);
        panel.render(config, model);
        double x = 0.0;
        double y = 0.0;
        expect("出口の一覧: 重ねている間は後ろのボタン（タブ）を押せない", !panel.buttonCenter(PanelAction::TabQuick, x, y));
        expect("出口の一覧: つながっている出口に「ここから音を出す」、今の出口には出さない、前の出口に「忘れる」",
               panel.buttonCenter(PanelAction::OutputUse, x, y, kFakeAb13xOut) &&
                   !panel.buttonCenter(PanelAction::OutputUse, x, y, kBuiltinSpeakerKey) &&
                   panel.buttonCenter(PanelAction::OutputForget, x, y, "bluez_output.11_22_33_44_55_66"));
        const bool scrolled = panel.scroll(-1.0);  // スティックを下へ
        panel.render(config, model);
        const bool back = panel.scroll(100.0);       // いちばん上へ戻す
        panel.render(config, model);
        expect("出口の一覧: 入りきらないときはスティックでスクロールできる", scrolled && back && !panel.scroll(1.0));
        panel.buttonCenter(PanelAction::OutputView, x, y, kFakeAb13xOut);
        const PanelHit down = panel.pointerDown(x, y, 0.0);
        panel.pointerMove(x, y - 60);  // 押したまま上へ = 下へスクロール
        const PanelHit dragged = panel.pointerUp();
        expect("出口の一覧: 行を押したままドラッグするとスクロールで、行は選ばない",
               down.action == PanelAction::None && dragged.action == PanelAction::None &&
                   panel.overlay() == PanelOverlay::OutputPicker);
        panel.setListScrollForPreview(0);
        panel.render(config, model);
        panel.buttonCenter(PanelAction::OutputView, x, y, kFakeAb13xOut);
        panel.pointerDown(x, y, 1.0);
        const PanelHit picked = panel.pointerUp();
        panel.render(config, model);
        expect("出口の一覧: 行を押して離すと、その出口の設定を表示して閉じる",
               picked.action == PanelAction::OutputView && picked.key == kFakeAb13xOut &&
                   panel.overlay() == PanelOverlay::None && panel.viewedOutputKey() == kFakeAb13xOut &&
                   !panel.viewingActive());
        panel.resetView();
        panel.render(config, model);
        expect("出口の一覧: パネルを閉じたら今の出口の表示に戻る",
               panel.viewedOutputKey() == kBuiltinSpeakerKey && panel.viewingActive());
    }

    // 外付けのマイク: かんたん・細かく調整は使えず、「Frame 内蔵マイクに戻す」を出す。自動で切り替えた知らせは「元に戻す」を出す
    {
        MicPanel panel(fonts);
        Config config;
        panel.render(config, loadedModel(true));
        double x = 0.0;
        double y = 0.0;
        expect("外付けのマイク: タブは押せず、「Frame 内蔵マイクに戻す」を出す",
               !panel.buttonCenter(PanelAction::TabQuick, x, y) && panel.buttonCenter(PanelAction::UseBuiltinMic, x, y));
        PanelModel switched = loadedModel(false);
        switched.switchNotice = true;
        switched.switchKey = switched.activeOutputKey;
        panel.render(config, switched);
        expect("知らせ: 自動で切り替えたあとは「元に戻す」を出す", panel.buttonCenter(PanelAction::UndoSwitch, x, y));
    }

    // Noise mode selector, mode-specific sliders and upgrade states.
    {
        MicPanel panel(fonts);
        Config config;
        config.tab = PanelTab::Fine;
        PanelModel model = loadedModel(false);
        model.state.steadyKnown = true;
        model.state.hasNoiseSelector = true;
        model.state.hasNoiseTrial = true;
        model.state.hasNoiseDeferral = true;
        model.state.noiseModeMax = model.state.noiseTrialMax = 6;
        model.state.steadyParams.nodeKnown = model.state.steadyParams.dbKnown = true;
        model.state.steadyParams.nodeId = 88;
        model.state.steadyParams.db = kSteadyDbDefault;
        panel.render(config, model);
        double x = 0.0;
        double y = 0.0;
        const auto click = [&](MicPanel& subject, const PanelModel& current, PanelAction action) {
            const auto button = subject.buttonRect(action);
            const PanelHit hit = subject.pointerDown(button.x + button.w / 2, button.y + button.h / 2, 0.0);
            subject.pointerUp();
            subject.render(config, current);
            return hit;
        };
        const auto openModes = [&](MicPanel& subject, const PanelModel& current) {
            click(subject, current, PanelAction::NoiseModeMenu);
        };
        expect("Off shows a collapsed noise selector and the muted RNN controls",
               panel.buttonCenter(PanelAction::NoiseModeMenu, x, y) && !panel.buttonCenter(PanelAction::NoiseModePick, x, y) &&
                   panel.trackCenter(PanelAction::NsVadSlider, x, y) && !panel.trackCenter(PanelAction::SteadySlider, x, y) &&
                   panel.buttonRect(PanelAction::NsReset).y == 514);
        openModes(panel, model);
        bool allModesShown = true;
        double bottom = panel.buttonRect(PanelAction::NoiseModeMenu).bottom();
        for (NoiseMode choice : kNoiseModes) {
            const auto row = panel.buttonRect(PanelAction::NoiseModePick, noiseModeName(choice));
            allModesShown &= row.w > 0 && row.y >= bottom && row.x >= 50 && row.right() <= 666 && row.bottom() <= 674;
            bottom = row.bottom();
        }
        expect("Noise selector lists six modes in separate rows above the footer", allModesShown);
        expect("Open noise selector hides the sliders beneath its menu", !panel.trackCenter(PanelAction::NsVadSlider, x, y));
        panel.buttonCenter(PanelAction::NoiseModePick, x, y, noiseModeName(NoiseMode::FftV3));
        const PanelHit picked = panel.pointerDown(x, y, 0.0);
        panel.pointerUp();
        expect("Noise selector returns FFT-v3 when its row is picked",
               picked.action == PanelAction::NoiseModePick && picked.index == static_cast<int>(NoiseMode::FftV3));
        panel.render(config, model);
        expect("Noise selector closes after picking a mode", panel.buttonRect(PanelAction::NoiseModePick).w == 0);
        openModes(panel, model);
        panel.buttonCenter(PanelAction::TabQuick, x, y);
        const PanelHit outside = panel.pointerDown(x, y, 0.0);
        panel.pointerUp();
        panel.render(config, model);
        expect("Clicking outside dismisses the selector and consumes the click",
               outside.action == PanelAction::None && panel.buttonRect(PanelAction::NoiseModePick).w == 0);
        click(panel, model, PanelAction::LanguageMenu);
        const bool languageOpened = panel.buttonRect(PanelAction::LanguagePick).w > 0;
        const PanelHit noiseWhileLanguageOpen = click(panel, model, PanelAction::NoiseModeMenu);
        expect("The noise selector closes the language menu without opening a second menu",
               languageOpened && noiseWhileLanguageOpen.action == PanelAction::None &&
                   panel.buttonRect(PanelAction::LanguagePick).w == 0 && panel.buttonRect(PanelAction::NoiseModePick).w == 0);
        openModes(panel, model);
        const PanelHit languageWhileNoiseOpen = click(panel, model, PanelAction::LanguageMenu);
        expect("The language selector closes the noise menu without opening a second menu",
               languageWhileNoiseOpen.action == PanelAction::None &&
                   panel.buttonRect(PanelAction::LanguagePick).w == 0 && panel.buttonRect(PanelAction::NoiseModePick).w == 0);

        model.state.steady = true;
        panel.render(config, model);
        const frame_ui::Rect select = panel.buttonRect(PanelAction::NoiseModeMenu);
        const frame_ui::Rect reset = panel.buttonRect(PanelAction::SteadyReset);
        double sx = 0.0;
        double sy = 0.0;
        const bool steadyBar = panel.trackCenter(PanelAction::SteadySlider, sx, sy);
        expect("FFT-Legacy shows its strength slider and reset beneath the selector",
               steadyBar && !panel.trackCenter(PanelAction::NsVadSlider, x, y) && reset.y == 514 &&
                   !panel.buttonCenter(PanelAction::NsReset, x, y) && select.bottom() <= sy - 24 && reset.bottom() <= 568);
        // バーをドラッグして離す: 消す強さだけが返り、ノイズ除去のバーとしては終わらない
        panel.pointerDown(sx, sy, 1.0);  // 真ん中 → 20 dB 前後
        panel.pointerMove(sx + 400, sy);  // 右端まで → 40 dB
        double vad = 0.0;
        double grace = 0.0;
        double db = 0.0;
        const bool notNs = !finishDrag(panel, vad, grace);
        const bool finished = finishSteadyDrag(panel, db);
        expect("一定の雑音を消す: バーを右端までドラッグすると 40 dB、終わらせるとドラッグしていない",
               notNs && finished && db == kSteadyDbMax && !panel.dragging());
        panel.holdSteadyDb(12, 1e9);
        expect("一定の雑音を消す: 書いた直後は書いた値を出す", panel.displayedSteadyDb() == 12.0);

        // 設定がまだ無い（Frame の再起動前）: 「一定の雑音を消す」は押せない（ほかの 2 つは押せる）
        MicPanel fresh(fonts);
        PanelModel old = loadedModel(false);
        old.state.steadyMissing = true;
        fresh.render(config, old);
        openModes(fresh, old);
        expect("A legacy tracker leaves only Off and Built-in RNN selectable before restart",
               !fresh.buttonCenter(PanelAction::NoiseModePick, x, y, "fft-legacy") &&
                   !fresh.buttonCenter(PanelAction::NoiseModePick, x, y, "fft-v3") &&
                   fresh.buttonCenter(PanelAction::NoiseModePick, x, y, "steamos-rnn") &&
                   fresh.buttonCenter(PanelAction::NoiseModePick, x, y, "off"));
        const auto noiseSettings = [&](const std::string& modeMax, const std::string& trialMax, bool canDefer) {
            return list + "\n- Id: frame-mic.steady-noise\n  Value: false\n- Id: frame-mic.auto-gain\n  Value: true\n"
                "- Id: frame-mic.noise-mode\n  Default: 0\t[Min: 0, Max: " + modeMax + "]\n  Value: 1\n"
                "- Id: frame-mic.noise-trial\n  Default: 0\t[Min: 0, Max: " + trialMax + "]\n  Value: 0\n" +
                (canDefer ? "- Id: frame-mic.noise-deferred\n  Value: 0\n" : "");
        };
        MicPanel upgrade(fonts);
        PanelModel beforeRestart = model;
        parseSettingsList(noiseSettings("5", "5", false), beforeRestart.state);
        upgrade.render(config, beforeRestart);
        openModes(upgrade, beforeRestart);
        expect("An older numeric schema keeps FFT-v2 and XiphRNN selectable while waiting for FFT-v3 support",
               beforeRestart.state.noiseModeMax == 5 && beforeRestart.state.noiseTrialMax == 5 &&
                   upgrade.buttonCenter(PanelAction::NoiseModePick, x, y, "fft-v2") &&
                   upgrade.buttonCenter(PanelAction::NoiseModePick, x, y, "xiphrnn") &&
                   !upgrade.buttonCenter(PanelAction::NoiseModePick, x, y, "fft-v3") &&
                   writeNoiseMode(NoiseMode::FftV3, beforeRestart.state) == MicError::WriteNoiseNeedsRestart);
        parseSettingsList(noiseSettings("6", "6", false), beforeRestart.state);
        upgrade.render(config, beforeRestart);
        expect("A tracker that supports mode 6 still needs the new policy to switch without interrupting recordings",
               !upgrade.buttonCenter(PanelAction::NoiseModePick, x, y, "fft-v3") &&
                   writeNoiseMode(NoiseMode::FftV3, beforeRestart.state) == MicError::WriteNoiseNeedsRestart);
        parseSettingsList(noiseSettings("6", "5", true), beforeRestart.state);
        upgrade.render(config, beforeRestart);
        expect("An outdated trial limit prevents selecting FFT-v3",
               !upgrade.buttonCenter(PanelAction::NoiseModePick, x, y, "fft-v3") &&
                   writeNoiseMode(NoiseMode::FftV3, beforeRestart.state) == MicError::WriteNoiseNeedsRestart);
        parseSettingsList(noiseSettings("6", "?", true), beforeRestart.state);
        upgrade.render(config, beforeRestart);
        expect("An unreadable trial limit keeps FFT-v3 unavailable until settings can be read again",
               !beforeRestart.state.noiseTrialMax && !upgrade.buttonCenter(PanelAction::NoiseModePick, x, y, "fft-v3") &&
                   writeNoiseMode(NoiseMode::FftV3, beforeRestart.state) == MicError::WriteNoiseSchemaUnavailable);
        parseSettingsList(noiseSettings("6", "6", true), beforeRestart.state);
        upgrade.render(config, beforeRestart);
        expect("FFT-v3 becomes selectable once the running schema supports it",
               beforeRestart.state.noiseModeMax == 6 && beforeRestart.state.noiseTrialMax == 6 &&
                   upgrade.buttonCenter(PanelAction::NoiseModePick, x, y, "fft-v3"));
        bool advancedModesFit = true;
        for (const Language language : kLanguages) {
            config.language = language;
            for (const NoiseMode fft : {NoiseMode::FftLegacy, NoiseMode::FftV2, NoiseMode::FftV3}) {
                model.state.noiseSelection = static_cast<int>(fft);
                panel.render(config, model);
                const auto r = panel.buttonRect(PanelAction::SteadyReset);
                advancedModesFit &= panel.trackCenter(PanelAction::SteadySlider, x, y) &&
                                    r.w > 0 && r.x >= 50 && r.right() <= 666.5 && r.bottom() <= 568;
            }
            model.state.noiseSelection = static_cast<int>(NoiseMode::XiphRnn);
            panel.render(config, model);
            advancedModesFit &= !panel.trackCenter(PanelAction::SteadySlider, x, y) &&
                                !panel.trackCenter(PanelAction::NsVadSlider, x, y);
        }
        expect("FFT modes and XiphRNN show their own controls in both languages", advancedModesFit);
        expect("ノイズ除去の種類: 2 つの設定から決める（両方オンなら一定の雑音を消す）",
               noiseModeOf(true, true) == NoiseMode::FftLegacy && noiseModeOf(true, false) == NoiseMode::Valve &&
                   noiseModeOf(false, true) == NoiseMode::FftLegacy && noiseModeOf(false, false) == NoiseMode::Off);
        const MicCommand toSteady = MicCommand::noiseMode(NoiseMode::FftLegacy);
        const MicCommand toValve = MicCommand::noiseMode(NoiseMode::Valve);
        const MicCommand toOff = MicCommand::noiseMode(NoiseMode::Off);
        expect("ノイズ除去の種類: 切り替えの書き込みは 2 つが同時にオンにならない形（Steady = ns オフ、Valve = steady オフ）",
               toSteady.kind == MicCommand::Kind::SetNoiseMode && toSteady.mode == NoiseMode::FftLegacy &&
                   toValve.mode == NoiseMode::Valve && toOff.mode == NoiseMode::Off);
        MicState a = model.state;
        MicState b = a;
        b.steadyParams.db = 30;
        MicState c = a;
        c.steadyMissing = true;
        expect("一定の雑音を消す: 強さ・再起動の印が変わると描き直す", !sameMicState(a, b) && !sameMicState(a, c) && sameMicState(a, a));
    }

    // 音の出口: 一覧の読み取り（Frame で取った pw-dump・pw-metadata）・キー・出口ごとの設定のかけ方・設定ファイル
    outputSelfTests(expect);

    std::printf("%d 件中 %d 件が不合格\n", total, failures);
    return failures == 0 ? 0 : 1;
}

/**
 * install.sh が frame-update.sh を置いた場所（$XDG_DATA_HOME か ~/.local/share の下）。
 * @return パス
 */
std::string updateScriptPath() {
    const char* xdg = std::getenv("XDG_DATA_HOME");
    std::string base;
    if (xdg != nullptr && xdg[0] == '/') {
        base = xdg;
    } else {
        const char* home = std::getenv("HOME");
        base = std::string(home != nullptr ? home : ".") + "/.local/share";
    }
    return base + "/" + kUpdateAppName + "/frame-update.sh";
}

/**
 * 常駐のロックファイルのパス（$XDG_RUNTIME_DIR の下）。
 * @return パス
 */
std::string lockFilePath() {
    // Steam から・systemd から・SSH から起動しても同じ場所になるよう、XDG_RUNTIME_DIR が無ければ /run/user/<uid> を使う
    const char* runtime = std::getenv("XDG_RUNTIME_DIR");
    if (runtime != nullptr && runtime[0] != '\0') return std::string(runtime) + "/frame-mic-tuner.lock";
    const std::string userRuntime = "/run/user/" + std::to_string(::getuid());
    if (::access(userRuntime.c_str(), W_OK) == 0) return userRuntime + "/frame-mic-tuner.lock";
    return "/tmp/frame-mic-tuner-" + std::to_string(::getuid()) + ".lock";
}

/**
 * 常駐のロックを取る。取れたら自分の PID を書いて、ファイルを開いたままにする（終われば OS がロックを外す）。
 * 取れなければ、ロックを持っている常駐側の PID を返す。
 * @param lockFd 取れたときのファイル（開いたままにする）の書き込み先
 * @param holderPid 取れなかったときの、常駐側の PID の書き込み先（読めなければ 0）
 * @return ロックを取れた（またはロックを使えないので、そのまま起動してよい）なら true
 */
bool acquireInstanceLock(int& lockFd, pid_t& holderPid) {
    lockFd = -1;
    holderPid = 0;
    const std::string path = lockFilePath();
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        std::fprintf(stderr, "[起動] ロックファイル %s を開けないので、二重起動の確認をせずに起動します\n", path.c_str());
        return true;
    }
    if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
        const std::string pid = std::to_string(::getpid()) + "\n";
        if (::ftruncate(fd, 0) != 0 || ::pwrite(fd, pid.data(), pid.size(), 0) < 0) {
            std::fprintf(stderr, "[起動] ロックファイルに PID を書けませんでした\n");
        }
        lockFd = fd;
        return true;
    }
    // 常駐側がロックを取った直後で、まだ PID を書いていないことがあるので少し待って読み直す
    for (int attempt = 0; attempt < 10 && holderPid <= 0; ++attempt) {
        char buffer[32] = {};
        const ssize_t n = ::pread(fd, buffer, sizeof(buffer) - 1, 0);
        if (n > 0) holderPid = static_cast<pid_t>(std::atol(buffer));
        if (holderPid <= 0) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    ::close(fd);
    return false;
}

/**
 * このプロセスが systemd の frame-mic-tuner.service として起動されたか。
 * INVOCATION_ID だけでは決めない（Frame の Steam は steam.service で動いていて、＋から起動した子にも
 * INVOCATION_ID が引き継がれる）。自分の cgroup がこのサービスのものかで確かめる。
 * @return サービスとして起動されたなら true
 */
bool startedByOwnService() {
    const char* invocation = std::getenv("INVOCATION_ID");
    if (invocation == nullptr || invocation[0] == '\0') return false;
    std::ifstream cgroup("/proc/self/cgroup");
    std::string line;
    while (std::getline(cgroup, line)) {
        if (line.size() >= std::strlen("/frame-mic-tuner.service") &&
            line.compare(line.size() - std::strlen("/frame-mic-tuner.service"), std::string::npos,
                         "/frame-mic-tuner.service") == 0) {
            return true;
        }
    }
    return false;
}

/**
 * オーバーレイとして常駐する。SteamVR が無ければ数秒おきに待ち、終了の知らせで静かに終わる。
 * すでに常駐していれば、そちらにパネルを開くよう知らせてすぐ終わる（VR_Init はしない）。
 * @param options コマンドライン
 * @return 終了コード
 */
int runOverlay(const Options& options) {
    openlog("frame-mic-tuner", LOG_PID, LOG_USER);
    overlayDiagnostics = true;
    const bool fromService = startedByOwnService();
    int lockFd = -1;
    pid_t holderPid = 0;
    if (!acquireInstanceLock(lockFd, holderPid)) {
        // systemd（Restart=always）から起動されたのに常駐がいるときは、5 秒ごとにパネルが開き続けないよう
        // 知らせを送らずに、起動し直されない終了コードで静かに終わる
        if (fromService) {
            std::fprintf(stderr, "[起動] すでに常駐しています（PID %d）。サービスからの起動なので何もせずに終わります\n",
                         static_cast<int>(holderPid));
            return kExitCodeUserQuit;
        }
        if (holderPid > 0 && ::kill(holderPid, SIGUSR1) == 0) {
            std::fprintf(stderr, "[起動] すでに常駐しています（PID %d）。パネルを開いて終わります\n",
                         static_cast<int>(holderPid));
            return 0;
        }
        std::fprintf(stderr, "[起動] すでに常駐しているようですが、知らせを送れませんでした（PID %d）\n",
                     static_cast<int>(holderPid));
        return 1;
    }
    diagnosticLog(LOG_NOTICE, "event=overlay.start version=%s launcher=%s", FRAME_MIC_TUNER_VERSION,
                  fromService ? "service" : "direct");

    Config config = loadConfigOrDefault(options.configPath);
    FontSet fonts;
    fonts.load(kFontPath, kBoldFontPath);
    MicPanel panel(fonts);
    MicWorker worker;
    worker.start();
    // 保存したノイズ除去の強さがあれば、ノードが見つかりしだいかける（SteamOS は PipeWire の起動のたびに既定値に戻す）。
    // 出口ごとの設定が読めたら、そちら（OutputSync が今の出口の設定をかける）が優先する
    if (config.hasNsParams) worker.setDesiredNsParams(config.nsVad, config.nsGrace);
    // 音の出口ごとの設定: 起動したとき・出口が変わったときに、その出口の覚えた設定をかける（パネルを閉じていても）
    uint64_t captureSettingsTicket = 0;
    uint64_t inputSwitchTicket = 0;
    uint64_t noiseSwitchTicket = 0;
    OutputSync outputSync([&](const MicCommand& command) {
        const uint64_t ticket = worker.request(command);
        captureSettingsTicket = std::max(captureSettingsTicket, ticket);
        return ticket;
    });
    /**
     * 設定ファイルに保存する（失敗はログだけ）。
     */
    bool configPathRecorded = options.configPath == defaultConfigPath();
    const auto saveNow = [&]() {
        if (!configPathRecorded) {
            const std::string helper = audioPreferencesHelper();
            if (!helper.empty()) {
                const std::vector<std::string> argv = {helper, "--record-config", options.configPath};
                const CommandResult result = runCommand(argv, 3000);
                if (!result.ok()) {
                    std::fprintf(stderr, "[設定] %s\n", describeCommand(argv, result).c_str());
                    return;
                }
            }
            configPathRecorded = true;
        }
        std::string error;
        if (!saveConfig(options.configPath, config, error))
            diagnosticLog(LOG_WARNING, "event=config.save_failed detail=%s", error.c_str());
    };
    VoiceCheck voice;
    const auto builtinInput = [](const MicState& state) {
        const auto& devices = state.devices;
        return isBuiltinMic(devices.defaultInputKey.empty() ? devices.defaultSourceName : devices.defaultInputKey);
    };
    // 音の頭切れを防ぐ: USB のイヤホン変換などへ、聞こえない音を流し続ける（アプリが動いている間だけ。閉じている間も）
    KeepAwake keepAwake;
#ifdef FRAME_MIC_AUDIO_LAB
    LabOverlay vr(panel, voice);
#else
    VrOverlay vr;
#endif
    // 新しい版の確認・更新（vendor/frame-updater）。古い版から来て install-args が無いときの既定はオプションなし
    frame_updater::UpdaterConfig updaterConfig;
    updaterConfig.script = updateScriptPath();
    updaterConfig.app = kUpdateAppName;
    updaterConfig.repo = kProjectRepository;
    updaterConfig.currentVersion = FRAME_MIC_TUNER_VERSION;
    updaterConfig.assetPattern = kUpdateAssetPattern;
    frame_updater::UpdateChecker updater(updaterConfig);
    uint64_t drawnUpdateRevision = updater.revision();
    bool updateNeedsRestart = panelUpdateNeedsRestart();

    // SteamVR を待つ
    std::string lastMessage;
    while (!gStopRequested) {
        MicState audio;
        worker.snapshot(audio);
        if (audio.devices.defaultsKnown && audio.captureWarmRequired && builtinInput(audio)) {
            voice.prepareRecording(audio, audio.noiseMode(), true);
        } else {
            voice.cancelPreparation();
        }
        std::string message;
        const VrOverlay::ConnectResult result = vr.connect(panel.width(), panel.height(), message);
        if (result == VrOverlay::ConnectResult::Ok) break;
        if (message != lastMessage) {
            const bool waiting = result == VrOverlay::ConnectResult::NotRunning;
            diagnosticLog(waiting ? LOG_NOTICE : LOG_WARNING, "event=overlay.connect outcome=%s detail=%s",
                          waiting ? "waiting_for_steamvr" : "failed", message.c_str());
            lastMessage = message;
        }
        sleepInterruptible(3.0);
        if (gShowRequested) {
            gShowRequested = 0;
            std::fprintf(stderr, "[起動] パネルを開く知らせが来ましたが、SteamVR につながっていません\n");
        }
    }
    if (gStopRequested) {
        worker.stop();
        diagnosticLog(LOG_NOTICE, "event=overlay.stop reason=signal signal=%d stage=connecting", int(gStopRequested));
        if (lockFd >= 0) ::close(lockFd);
        return 0;
    }
    diagnosticLog(LOG_NOTICE, "event=overlay.connect outcome=connected");
    MicState state;
    uint64_t drawnVersion = worker.snapshot(state);
    bool recordPrepared = false;
    bool debugRecordPending = false;
    struct RecordRequest {
        double pressedAt;
        double deadline;
        bool quickMode;
        std::optional<NoiseMode> mode;
        uint64_t noiseTicket;
    };
    std::optional<RecordRequest> pendingRecord;
    std::optional<NoiseMode> pendingPanelNoise;
    const auto recordRouteReady = [&] {
        return state.devices.defaultsKnown && !state.devices.defaultSourceName.empty() &&
               state.writesDone >= inputSwitchTicket && (!builtinInput(state) || state.writesDone >= captureSettingsTicket);
    };
    const auto recordWaiting = [&] { return !recordPrepared || !recordRouteReady(); };
    if (outputSync.update(state, config, todayText())) saveNow();  // ワーカーが SteamVR を待つ間に読み終えていたとき
    /**
     * 今の状態からパネルに渡すものを作る。
     * @return 描くときに渡すもの
     */
    const auto makeModel = [&]() {
        PanelModel model;
        model.state = state;
        model.voice = voice.view();
        model.recordWaiting = pendingRecord.has_value();
        model.noiseSwitching = state.liveNoiseSwitching || (state.liveNoise && state.writesDone < noiseSwitchTicket);
        model.update = updater.status();
        model.updateNeedsRestart = updateNeedsRestart;
        model.activeOutputKey = outputSync.activeKey();
        model.switchNotice = outputSync.noticeApplied(state);
        model.switchKey = outputSync.notice().key;
        return model;
    };
    std::vector<uint8_t> thumbnail;
    renderThumbnail(kThumbnailSize, thumbnail);
    bool thumbnailPending = true;
    // 初めて開く前にも画像を用意する。転送待ちの間は CPU 側に最新の 1 枚だけを持つ。
    panel.render(config, makeModel());
    const auto& panelRgba = panel.toRgba();
    bool panelPending = true;

    double lastVoiceFrame = 0.0;
    // ノイズ除去の強さ: バーのドラッグ中は 100ms おきに最後の値だけ送り、離したときに必ず 1 回送って保存する
    double lastNsSendAt = -1.0;
    double sentVad = -1.0;
    double sentGrace = -1.0;
    int sentNsNode = -1;
    // 一定の雑音を消す強さも同じ（100ms おきに最後の値だけ、離したときに必ず 1 回送って保存する）
    double lastSteadySendAt = -1.0;
    double sentSteadyDb = -1.0;
    SteadyParams sentSteadyNode;
    bool dirty = true;
    bool wasVisible = false;
    bool firstSubmit = true;
    bool userQuit = false;
    const char* stopReason = "signal";
    // プリセット: 書き込みと読み直しが終わるまで（受付番号まで終わるまで）、押したカードを選択中の見た目で保つ
    uint64_t presetTicket = 0;
    /**
     * 表示している出口の設定を書き換えて保存する（パネルの操作。自動の切り替えの知らせは消す）。
     * 今の出口なら、前の版のキー（ns_vad_*）にも強さを写す。
     * @param change 書き換え
     */
    const auto changeViewedProfile = [&](const std::function<void(OutputProfile&)>& change) {
        outputSync.dismissNotice();
        const std::string key = panel.viewedOutputKey();
        if (key.empty()) return;
        bool created = false;
        OutputProfile& profile = ensureProfile(config, key, state.devices, created);
        change(profile);
        if (key == outputSync.activeKey()) {
            config.hasNsParams = true;
            config.nsVad = profile.nsVad;
            config.nsGrace = profile.nsGrace;
        }
        saveNow();
    };
    /**
     * 表示している出口が、今かけている出口か（そうなら書き込みもする。ほかの出口は覚えるだけ）。
     * @return 今の出口なら true
     */
    const auto viewingLive = [&]() {
        const std::string& key = panel.viewedOutputKey();
        return state.devices.defaultsKnown && !key.empty() && key == outputSync.activeKey() &&
               key == state.devices.defaultOutputKey;
    };
    const auto voiceOutputProfile = [&]() -> const OutputProfile* {
        const auto profile = config.outputs.find(state.devices.defaultOutputKey);
        return profile == config.outputs.end() ? nullptr : &profile->second;
    };
    const auto writeViewed = [&](MicCommand command) {
        const NoiseMode mode = command.mode;
        command.outputKey = panel.viewedOutputKey();
        const auto kind = command.kind;
        const uint64_t ticket = worker.request(std::move(command));
        if (ticket != 0 && (kind == MicCommand::Kind::SetNoiseMode || kind == MicCommand::Kind::ApplySettings)) {
            noiseSwitchTicket = ticket;
            pendingPanelNoise = mode;
            if (vr.panelVisible() && builtinInput(state))
                recordPrepared = voice.prepareRecording(state, mode, true, voiceOutputProfile());
        }
        if (ticket != 0 && (kind == MicCommand::Kind::ApplySettings || kind == MicCommand::Kind::SetEcho ||
                            kind == MicCommand::Kind::SetGain)) {
            captureSettingsTicket = ticket;
        }
        outputSync.noteWrite(ticket);
        return ticket;
    };
    /**
     * プリセットはエコー除去とノイズ除去だけを変更し、出口ごとの自動音量調整は維持する。
     * 今の出口なら、ワーカーがまとめて書いてから 1 回だけ読み直す。ノイズ除去のバーの値は変えない。
     * @param action Earphone か Speaker
     */
    const auto applyPreset = [&](PanelAction action) {
        const bool speaker = action == PanelAction::Speaker;
        std::fprintf(stderr, "[操作] %s（%s）\n",
                     speaker ? "スピーカー（エコー除去オン・ノイズ除去オフ）" : "イヤホン（エコー除去オフ・ノイズ除去オフ）",
                     viewingLive() ? "今の出口" : panel.viewedOutputKey().c_str());
        if (viewingLive()) {
            presetTicket = writeViewed(MicCommand::applySettings(speaker, std::nullopt, NoiseMode::Off, false, 0, 0, 0, false));
            panel.holdPreset(action, nowSeconds() + 8.0);  // 書き込みが詰まっても、8 秒で実際の値の表示に戻す
        }
        changeViewedProfile([speaker](OutputProfile& p) {
            p.echo = speaker;
            p.setNoiseMode(NoiseMode::Off);
        });
    };
    // Apply echo or gain to the viewed output and update the live route when it is active.
    const auto applyToggle = [&](PanelAction action) {
        if (action == PanelAction::EchoOn || action == PanelAction::EchoOff) {
            const bool on = action == PanelAction::EchoOn;
            std::fprintf(stderr, "[操作] エコー除去 %s（%s）\n", on ? "オン" : "オフ",
                         viewingLive() ? "今の出口" : panel.viewedOutputKey().c_str());
            if (viewingLive()) {
                MicCommand command {MicCommand::Kind::SetEcho};
                command.value = on;
                writeViewed(command);
            }
            changeViewedProfile([on](OutputProfile& p) { p.echo = on; });
            return;
        }
        if (action == PanelAction::GainOn || action == PanelAction::GainOff) {
            const bool on = action == PanelAction::GainOn;
            std::fprintf(stderr, "[操作] 自動音量調整 %s（%s）\n", on ? "オン" : "オフ",
                         viewingLive() ? "今の出口" : panel.viewedOutputKey().c_str());
            if (viewingLive()) {
                MicCommand command {MicCommand::Kind::SetGain};
                command.value = on;
                writeViewed(command);
            }
            changeViewedProfile([on](OutputProfile& p) { p.autoGain = on; });
            return;
        }
    };
    const auto selectNoiseMode = [&](NoiseMode mode) {
        std::fprintf(stderr, "[操作] ノイズ除去: %s（%s）\n", noiseModeName(mode),
                     viewingLive() ? "今の出口" : panel.viewedOutputKey().c_str());
        if ((checksNoiseRoute(mode) || state.liveNoise) && viewingLive()) {
            outputSync.dismissNotice();
            const auto profile = config.outputs.find(panel.viewedOutputKey());
            const double strength = profile == config.outputs.end() ? kSteadyDbDefault : profile->second.steadyDb;
            writeViewed(MicCommand::noiseMode(mode, strength));
            return;  // OutputSync saves the mode after the worker confirms it.
        }
        changeViewedProfile([&](OutputProfile& profile) {
            if (viewingLive()) writeViewed(MicCommand::noiseMode(mode, profile.steadyDb));
            profile.setNoiseMode(mode);
        });
    };
    /**
     * 出口の「頭切れを防ぐ」だけを切り替えて保存する（音の出口を選ぶ画面の行のスイッチ）。
     * マイクの設定・表示している出口・自動で切り替えた知らせには触らない。流す・止めるは、ループで毎回
     * keepAwakeTarget を見て合わせるので、今の出口ならその場で変わる。
     * @param key 出口のキー
     * @param on オンにするなら true
     */
    const auto setKeepAwake = [&](const std::string& key, bool on) {
        if (key.empty() || isBuiltinSpeaker(key)) return;
        bool created = false;
        OutputProfile& profile = ensureProfile(config, key, state.devices, created);
        if (profile.keepAwake == on && !created) return;
        profile.keepAwake = on;
        std::fprintf(stderr, "[操作] 音の頭切れを防ぐ %s（%s%s）\n", on ? "オン" : "オフ", key.c_str(),
                     key == outputSync.activeKey() ? "・今の出口" : "");
        saveNow();
    };
    /**
     * ノイズ除去の強さを変える。ドラッグ中だけ同じ値を省き、保存するときは今のノードに必ず書く。
     * @param vad 判定の厳しさ（%）
     * @param grace 余韻（ms）
     * @param save 出口の設定として保存するか（離したとき・標準に戻す）
     */
    const auto sendNsParams = [&](double vad, double grace, bool save) {
        vad = clampNsVad(vad);
        grace = clampNsGrace(grace);
        const int nodeId = state.nsParams.nodeId;
        if (viewingLive() && (save || vad != sentVad || grace != sentGrace || nodeId != sentNsNode)) {
            MicCommand command {MicCommand::Kind::SetNsParams};
            command.vad = vad;
            command.grace = grace;
            command.finalParams = save;
            if (writeViewed(command) != 0) {
                sentVad = vad;
                sentGrace = grace;
                sentNsNode = nodeId;
            }
            lastNsSendAt = nowSeconds();
        }
        panel.holdNsValues(vad, grace, nowSeconds() + 1.5);
        if (!save) return;
        changeViewedProfile([vad, grace](OutputProfile& p) {
            p.nsVad = vad;
            p.nsGrace = grace;
        });
        std::fprintf(stderr, "[ノイズ除去] 判定の厳しさ %.0f%%・余韻 %.0fms を保存しました（%s）\n", vad, grace,
                     viewingLive() ? "今の出口" : panel.viewedOutputKey().c_str());
    };
    /**
     * 一定の雑音を消す強さを変える（sendNsParams と同じ。今の出口ならワーカーに頼み、読み直しが追いつくまで表示を保つ）。
     * @param db 消す強さ（dB）
     * @param save 出口の設定として保存するか（離したとき・標準に戻す）
     */
    const auto sendSteadyDb = [&](double db, bool save) {
        db = clampSteadyDb(db);
        const SteadyParams& node = state.steadyParams;
        const bool nodeChanged = node.nodeKnown != sentSteadyNode.nodeKnown ||
                                 (node.nodeKnown && !sameSteadyNode(node, sentSteadyNode));
        if (viewingLive() && (save || db != sentSteadyDb || nodeChanged)) {
            MicCommand command {MicCommand::Kind::SetSteadyDb};
            command.steadyDb = db;
            command.finalParams = save;
            if (writeViewed(command) != 0) {
                sentSteadyDb = db;
                sentSteadyNode = node;
            }
            lastSteadySendAt = nowSeconds();
        }
        panel.holdSteadyDb(db, nowSeconds() + 1.5);
        if (!save) return;
        changeViewedProfile([db](OutputProfile& p) { p.steadyDb = db; });
        std::fprintf(stderr, "[一定の雑音] 消す強さ %.0f dB を保存しました（%s）\n", db,
                     viewingLive() ? "今の出口" : panel.viewedOutputKey().c_str());
    };
    /**
     * バーのドラッグを終わらせ、最後の値を送って保存する（どのバーでも。離したとき・タブの切り替え・パネルを閉じたとき）。
     * @return ドラッグしていたら true
     */
    const auto finishAnyDrag = [&]() {
        double vad = 0.0;
        double grace = 0.0;
        double db = 0.0;
        if (finishSteadyDrag(panel, db)) {
            sendSteadyDb(db, true);
            return true;
        }
        if (finishDrag(panel, vad, grace)) {
            sendNsParams(vad, grace, true);
            return true;
        }
        return false;
    };
    /**
     * タブを切り替えて保存する。バーをドラッグしていたら、先に最後の値を送って保存する。
     * @param tab 切り替え先
     */
    const auto switchTab = [&](PanelTab tab) {
        finishAnyDrag();
        if (config.tab == tab) return;
        config.tab = tab;
        std::fprintf(stderr, "[操作] タブ: %s\n", tab == PanelTab::Quick ? "かんたん" : "細かく調整");
        saveNow();
    };
    /**
     * 既定の出力か入力を切り替える（ワーカーが wpctl set-default して読み返す）。
     * @param output 出力なら true
     * @param key 出口・マイクのキー
     */
    const auto setDefault = [&](bool output, const std::string& key) {
        const AudioEndpoint* endpoint = output ? state.devices.findOutput(key) : state.devices.findInput(key);
        const char* kind = output ? "output" : "input";
        if (endpoint == nullptr || endpoint->nodeId < 0) {
            diagnosticLog(LOG_WARNING, "event=mic.default_request kind=%s outcome=missing key=%s", kind, key.c_str());
            return;
        }
        const uint64_t ticket = worker.request(MicCommand::setDefault(output, *endpoint));
        diagnosticLog(ticket ? LOG_NOTICE : LOG_WARNING, "event=mic.default_request kind=%s outcome=%s id=%d target=%s",
                      kind, ticket ? "queued" : "queue_full", endpoint->nodeId, endpoint->nodeName.c_str());
        if (output) captureSettingsTicket = std::max(captureSettingsTicket, ticket);
        else {
            pendingRecord.reset();
            inputSwitchTicket = std::max(inputSwitchTicket, ticket);
        }
    };
    const auto panelIsVisible = [&] { return vr.panelVisible(); };
    const auto recordMode = [&]() -> std::optional<NoiseMode> {
        if (!builtinInput(state)) return {};
        return pendingPanelNoise.value_or(state.noiseMode());
    };
    const auto tryStartVoiceRecording = [&](bool newRequest = false) {
        if (!pendingRecord || !recordRouteReady()) return;
        const auto mode = pendingRecord->mode ? pendingRecord->mode : recordMode();
        if (newRequest && mode)
            voice.prepareRecording(state, mode, true, voiceOutputProfile(), pendingRecord->pressedAt);
        if (voice.startRecording(state, pendingRecord->quickMode, panelIsVisible, mode,
                                 voiceOutputProfile(), pendingRecord->pressedAt)) {
            pendingRecord.reset();
            dirty = true;
        }
    };
    /**
     * パネルのボタンの操作を実行する（押したとき・一覧の中は離したとき）。
     * @param hit 押されたボタン
     */
    const auto handleHit = [&](const PanelHit& hit, double occurredAt = 0.0) {
        const PanelAction action = hit.action;
        switch (action) {
            case PanelAction::None:
            case PanelAction::ShowUpdates:
            case PanelAction::ShowSettings:      // 画面・重ねた画面の切り替えはパネルの中だけ
            case PanelAction::CloseOverlay:
            case PanelAction::NoiseModeMenu:
            case PanelAction::UpdateInstall:     // 1 回目は確認の表示（パネルの中）
            case PanelAction::UpdateConfirmNo:
            case PanelAction::NsVadSlider:       // バーはドラッグのたびに下で送る
            case PanelAction::NsGraceSlider:
            case PanelAction::SteadySlider: break;
            case PanelAction::Quit:
                std::fprintf(stderr, "[VR] パネルの「終了」で終了します\n");
                userQuit = true;
                break;
            case PanelAction::MuteToggle: {
                if (!state.muteKnown) break;
                const bool muted = hit.key == "mute";
                std::fprintf(stderr, "[操作] %s\n", muted ? "ミュートする" : "ミュートを解除");
                MicCommand command {MicCommand::Kind::SetMute};
                command.value = muted;
                worker.request(command);
                break;
            }
            case PanelAction::OpenOutputPicker:
            case PanelAction::OpenMicPicker: worker.refreshDevicesNow(); break;  // 一覧をすぐ読み直す
            case PanelAction::TabQuick:
            case PanelAction::TabFine: switchTab(action == PanelAction::TabQuick ? PanelTab::Quick : PanelTab::Fine); break;
            case PanelAction::Earphone:
            case PanelAction::Speaker: applyPreset(action); break;
            case PanelAction::EchoOn:
            case PanelAction::EchoOff:
            case PanelAction::GainOn:
            case PanelAction::GainOff: applyToggle(action); break;
            case PanelAction::NoiseModePick: selectNoiseMode(static_cast<NoiseMode>(hit.index)); break;
            case PanelAction::NsReset:
                std::fprintf(stderr, "[操作] ノイズ除去の強さを標準に戻す\n");
                sendNsParams(kNsVadDefault, kNsGraceDefault, true);
                break;
            case PanelAction::SteadyReset:
                std::fprintf(stderr, "[操作] 一定の雑音を消す強さを標準に戻す\n");
                sendSteadyDb(kSteadyDbDefault, true);
                break;
            case PanelAction::KeepAwakeOn:
            case PanelAction::KeepAwakeOff: setKeepAwake(hit.key, action == PanelAction::KeepAwakeOn); break;
            case PanelAction::UndoSwitch:
                if (outputSync.undo(config)) saveNow();
                break;
            case PanelAction::UseBuiltinMic: setDefault(false, kBuiltinMicKey); break;
            case PanelAction::OutputView:
                std::fprintf(stderr, "[操作] 出口 %s の設定を表示\n", hit.key.c_str());
                outputSync.dismissNotice();
                break;
            case PanelAction::OutputUse: setDefault(true, hit.key); break;
            case PanelAction::MicUse: setDefault(false, hit.key); break;
            case PanelAction::OutputForget:
                // つながっていない出口だけ忘れられる（今の出口は消さない）
                if (hit.key != outputSync.activeKey() && state.devices.findOutput(hit.key) == nullptr &&
                    config.outputs.erase(hit.key) > 0) {
                    std::fprintf(stderr, "[操作] 出口 %s の設定を忘れました\n", hit.key.c_str());
                    saveNow();
                }
                break;
            case PanelAction::Record:
                if (hit.key == "stop" && voice.recording()) {
                    std::fprintf(stderr, "[操作] 録音を止める\n");
                    voice.stopRecording();
                } else if (hit.key == "start" && !voice.recording() && vr.panelVisible() && !pendingRecord) {
                    std::fprintf(stderr, "[操作] 録音\n");
                    pendingRecord = RecordRequest{occurredAt, nowSeconds() + kVoiceRecordRequestSec,
                                                  config.tab == PanelTab::Quick, recordMode(), noiseSwitchTicket};
                    tryStartVoiceRecording(true);
                }
                break;
            case PanelAction::Play:
            case PanelAction::ExportRecording:
            case PanelAction::DeleteRecording: {
                if (!vr.panelVisible()) break;
                const auto& clips = voice.clips();
                const auto clip = std::find_if(clips.begin(), clips.end(), [&](const auto& item) {
                    return std::to_string(item->id) == hit.key;
                });
                if (clip == clips.end()) break;
                const uint64_t id = (*clip)->id;
                if (action == PanelAction::ExportRecording) {
                    voice.exportRecording(**clip);
                    break;
                }
                if (action == PanelAction::DeleteRecording) {
                    voice.deleteRecording(id);
                    break;
                }
                pendingRecord.reset();
                if (voice.playingId() == id) {
                    std::fprintf(stderr, "[操作] 再生を止める\n");
                    voice.stopPlayback();
                } else {
                    std::fprintf(stderr, "[操作] %d 件目を再生\n", hit.index + 1);
                    voice.play(id);
                }
                break;
            }
            case PanelAction::UpdateCheckNow:
                std::fprintf(stderr, "[更新] 確認します\n");
                updater.checkNow();
                break;
            case PanelAction::UpdateConfirmYes:
            case PanelAction::UpdateRetry:
                if (updateNeedsRestart || panelUpdateNeedsRestart()) {
                    updateNeedsRestart = true;
                    break;
                }
                std::fprintf(stderr, "[更新] 更新を始めます\n");
                if (!updater.install()) std::fprintf(stderr, "[更新] 始められませんでした\n");
                break;
            case PanelAction::UpdateDismiss: updater.dismiss(); break;
            case PanelAction::UpdateCheckOn:
            case PanelAction::UpdateCheckOff: {
                const bool on = action == PanelAction::UpdateCheckOn;
                if (config.updateCheck == on) break;
                config.updateCheck = on;
                std::fprintf(stderr, "[操作] 新しい版の確認 %s\n", on ? "オン" : "オフ");
                saveNow();
                break;
            }
            case PanelAction::AutostartOn:
            case PanelAction::AutostartOff:
                std::fprintf(stderr, "[操作] SteamVR と一緒に起動 %s\n", action == PanelAction::AutostartOn ? "オン" : "オフ");
                worker.request({MicCommand::Kind::SetAutostart, action == PanelAction::AutostartOn});
                break;
            case PanelAction::LanguageMenu: break;  // 開閉はパネルの中
            case PanelAction::LanguagePick: {
                Language language = Language::En;
                if (!parseLanguage(hit.key, language) || language == config.language) break;
                config.language = language;
                saveNow();
                break;
            }
        }
    };
    /**
     * ポインターを離した（パネルから外れた）とき。バーをドラッグしていたら、最後の値を必ず送って保存する。
     * 一覧の中を押してドラッグせずに離したときは、その行・ボタンの操作を実行する。
     * @param leave パネルから外れたなら true
     */
    const auto releasePointer = [&](bool leave) {
        double vad = 0.0;
        double grace = 0.0;
        double db = 0.0;
        const bool wasSteadyDragging = finishSteadyDrag(panel, db);
        const bool wasDragging = finishDrag(panel, vad, grace);
        PanelHit hit;
        if (leave) {
            panel.pointerLeave();
        } else {
            hit = panel.pointerUp();
        }
        if (wasDragging) sendNsParams(vad, grace, true);
        if (wasSteadyDragging) sendSteadyDb(db, true);
        handleHit(hit);
    };
    const auto closePanel = [&] {
        if (voice.busy()) std::fprintf(stderr, "[声] パネルが閉じたので、録音・再生を止めます\n");
        voice.stopRecording();
        voice.stopPlayback();
        pendingRecord.reset();
        recordPrepared = debugRecordPending = false;
        finishAnyDrag();
        panel.pointerLeave();
        panel.resetView();
        panel.clearPresentedInput();
        panelPending = false;
        dirty = true;
    };
    double nextOverlayCheck = nowSeconds() + kOverlayCheckSec;
    double nextUpdateRestartCheck = nowSeconds();
    /**
     * 自己修復: 自分のダッシュボードのオーバーレイがまだ SteamVR にあるかを確かめ（FindOverlay 1 回）、
     * 消えていれば作り直して、サムネイルとパネルの画像を送り直す。作り直せなければ次の確かめ（3 秒後）で再試行する。
     */
    const auto checkOverlayNow = [&]() {
        nextOverlayCheck = nowSeconds() + kOverlayCheckSec;
        if (vr.ensureOverlay(closePanel) != OverlayRepair::Repaired) return;
        thumbnailPending = true;
        drawnUpdateRevision = updater.revision();
        panel.render(config, makeModel());
        panel.toRgba();
        panelPending = true;
        firstSubmit = true;
        dirty = true;
    };
    while (!gStopRequested && !userQuit) {
        if (gShowRequested) {
            gShowRequested = 0;
            std::fprintf(stderr, "[起動] 2 つ目の起動から知らせが来たので、パネルを開きます\n");
            checkOverlayNow();  // 開く前に、オーバーレイが消えていないか確かめる（消えていれば作り直してから開く）
            vr.showPanel();
        }
        // 自己修復: 閉じている間も 3 秒おきに、自分のオーバーレイがまだ SteamVR にあるかを確かめる
        if (vr.graphicsDeviceLost() || nowSeconds() >= nextOverlayCheck) checkOverlayNow();
        const VrEvents events = vr.pollEvents();
        // SteamVR 自体の終了（VREvent_Quit）は終了コード 0。ダッシュボードのアイコンの「閉じる」
        // （VREvent_OverlayClosed）はユーザーの終了なので、「終了」と同じく終了コード 3
        if (events.quit) {
            stopReason = "steamvr_quit";
            break;
        }
        if (events.closeRequested) {
            std::fprintf(stderr, "[VR] ダッシュボードの「閉じる」で終了します\n");
            userQuit = true;
            break;
        }
        if (!vr.steamVrAlive()) {
            stopReason = "vrserver_lost";
            break;
        }

        bool visible = events.isPanelVisible(vr.panelVisible());
        // 同じ回で開き直した場合も、閉じた時点で録音・再生とポインター操作を終わらせる。
        if (events.panelWasHidden || (!visible && wasVisible)) closePanel();

        // 新しい版の確認・更新の状態を進める（見えていない間も。GitHub に行くのはスクリプトのキャッシュが切れたときだけ）
        const auto previousUpdateState = updater.status().state;
        updater.tick(config.updateCheck);
        const double updateNow = nowSeconds();
        if (!updateNeedsRestart && (updater.status().state != previousUpdateState || updateNow >= nextUpdateRestartCheck)) {
            nextUpdateRestartCheck = updateNow + kUpdateRestartCheckSec;
            updateNeedsRestart = panelUpdateNeedsRestart();
            dirty |= updateNeedsRestart;
        }
        if (updater.revision() != drawnUpdateRevision) dirty = true;
        // ワーカーの状態が変わったら写しを取り、出口の設定を合わせる（閉じている間も: 出口が変わったら、その出口の設定をかける）
        if (worker.version() != drawnVersion) {
            drawnVersion = worker.snapshot(state);
            if (state.writesDone >= noiseSwitchTicket) {
                if (pendingPanelNoise && pendingRecord && pendingRecord->noiseTicket == noiseSwitchTicket &&
                    pendingRecord->mode == pendingPanelNoise && state.writeError != MicError::None) {
                    pendingRecord->mode = state.noiseMode();
                }
                pendingPanelNoise.reset();
            }
            logState(state);
            const std::string activeBefore = outputSync.activeKey();
            if (outputSync.update(state, config, todayText())) saveNow();
            if (outputSync.activeKey() != activeBefore) panel.followActiveOutput();  // 表示も新しい出口へ
            dirty = true;
        }

        // Refresh controls while visible. Default-device changes also wake the worker while hidden.
        worker.setActive(visible);
        dirty |= voice.update();
        const bool warmVoiceCheck = state.captureWarmRequired && builtinInput(state);
        if (!visible && !warmVoiceCheck) voice.cancelPreparation();
        // Retain the built-in tap across panel opens so a switch and Record can
        // use calibration history immediately. External inputs stay on demand.
        const auto prepareMode = pendingRecord && pendingRecord->mode ? pendingRecord->mode : recordMode();
        const bool prepared = (visible || warmVoiceCheck) && state.devices.defaultsKnown &&
            state.writesDone >= inputSwitchTicket && voice.prepareRecording(
                state, prepareMode, true, voiceOutputProfile(), pendingRecord ? pendingRecord->pressedAt : 0.0);
        if (prepared != recordPrepared) dirty = true;
        recordPrepared = prepared;
        if (options.debugRecordOnOpen && visible && (!wasVisible || events.panelWasHidden)) debugRecordPending = true;
        if (debugRecordPending && !recordWaiting() && vr.panelVisible()) {
            debugRecordPending = false;
            std::fprintf(stderr, "[声] 確認用: パネルが開いたので録音を始めます\n");
            pendingRecord = RecordRequest{0.0, nowSeconds() + kVoiceRecordRequestSec,
                                          config.tab == PanelTab::Quick, recordMode(), noiseSwitchTicket};
        }
        if (visible && pendingRecord) {
            tryStartVoiceRecording();
            if (pendingRecord && nowSeconds() >= pendingRecord->deadline) {
                pendingRecord.reset();
                voice.reportRecordUnavailable();
                dirty = true;
            }
        }

        for (const PointerInput& input : events.pointer) {
            if (!visible || userQuit) break;
            switch (input.type) {
                case PointerInput::Type::Move: dirty |= panel.pointerMove(input.x, input.y); break;
                case PointerInput::Type::Down: {
                    if (!panel.inputMatchesPresented(input.occurredAt)) break;
                    const PanelHit hit = panel.pointerDown(input.x, input.y, nowSeconds());
                    if (hit.action == PanelAction::NsVadSlider || hit.action == PanelAction::NsGraceSlider) {
                        // バーを押した直後は、押したところの値を送る（保存は離したとき）
                        sentVad = -1.0;
                        double vad = 0.0;
                        double grace = 0.0;
                        panel.displayedNsValues(vad, grace);
                        sendNsParams(vad, grace, false);
                    }
                    if (hit.action == PanelAction::SteadySlider) {
                        sentSteadyDb = -1.0;
                        sendSteadyDb(panel.displayedSteadyDb(), false);
                    }
                    handleHit(hit, input.occurredAt);
                    dirty = true;
                    break;
                }
                case PointerInput::Type::Up: {
                    const bool current = panel.inputMatchesPresented(input.occurredAt);
                    if (current && panel.overlay() != PanelOverlay::None) panel.pointerMove(input.x, input.y);
                    releasePointer(!current);
                    dirty = true;
                    break;
                }
                case PointerInput::Type::Leave:
                    releasePointer(true);
                    dirty = true;
                    break;
                case PointerInput::Type::Scroll:
                    if (panel.inputMatchesPresented(input.occurredAt)) dirty |= panel.scroll(input.y);
                    break;
            }
        }
        if (userQuit) break;
        // 音の頭切れを防ぐ: 今の既定の出力（ワーカーが 2 秒おきに見ている）とその出口の設定から流す先を決めて合わせる。
        // 先が変わればすぐ向け直し、ストリームが失敗・切断したら 2 秒後にまた試す（パネルを閉じている間も）
        keepAwake.update(keepAwakeTarget(state.devices, config.outputs), nowSeconds());
        // プリセットの書き込みと読み直しが終わったら、カードの見た目を実際の値に戻す
        if (panel.presetHeld() && worker.completed() >= presetTicket) {
            panel.clearPresetHold();
            dirty = true;
        }
        // バーのドラッグ中は、値が変わっていれば 100ms おきに送る（連打しない）
        if (panel.dragAction() == PanelAction::SteadySlider) {
            if (nowSeconds() - lastSteadySendAt >= 0.1) sendSteadyDb(panel.displayedSteadyDb(), false);
        } else if (panel.dragging() && nowSeconds() - lastNsSendAt >= 0.1) {
            double vad = 0.0;
            double grace = 0.0;
            panel.displayedNsValues(vad, grace);
            sendNsParams(vad, grace, false);
        }
        dirty |= panel.tick(nowSeconds());  // 「もう一度押すと終了」の期限切れ
        // 録音中・再生中はメーターと再生位置を動かすため、1 秒に 15 回描き直す
        if (voice.busy() && nowSeconds() - lastVoiceFrame >= kVoiceFrameSec) dirty = true;

        // パネルは見えているときだけ、変化があったときだけ描く
        if (visible && (dirty || !wasVisible)) {
            lastVoiceFrame = nowSeconds();
            drawnUpdateRevision = updater.revision();
            panel.render(config, makeModel());
            if (vr.panelVisible()) {
                panel.toRgba();
                panelPending = true;
                dirty = false;
            } else {
                closePanel();
                visible = false;
                worker.setActive(false);
            }
        }
        wasVisible = visible;

        // GPU の完了を待たずにイベント処理へ戻る。転送を始められなければ最新画像を次の周回へ持ち越す。
        const auto presented = vr.presentTextures();
        if (presented.panel == OverlayTexture::PresentResult::Presented) {
            panel.presentInputLayout(nowSeconds());
            if (firstSubmit) {
                firstSubmit = false;
                diagnosticLog(LOG_NOTICE, "event=overlay.texture outcome=presented");
                vr.logOverlayState("パネルの画像を送った後");
            }
        }
        thumbnailPending |= presented.thumbnail == OverlayTexture::PresentResult::Rejected;
        panelPending |= (visible || firstSubmit) && presented.panel == OverlayTexture::PresentResult::Rejected;
        if (thumbnailPending && vr.submitThumbnail(thumbnail.data(), kThumbnailSize)) thumbnailPending = false;
        if (panelPending && vr.submitPanel(panelRgba.data())) {
            panel.submitInputLayout();
            panelPending = false;
        }

        // 待つ: パネルが見えている間はポインターに素早く応えるため短く
        sleepInterruptible(visible ? kPanelPollSec : kClosedPollSec);
    }

    // SIGTERM / SIGINT・SteamVR の終了・vrserver の消滅・「終了」のどれでも同じ終了処理を通す
    voice.shutdown();  // 録音・再生を止める（録った音はメモリごと消える）
    keepAwake.shutdown();  // 聞こえない音を止める
    vr.shutdown();
    worker.stop();
    worker.snapshot(state);
    if (outputSync.rememberNoiseFallback(state, config)) saveNow();
    diagnosticLog(std::string_view(stopReason) == "vrserver_lost" ? LOG_WARNING : LOG_NOTICE,
                  "event=overlay.stop reason=%s signal=%d", userQuit ? "user_quit" : stopReason, int(gStopRequested));
    if (lockFd >= 0) ::close(lockFd);
    // ユーザーが終了したときは、systemd（Restart=always）に起動し直させないよう決まった終了コードにする
    return userQuit ? kExitCodeUserQuit : 0;
}

}  // namespace

int runFilterHost(const char* configPath);

/**
 * エントリーポイント。
 * @param argc 引数の数
 * @param argv 引数
 * @return 終了コード
 */
int main(int argc, char** argv) {
    // SteamOS hides internal mic nodes on the ordinary socket. Select the
    // manager for the whole app before any PipeWire context or child tool
    // starts, including launches from Steam, the desktop and the CLI.
    if (setenv("PIPEWIRE_REMOTE", "[pipewire-0-manager,pipewire-0]", 1) != 0) {
        std::perror("Frame Mic Tuner: PIPEWIRE_REMOTE");
        return 1;
    }
    // journald でも行ごとにすぐ出るようにする
    std::setvbuf(stderr, nullptr, _IOLBF, 0);
    if (argc == 3 && std::string_view(argv[1]) == "--run-filter-host") return runFilterHost(argv[2]);
#ifdef FRAME_MIC_AUDIO_LAB
    if (argc == 2 && std::string_view(argv[1]) == "--voice-lab") return runVoiceLab();
#endif
    installSignalHandlers();

    Options options;
    if (!parseOptions(argc, argv, options)) {
        printUsage();
        return 2;
    }
    switch (options.mode) {
        case Options::Mode::Help: printUsage(); return 0;
        case Options::Mode::Version: std::printf("frame-mic-tuner %s\n", FRAME_MIC_TUNER_VERSION); return 0;
        case Options::Mode::Print: return runPrint(options);
        case Options::Mode::DumpPng: return runDumpPng(options);
        case Options::Mode::Probe: return VrOverlay::probe();
        case Options::Mode::SwitchAway: return VrOverlay::switchAway(options.switchAwaySec);
        case Options::Mode::TestRecord: return runTestRecord(options);
        case Options::Mode::ContrastReport: return printContrastReport();
        case Options::Mode::SelfTest: return runSelfTest();
        case Options::Mode::Overlay: break;
    }
    return runOverlay(options);
}
