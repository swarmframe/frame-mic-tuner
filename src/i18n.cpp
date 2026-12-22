// 画面に出す文言の表の中身。
#include "i18n.h"

#include <cstdlib>
#include <fstream>

namespace {

/**
 * Steam の言語設定を読む。~/.steam/registry.vdf の最初の "language" の値（"japanese" など）。
 * @return 値。読めなければ空
 */
std::string steamLanguage() {
    const char* home = std::getenv("HOME");
    if (home == nullptr || home[0] == '\0') return "";
    std::ifstream file(std::string(home) + "/.steam/registry.vdf");
    std::string line;
    while (std::getline(file, line)) {
        // 形式: <タブ>"language"<タブ>"japanese"
        const std::string key = "\"language\"";
        const size_t at = line.find(key);
        if (at == std::string::npos) continue;
        const size_t open = line.find('"', at + key.size());
        const size_t close = open == std::string::npos ? open : line.find('"', open + 1);
        if (close == std::string::npos) return "";
        return line.substr(open + 1, close - open - 1);
    }
    return "";
}

/**
 * ロケールの環境変数（LC_ALL → LC_MESSAGES → LANG の順で最初に空でないもの）が言語コードで始まるか。
 * @param languagePrefix 言語コード
 * @return 一致するなら true
 */
bool localeEnvVarsAreSetTo(const char* languagePrefix) {
    for (const char* name : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
        const char* value = std::getenv(name);
        if (value != nullptr && value[0] != '\0') return std::string(value).rfind(languagePrefix, 0) == 0;
    }
    return false;
}

/**
 * システム言語を調べる（systemLanguage の本体）。
 * @return 言語
 */
Language detectSystemLanguage() {
    const std::string steam = steamLanguage();
    if (!steam.empty()) {
        return steam == "schinese" || steam == "chinese" ? Language::Sc : Language::En;
    }
    return localeEnvVarsAreSetTo("zh_CN") ? Language::Sc : Language::En;
}

const UiText kEnglish = {
    // Header
    "Mic", "In use", "Not in use", "Muted", "Loading…", "Unknown", "Mute", "Unmute", "Apps & updates", "Mic settings",
    // Output and mic buttons
    "Output", "Mic", "%d", "Frame speakers", "Speaker", "Frame built-in mic", "Built-in", "%s mic",
    // Tabs
    "Quick", "Fine-tune",
    // Quick
    "When listening on %s",
    "Earphones / headphones", "Frame speakers",
    "Quiet sounds come through", "Keeps speaker sound out of the mic",
    "Echo cancel: off", "Echo cancel: on", "Noise filter: off",
    "%s always uses this setting. It switches automatically when you connect it",
    "Using the Fine-tune settings now",
    "%s connected, so its saved settings are on", "Undo",
    // Fine-tune
    "Echo cancel", "Auto gain", "Noise filter", "Also cuts quiet mouth sounds", "On", "Off",
    "Strictness", "Lower lets more through", "Hold", "Sound kept after speech", "No effect while off", "Default",
    "Default: 23% · 500 ms (SteamOS)",
    // Fine-tune: noise filter type
    "Built-in RNN", "FFT-Legacy", "FFT-v2", "XiphRNN", "XiphRNN (experimental)",
    "XiphRNN is not active on the recording path", "Strength", "Too high muffles the voice",
    "Keeps breath and whispers; only lowers steady sounds like air purifiers and fans", "Default: 20 dB",
    "Restart Frame to load noise filters",
    "Noise filter unavailable",
    "FFT-Legacy", ", FFT-Legacy", "Noise filter switch failed (wpctl)",
    "Can't change the steady noise filter (pw-cli)",
    // Fine-tune: echo cancel auto gain
    "Restart the Frame to switch Auto gain",
    "Echo cancel without auto gain isn't running (frame-mic-tuner-denoise.service)",
    ", auto gain off", "Auto gain switch failed (wpctl)",
    // External mic
    "Using %s now",
    "Echo cancel and the noise filter only work on the Frame's built-in mic. This mic's sound goes to apps as it is.",
    "The settings for %1$s (%2$s) apply when you switch back to the built-in mic", "Use the built-in mic",
    // Settings summary
    "Echo cancel on", "Echo cancel off", ", noise filter on", " · ",
    // Signal path
    "Signal path", "Mic", "EQ", "Echo cancel", "Noise filter", "To apps", "Not in use, filters are resting",
    "Can't read the path",
    "Auto gain is built into Echo cancel, so it only works while Echo cancel is on",
    // Voice check
    "Voice check", "Record what apps hear, then compare", "Record", "Stop", "Recording", "s", "%.1f s · %.1f s left",
    "Record up to 10 s with the mic in use", "No recordings yet", "%s mic (no processing)", "Unknown setting",
    "Export WAV", "WAV saved to the app’s recordings folder", "Couldn’t export WAV",
    // Footer note
    "Changes apply at once and are remembered per output. Use Export WAV to keep a recording",
    "Autostart is not installed (run ./install.sh)", "Can't read the autostart state",
    // Errors
    "Read failed (wpctl)", "Mic switch is not installed (run ./install.sh, then reboot)",
    "Path read failed (pw-link)", "Switch failed (wpctl)", "Autostart change failed (systemctl)",
    "Can't start recording (PipeWire)", "Can't play (PipeWire)", "Can't change the noise filter (pw-cli)",
    "Echo cancel switch failed (wpctl)", "Noise filter switch failed (wpctl)",
    "Couldn't unmute (wpctl)", "Couldn't mute (wpctl)",
    "Couldn't switch the output (wpctl)", "Couldn't switch the mic (wpctl)",
    // Choose the output
    "Choose the output", "Remembers the Frame mic settings for each output and switches when you connect it",
    "Connected", "Used before (not connected now)",
    "In use now", "Connected", "Last used %s", "Used before", "Showing settings",
    "Play sound here", "Forget",
    "New outputs start from the Speaker setting for the Frame speakers and from Earphones for anything else. "
    "\"Play sound here\" changes the same output as SteamVR's audio settings. Scroll a long list with the stick or by dragging",
    "Stop cut-off",
    "Stop cut-off: for adapters that turn their amp off during silence. It keeps playing an inaudible tone, so you may hear "
    "a faint hiss when it's quiet, and it uses a little battery",
    // Mic to use
    "Mic to use", "Echo cancel and the noise filter only work on the Frame's built-in mic",
    "Echo cancel and noise filter apply", "No processing (straight to apps)", "Use this mic",
    // Apps & updates: this app
    "This app", "Switches the mic echo cancellation and noise suppression",
    "Checks GitHub for a new version at start and once a day", "Doesn't check by itself. Use \"Check now\"",
    "Check for updates", "When off, nothing is fetched from GitHub or the app list (frame.sasaken1102s.net)",
    "How to use · report a problem",
    "Downloads and installs the new version. Quit and start the app again to use it",
    "%s is installed. Quit and start the app again to use it",
    "If the WirePlumber script changed too, restart the headset (see ~/.cache/frame-mic-tuner/update.log)",
    "Release page: ",
    // Apps & updates: other apps (as in frame-apps' strings.md)
    "Companion apps", "Only the apps this app uses", "Toggles the mic mute with the aux button",
    "Frame apps by sasaken@", "%2$d of %1$d not installed", "All %d are installed",
    "Install", "Running", "Installed", "Running in Konsole…", "Used by this app",
    "Installing opens the installer in Konsole. No sudo; everything goes into your home folder",
    "Install, update and remove in the installer in Konsole",
    "With update checks on, this list comes from frame.sasaken1102s.net (at most hourly; otherwise the last one or the built-in one)",
    "Open the installer",
    "Install %s", "Open the installer", "Konsole opens and runs this command",
    "Konsole shows the progress (answer any questions there)",
    "In the menu, pick the apps to install, update or remove by number",
    "No sudo; everything goes into your home folder",
    "Close Konsole when it's done; this panel updates too",
    "Cancel", "Open in Konsole",
    "A Konsole for this app is still open", "Couldn't open Konsole: no screen (DISPLAY isn't set)",
    "Couldn't open Konsole: Konsole isn't installed", "Couldn't open Konsole",
    // 一番下の行
    "Start with SteamVR", "Quit", "Press again to quit",
};

const UiText kSimplifiedChinese = {
    // 标题
    "麦克风", "使用中", "未使用", "静音中", "加载中…", "状态未知", "静音", "取消静音", "应用与更新", "麦克风设置",
    // 声音输出与麦克风
    "声音输出", "麦克风", "%d 个", "Frame 扬声器", "扬声器", "Frame 内置麦克风", "Frame 内置", "%s 的麦克风",
    // 标签页
    "简单设置", "精细调整",
    // 简单设置
    "%s 的预设",
    "耳机", "Frame 扬声器",
    "保留轻声和呼吸声", "减少扬声器回声",
    "回声消除 关", "回声消除 开", "降噪 关",
    "切换到 %s 时自动应用此设置",
    "正在使用自定义设置",
    "已应用 %s 的设置", "撤销",
    // 精细调整
    "回声消除", "自动增益", "降噪", "系统自带，可能滤掉轻声", "开", "关",
    "人声门槛", "越低越容易收进轻声", "延长收音", "说完后还收音多久", "降噪已关闭", "恢复默认",
    "SteamOS 默认 23% · 500 ms",
    // 精细调整：噪声抑制的类型
    "自带RNN", "FFT-Legacy", "FFT-v2", "XiphRNN", "XiphRNN（实验）",
    "XiphRNN 未接入录音链路", "降噪强度", "过高时声音会发闷",
    "压低风扇声等底噪，保留呼吸声和耳语", "默认 20 dB",
    "重启 Frame 后可用更多降噪模式",
    "降噪暂不可用",
    "FFT-Legacy", "・FFT-Legacy", "无法切换降噪模式",
    "无法调整降噪强度",
    // 精细调整：回声消除的自动增益
    "重启 Frame 后可切换自动增益",
    "自动增益仍开启",
    "・自动增益关", "无法切换自动增益",
    // 外接麦克风
    "当前使用 %s",
    "回声消除和降噪仅适用于 Frame 内置麦克风。",
    "切回内置麦克风后应用 %1$s 的设置（%2$s）", "切回内置麦克风",
    // 设置摘要
    "回声消除开", "回声消除关", "・自带RNN", "・",
    // 收音流程
    "收音流程", "麦克风", "音质调整", "回声消除", "自带RNN", "应用", "麦克风未使用", "无法读取收音流程",
    "自动调节麦克风音量，需开启回声消除",
    // 收音测试
    "收音测试", "录一段，听听收音效果", "录音", "停止", "录音中", "秒", "%.1f 秒 · 剩余 %.1f 秒",
    "按“录音”试录，最长 10 秒", "暂无录音", "%s 麦克风（未处理）", "设置未知",
    "导出 WAV", "WAV 已保存到应用录音目录", "无法导出 WAV",
    // 底部说明
    "各输出分别保存，即时生效。要保留录音，请使用「导出 WAV」",
    "重新安装后可设置自启动", "无法读取自启动状态",
    // 错误
    "无法读取设置", "设置不可用，请重新安装并重启 Frame",
    "无法读取收音流程", "无法应用设置", "无法更改自启动",
    "无法录音", "无法播放录音", "无法调整自带RNN",
    "无法切换回声消除", "无法切换降噪",
    "无法取消静音", "无法静音",
    "无法切换声音输出", "无法切换麦克风",
    // 选择声音输出
    "选择声音输出", "切换输出时，自动应用该设备的麦克风设置",
    "已连接的设备", "未连接的设备",
    "使用中", "已连接", "上次使用：%s", "以前用过", "正在查看",
    "设为默认", "清除设置",
    "选择设备可编辑设置。“设为默认”也会切换 SteamVR 的输出。"
    "用摇杆或拖动浏览列表。",
    "防止开头漏播",
    "让转接器在安静时继续工作。可能有轻微底噪，也会多耗一点电。",
    // 使用的麦克风
    "选择麦克风", "回声消除和降噪仅适用于 Frame 内置麦克风", "支持回声消除和降噪",
    "声音直接传给应用", "使用此麦克风",
    // 应用与更新：本应用
    "本应用", "调节麦克风的回声消除和降噪",
    "每天自动检查更新", "自动检查已关闭，可手动检查",
    "检查新版本", "关闭后，仅手动检查更新，应用列表也会停止刷新",
    "使用说明 · 问题反馈",
    "安装完成后，重启应用即可使用新版本",
    "已安装 %s。重启应用后生效",
    "音频组件更新后需重启头显（详见更新日志）",
    "发布页面：",
    // 应用与更新：其他应用（按 frame-apps 的 strings.md 翻译）
    "配套应用", "为麦克风添加快捷操作", "用 AUX 键开启或取消静音",
    "sasaken@ 的 Frame 应用", "共 %1$d 个，%2$d 个未安装", "%d 个均已安装",
    "安装", "运行中", "已安装", "正在 Konsole 中运行…", "本应用会用到",
    "在 Konsole 中安装，无需管理员权限",
    "在 Konsole 中安装、更新或卸载",
    "开启“检查新版本”后，应用列表最多每小时刷新一次",
    "打开安装程序",
    "安装 %s", "打开安装程序", "将打开 Konsole 并运行以下命令",
    "在 Konsole 中查看进度并按提示操作",
    "输入编号，选择要安装、更新或卸载的应用",
    "安装到主文件夹，无需管理员权限",
    "完成后关闭 Konsole，面板会自动刷新",
    "取消", "在 Konsole 中打开",
    "该应用的安装窗口仍开着", "无法打开 Konsole：桌面未就绪",
    "未安装 Konsole", "无法打开 Konsole",
    // 一番下の行
    "随 SteamVR 启动", "退出", "再按一次退出",
};

}  // namespace

const UiText& uiText(Language language) {
    return language == Language::Sc ? kSimplifiedChinese : kEnglish;
}

Language systemLanguage() {
    static const Language cached = detectSystemLanguage();
    return cached;
}

const char* languageCode(Language language) {
    return language == Language::Sc ? "sc" : "en";
}

bool parseLanguage(const std::string& code, Language& language) {
    for (const Language supported : kLanguages) {
        if (code == languageCode(supported)) {
            language = supported;
            return true;
        }
    }
    return false;
}

const char* languageEndonym(Language language) {
    return language == Language::Sc ? "简体中文" : "English";
}
