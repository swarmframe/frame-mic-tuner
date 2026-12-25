// 音の出口ごとの設定をかける係の実装。
#include "output_sync.h"

#include <cmath>
#include <cstdio>
#include <utility>

namespace {

/**
 * 前の版のキー（ns_vad_*）に、今の出口の強さを写す。
 * @param config 設定
 * @param profile 今の出口の設定
 * @return 変えたら true
 */
bool mirrorLegacyNs(Config& config, const OutputProfile& profile) {
    if (config.hasNsParams && std::fabs(config.nsVad - profile.nsVad) < 0.5 &&
        std::fabs(config.nsGrace - profile.nsGrace) < 0.5) {
        return false;
    }
    config.hasNsParams = true;
    config.nsVad = profile.nsVad;
    config.nsGrace = profile.nsGrace;
    return true;
}

/**
 * 最後に使った日を今日にする。
 * @param profile 設定
 * @param today 今日
 * @return 変えたら true
 */
bool touch(OutputProfile& profile, const std::string& today) {
    if (today.empty() || profile.lastUsed == today) return false;
    profile.lastUsed = today;
    return true;
}

/**
 * ログ用に設定を短くする。
 * @param p 設定
 * @return 例:「エコー除去オン・自動音量オン・ノイズ除去オフ・23%/500ms・一定の雑音オフ・20dB」
 */
std::string describe(const OutputProfile& p) {
    char text[192];
    const NoiseMode mode = p.noiseMode();
    std::snprintf(text, sizeof(text), "エコー除去%s・自動音量%s・ノイズ除去 %s・%.0f%%/%.0fms・FFT %.0fdB",
                  p.echo ? "オン" : "オフ", p.autoGain ? "オン" : "オフ", noiseModeName(mode), p.nsVad,
                  p.nsGrace, p.steadyDb);
    return text;
}

}  // namespace

OutputProfile& ensureProfile(Config& config, const std::string& key, const AudioDevices& devices, bool& changed) {
    const AudioEndpoint* endpoint = devices.findOutput(key);
    auto it = config.outputs.find(key);
    if (it == config.outputs.end()) {
        const OutputProfile first = firstProfile(key, endpoint != nullptr ? endpoint->name : key);
        std::fprintf(stderr, "[出口] 初めての出口 %s（%s）: %s から始めます\n", key.c_str(), first.name.c_str(),
                     first.kind == OutputKind::Speaker ? "スピーカーのプリセット" : "イヤホンのプリセット");
        it = config.outputs.emplace(key, first).first;
        changed = true;
    } else if (endpoint != nullptr && !endpoint->name.empty() && it->second.name != endpoint->name) {
        it->second.name = endpoint->name;
        changed = true;
    }
    const OutputKind kind = isBuiltinSpeaker(key) ? OutputKind::Speaker : OutputKind::Earphones;
    if (it->second.kind != kind) {
        it->second.kind = kind;
        changed = true;
    }
    return it->second;
}

OutputProfile liveProfile(const MicState& state, const OutputProfile& base) {
    OutputProfile live = base;
    if (state.echoKnown) live.echo = state.echo;
    // 自動音量調整: 設定が無い（Frame をまだ再起動していない）ときは覚えた値のまま
    if (state.gainKnown) live.autoGain = state.gain;
    if (state.nsKnown && (state.hasNoiseSelector ||
                          (!checksNoiseRoute(base.noiseMode()) &&
                           (!state.steadyMissing || base.noiseMode() != NoiseMode::FftLegacy)))) {
        const auto mode = state.noiseMode();
        if (!state.liveNoiseProtected || !state.captureWarmRequired || state.activeLiveNoise == mode)
            live.setNoiseMode(mode);
    }
    if (state.nsParams.vadKnown && state.nsParams.graceKnown) {
        live.nsVad = clampNsVad(state.nsParams.vad);
        live.nsGrace = clampNsGrace(state.nsParams.grace);
    }
    // 一定の雑音を消す: 設定が無い（Frame をまだ再起動していない）ときは覚えた値のまま。
    // 強さは、かけたい値をかけ終えたあとの読み返しだけ（サービスが起動し直した直後の既定値を取り込まない）
    if (state.steadyParams.dbKnown && state.steadyApplied) live.steadyDb = clampSteadyDb(state.steadyParams.db);
    return live;
}

