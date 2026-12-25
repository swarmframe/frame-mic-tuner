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
    "Mic", "In use", "Not in use", "Muted", "Loading…", "Unknown", "Mute", "Unmute", "Updates", "Mic settings",
    "Defender Dragon Edition",
    // Output and mic buttons
    "Output", "Mic", "%d", "Frame speakers", "Speaker", "Frame built-in mic", "Built-in", "%s mic",
    // Tabs
    "Simple Mode", "Advanced Mode",
    // Quick
    "When listening on %s",
    "Earphones / headphones", "Frame speakers",
    "Quiet sounds come through", "Keeps speaker sound out of the mic",
    "Echo cancel: off", "Echo cancel: on", "Noise filter: off",
    "%s always uses this setting. It switches automatically when you connect it",
    "Using custom settings",
    "%s connected, so its saved settings are on", "Undo",
    // Fine-tune
    "Echo cancel", "Auto gain", "Noise filter", "Also cuts quiet mouth sounds", "On", "Off",
    "Strictness", "Lower lets more through", "Hold", "Sound kept after speech", "No effect while off", "Default",
    "Default: 23% · 500 ms (SteamOS)",
    // Fine-tune: noise filter type
    "Built-in RNN", "FFT-Legacy", "FFT-v2", "FFT-Experimental", "XiphRNN",
    "XiphRNN cuts more noise than Built-in RNN. Try it in noisy environments.",
    "XiphRNN is not active on the recording path", "Strength", "Too high muffles the voice",
    "Keeps breath and whispers; only lowers steady sounds like air purifiers and fans",
    "Keeps breath and whispers; only lowers steady sounds like air purifiers and fans",
    "Reduces fan noise but may clip the start of whispers or soften low voices.",
    "Default: 20 dB",
    "Restart Frame to load noise filters",
    "Noise filter unavailable",
    "Switches after recording ends",
    "Switching noise filter…",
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
    "Press Record to try it, up to %d s per clip, %zu clips max", "No recordings yet",
    "Test audio %s", "Unprocessed mic", "Noise filter unknown", "%s (selected)",
    "Export", "Delete", "WAV saved to %s", "Couldn’t export WAV",
    // Footer note
    "Changes apply at once and are remembered per output. Use Export to keep a WAV recording",
    "Update installed. Restart your Steam Frame to finish updating.",
    "Autostart is not installed (run ./install.sh)", "Can't read the autostart state",
    // Errors
    "Read failed (wpctl)", "Mic switch is not installed (run ./install.sh, then reboot)",
    "First installation complete. Restart your Steam Frame before using the app.",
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
    // Updates: this app
    "This app", "Switches the mic echo cancellation and noise suppression",
    "Checks GitHub for a new version at start and once a day", "Doesn't check by itself. Use \"Check now\"",
    "Check for updates", "When off, updates are checked only when you select \"Check now\"",
    "How to use · report a problem",
    "Downloads and installs the new version. Restart your Steam Frame when installation finishes.",
    "%s is installed. Quit and start the app again to use it",
    "If the WirePlumber script changed too, restart the headset (see ~/.cache/frame-mic-tuner/update.log)",
    "Release page: ",
    // 一番下の行
    "Start with SteamVR", "Quit", "Press again to quit",
};

const UiText kSimplifiedChinese = {
    // 标题
    "麦克风", "使用中", "未使用", "静音中", "加载中…", "状态未知", "静音", "取消静音", "更新", "麦克风设置",
    "防御龙版",
    // 声音输出与麦克风
    "声音输出", "麦克风", "%d 个", "Frame 扬声器", "扬声器", "Frame 内置麦克风", "Frame 内置", "%s 的麦克风",
    // 标签页
    "简单模式", "高级模式",
    // 简单设置
    "%s 的预设",
    "耳机", "Frame 扬声器",
    "保留轻声和呼吸声", "减少扬声器回声",
    "回声消除 关", "回声消除 开", "降噪 关",
    "简单模式使用外放或耳机时，会自动切换配置",
    "正在使用自定义设置",
    "已应用 %s 的设置", "撤销",
    // 精细调整
    "回声消除", "自动增益", "降噪", "系统自带RNN降噪算法，不会保留细语轻声", "开", "关",
    "人声门槛", "越低越容易收进轻声", "延长收音", "说完后还收音多久", "降噪已关闭", "恢复默认",
    "SteamOS 默认 23% · 500 ms",
    // 精细调整：噪声抑制的类型
    "系统RNN", "FFT-Legacy", "FFT-v2", "FFT-Experimental", "XiphRNN",
    "XiphRNN强力降噪算法，适合环境噪声大时使用",
    "XiphRNN 未接入录音链路", "降噪强度", "过高时声音会发闷",
    "自研FFT算法，削弱风扇声等底噪，对细语轻声敏感",
    "自研FFT算法增强版，大幅削弱风扇声等底噪，对细语轻声敏感",
    "自研FFT算法实验版，效果仍需测试",
    "默认 20 dB",
    "重启 Frame 后可用更多降噪模式",
    "降噪暂不可用",
    "录音结束后切换",
    "正在切换降噪…",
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
    "回声消除开", "回声消除关", "・系统RNN", "・",
    // 收音流程
    "收音流程", "麦克风", "音质调整", "回声消除", "系统RNN", "应用", "麦克风未使用", "无法读取收音流程",
    "自动调节麦克风音量，需开启回声消除",
    // 收音测试
    "收音测试", "录一段，听听收音效果", "录音", "停止", "录音中", "秒", "%.1f 秒 · 剩余 %.1f 秒",
    "按“录音”试录，最长 %d 秒，最多 %zu 条", "暂无录音",
    "测试音频 %s", "外接麦克风（未处理）", "降噪未知", "%s（已选）",
    "导出", "删除", "WAV已保存到 %s 目录", "无法导出 WAV",
    // 底部说明
    "各输出分别保存，即时生效。",
    "更新已安装，请重启 Steam Frame 以完成更新",
    "重新安装后可设置自启动", "无法读取自启动状态",
    // 错误
    "无法读取设置", "设置不可用，请重新安装并重启 Frame",
    "首次安装已完成，请重启 Steam Frame 后再使用。",
    "无法读取收音流程", "无法应用设置", "无法更改自启动",
    "无法录音", "无法播放录音", "无法调整系统RNN",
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
    // 更新：本应用
    "本应用", "调节麦克风的回声消除和降噪",
    "每天自动检查更新", "自动检查已关闭，可手动检查",
    "检查新版本", "关闭后，只有点击“立即检查”时才会检查更新",
    "使用说明 · 问题反馈",
    "更新安装完成后，请重启 Steam Frame",
    "已安装 %s。重启应用后生效",
    "音频组件更新后需重启头显（详见更新日志）",
    "发布页面：",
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