OutputSync::OutputSync(Request request) : request_(std::move(request)) {}

void OutputSync::noteWrite(uint64_t ticket) {
    if (ticket == 0) return;
    if (ticket > waitTicket_) waitTicket_ = ticket;
    panelWrite_ = true;
}

bool OutputSync::noticeApplied(const MicState& state) const {
    return notice_.shown && state.writesDone >= waitTicket_ && state.lastSkippedWrite < waitTicket_ &&
           (profileTicket_ == 0 || state.lastSkippedProfile != profileTicket_) &&
           state.writeError == MicError::None && state.pendingNoiseOutput != notice_.key &&
           (!state.captureWarmRequired || state.captureWarmReady) &&
           state.noiseRoute != NoiseRoute::Deferred &&
           (!checksNoiseRoute(state.noiseMode()) || state.noiseRoute == NoiseRoute::Active ||
            state.noiseRoute == NoiseRoute::Idle || state.noiseRoute == NoiseRoute::Prepared);
}

bool OutputSync::apply(const std::string& key, const OutputProfile& profile, bool onlyIfChanged) {
    MicCommand command = MicCommand::applySettings(profile.echo, profile.autoGain, profile.noiseMode(), true,
                                                    profile.nsVad, profile.nsGrace, profile.steadyDb, onlyIfChanged);
    command.outputKey = key;
    const uint64_t ticket = request_(command);
    if (ticket == 0) return false;
    profileTicket_ = onlyIfChanged ? ticket : 0;
    if (ticket > waitTicket_) waitTicket_ = ticket;
    panelWrite_ = false;
    return true;
}

bool OutputSync::rememberNoiseFallback(const MicState& state, Config& config) {
    const auto& fallback = state.savedNoiseFallback;
    if (!fallback || fallback->ticket <= lastNoiseFallbackTicket_) return false;
    lastNoiseFallbackTicket_ = fallback->ticket;
    const auto profile = config.outputs.find(fallback->outputKey);
    if (profile == config.outputs.end() || profile->second.noiseMode() == fallback->mode) return false;
    profile->second.setNoiseMode(fallback->mode);
    return true;
}

bool OutputSync::update(const MicState& state, Config& config, const std::string& today) {
    bool changed = rememberNoiseFallback(state, config);
    if (!state.loaded || !state.devices.defaultsKnown) return changed;
    const std::string key = state.devices.defaultOutputKey;
    if (key.empty()) return changed;
    if (!isDeviceOutputKey(key)) {
        // フィルターや仮想の出口（本物の機器ではない）が既定: 出口の設定は何もかけず、今のまま
        if (key != skippedKey_) std::fprintf(stderr, "[出口] 既定の出力 %s は機器の出口ではないので、設定はかけません\n", key.c_str());
        skippedKey_ = key;
        return changed;
    }
    skippedKey_.clear();
    const bool liveKnown = state.echoKnown && state.nsKnown;
    // 頼んだ書き込みが終わり、その後に読んだ状態か（自動でかけた直後の値を「外からの変化」と読み違えない）
    const bool skipped = waitTicket_ != 0 && state.lastSkippedWrite >= waitTicket_;
    const bool profileSkipped = profileTicket_ != 0 && state.lastSkippedProfile == profileTicket_;
    const bool settled = state.writesDone >= waitTicket_ && state.writeError == MicError::None && !skipped && !profileSkipped;

    if (!config.outputsSaved) {
        // 前の版から初めての起動: 今かかっている設定を、今の出口の設定として移す（何もかけない）
        if (!liveKnown) return changed;
        OutputProfile& profile = ensureProfile(config, key, state.devices, changed);
        profile = liveProfile(state, profile);
        if (config.hasNsParams) {
            // 前の版が保存していた強さ（起動のたびにかけ直していた値）を正とする（今はまだかけ直す前かもしれない）
            profile.nsVad = config.nsVad;
            profile.nsGrace = config.nsGrace;
        }
        touch(profile, today);
        config.outputsSaved = true;
        mirrorLegacyNs(config, profile);
        activeKey_ = key;
        started_ = true;
        std::fprintf(stderr, "[出口] 今の設定（%s）を、今の出口 %s の設定として覚えました\n", describe(profile).c_str(),
                     key.c_str());
        return true;
    }

    if (!started_ || key != activeKey_) {
        // 起動したとき・出口が変わったとき: その出口の覚えた設定をかける
        if (!liveKnown) return changed;
        const bool switched = started_;
        if (switched && settled && !activeKey_.empty()) {
            // 前の出口: 切り替わる直前までの値（閉じている間に外から変えられた分も）を覚えておく
            auto old = config.outputs.find(activeKey_);
            if (old != config.outputs.end()) {
                OutputProfile live = liveProfile(state, old->second);
                if (state.pendingNoiseOutput == activeKey_) live.setNoiseMode(old->second.noiseMode());
                if (!state.nsApplied) {
                    live.nsVad = old->second.nsVad;
                    live.nsGrace = old->second.nsGrace;
                }
                if (!live.sameSettings(old->second)) {
                    std::fprintf(stderr, "[出口] 前の出口 %s の設定が変わっていたので覚えます: %s\n", activeKey_.c_str(),
                                 describe(live).c_str());
                    old->second = live;
                    changed = true;
                }
            }
        }
        OutputProfile& profile = ensureProfile(config, key, state.devices, changed);
        const OutputProfile before = liveProfile(state, profile);
        if (!apply(key, profile, true)) return changed;
        std::fprintf(stderr, "[出口] %s %s: %s をかけます\n", switched ? "出口が変わりました →" : "起動: 今の出口は",
                     key.c_str(), describe(profile).c_str());
        if (before.echo != profile.echo || before.autoGain != profile.autoGain || before.noiseMode() != profile.noiseMode()) {
            notice_ = {true, key, before};
        } else {
            notice_.shown = false;
        }
        changed |= touch(profile, today);
        changed |= mirrorLegacyNs(config, profile);
        activeKey_ = key;
        started_ = true;
        return changed;
    }

    // 同じ出口: 外から変わった値（ほかのツール・aux ボタン・wpctl settings）と、パネルのバーを動かしている途中の値
    // （離すまで保存しない）を覚える
    OutputProfile& profile = ensureProfile(config, key, state.devices, changed);
    // Retry the saved settings only after the default output has been refreshed.
    // A real output change is handled above, preserving the old output's profile.
    if ((skipped || profileSkipped) && liveKnown) apply(key, profile, true);
    if (liveKnown && settled) {
        OutputProfile live = liveProfile(state, profile);
        if (state.pendingNoiseOutput == key) live.setNoiseMode(profile.noiseMode());
        if (!state.nsApplied) {
            live.nsVad = profile.nsVad;
            live.nsGrace = profile.nsGrace;
        }
        const bool fromPanel = panelWrite_;
        panelWrite_ = false;
        if (!live.sameSettings(profile)) {
            std::fprintf(stderr, "[出口] 今の出口 %s の設定%sので覚えます: %s\n", key.c_str(),
                         fromPanel ? "をパネルで変えた" : "が外から変わった", describe(live).c_str());
            lastAdoptedFromPanel_ = fromPanel;
            if (live.echo != profile.echo || live.autoGain != profile.autoGain || live.noiseMode() != profile.noiseMode()) {
                notice_.shown = false;  // 元に戻すの値はもう古い
            }
            profile = live;
            changed = true;
            changed |= mirrorLegacyNs(config, profile);
        }
    }
    changed |= touch(profile, today);
    return changed;
}

bool OutputSync::undo(Config& config) {
    if (!notice_.shown) return false;
    auto it = config.outputs.find(notice_.key);
    if (it == config.outputs.end()) {
        notice_.shown = false;
        return false;
    }
    OutputProfile profile = it->second;
    profile.echo = notice_.previous.echo;
    // Undo may restore echo cancellation, but an old snapshot must never
    // re-enable gain on an output where the user disabled it.
    profile.autoGain = profile.autoGain && notice_.previous.autoGain;
    profile.nsVad = notice_.previous.nsVad;
    profile.nsGrace = notice_.previous.nsGrace;
    profile.setNoiseMode(notice_.previous.noiseMode());
    profile.steadyDb = notice_.previous.steadyDb;
    if (notice_.key == activeKey_ && !apply(notice_.key, profile, false)) return false;
    notice_.shown = false;
    it->second = profile;
    std::fprintf(stderr, "[出口] 元に戻す: %s を %s にします\n", notice_.key.c_str(), describe(profile).c_str());
    if (notice_.key == activeKey_) {
        mirrorLegacyNs(config, profile);
    }
    return true;
}
