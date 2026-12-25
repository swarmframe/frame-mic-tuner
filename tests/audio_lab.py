"""Headless integration checks using the test build's stdin/stdio protocol."""

from contextlib import contextmanager, ExitStack
import json
import os
from pathlib import Path
import re
import select
import subprocess
import time
import wave

import install_shared as shared


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def wait_for(test, label, timeout=8):
    deadline = time.monotonic() + timeout
    while not test():
        if time.monotonic() >= deadline:
            raise RuntimeError(f"Timed out waiting for {label}")
        time.sleep(0.06)


@contextmanager
def driver(root, *args, env=None):
    with subprocess.Popen([root / "audio-lab", *args], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          text=True, env=env) as process:
        def send(line):
            print(line, file=process.stdin, flush=True)
            require(select.select([process.stdout], [], [], 16)[0], f"No response to {line}")
            answer = process.stdout.readline().strip()
            require(answer, f"Lab driver exited during {line}")
            return dict(field.split("=", 1) for field in answer.split())

        try:
            yield send
            process.stdin.close()
            expected = 0 if args else 3  # panel's confirmed Quit
            require(process.wait(timeout=10) == expected, f"Lab driver exit {process.returncode}")
        finally:
            if process.poll() is None:
                process.kill()


def verify_clip(send, mode, echo, gain):
    clip = send(f"record {mode}")
    expected = dict(mode=str(mode), known="1", verified="1", ec=str(int(echo)), agc=str(int(echo and gain)))
    require(expected.items() <= clip.items() and int(clip["frames"]) >= 14400
            and float(clip["peak"]) > -100 and int(clip["zeros"]) < 48,
            f"Expected {expected}, got {clip}")
    return f'clip={clip["clip"]} frames={clip["frames"]} zeros={clip["zeros"]} peak={clip["peak"]}'


SPEAKER = "alsa_output.platform-sound.HiFi__Speaker__sink"
USB = "alsa_output.usb-test"
BT = "bluez_output.00_11_22_33_44_55"
USB_MIC = "alsa_input.usb-test"
BT_MIC = "bluez_input.00_11_22_33_44_55"


def panel_env(home):
    # The system manager and updater are the only external side effects.
    # Never contact GitHub, install anything or modify a real user unit.
    shared.write_state(shared.user_paths()[2], shared.make_state(False))
    systemctl = home / "systemctl"
    systemctl.write_text("""#!/bin/sh
case "$2" in
    is-enabled) if test -e "$HOME/enabled"; then echo enabled; else echo disabled; exit 1; fi ;;
    enable) touch "$HOME/enabled" ;;
    disable) rm -f "$HOME/enabled" ;;
    *) exit 1 ;;
esac
""")
    systemctl.chmod(0o700)
    updater = home / ".local/share/frame-mic-tuner/frame-update.sh"
    updater.parent.mkdir(parents=True, exist_ok=True)
    updater.write_text("""echo "$*" >> "$HOME/updates"
case "$*" in
    *check) echo '{"status":"update-available","latest":"99.0.0","installable":true}' ;;
    *install) echo '{"state":"failed","error":"network"}' ;;
esac
""")
    return dict(os.environ, PATH=f"{home}:{os.environ['PATH']}")


def node_id(name):
    return next(obj["id"] for obj in shared.graph() if obj["type"].endswith(":Node")
                and shared.node_props(obj).get("node.name") == name)


def default(kind):
    return shared.metadata(shared.graph(), "default")[f"default.audio.{kind}"]["name"]


def active_link(source, target):
    graph = shared.graph()
    nodes = {o["id"]: shared.node_props(o).get("node.name") for o in graph if o["type"].endswith(":Node")}
    return any(o["type"].endswith(":Link") and (link := o["info"])["state"] == "active"
               and nodes.get(link["output-node-id"]) == source
               and nodes.get(link["input-node-id"]) == target for o in graph)


def has_recorder(source):
    return active_link(source, "frame-mic-tuner-record")


def keep_awake(output):
    return active_link("frame-mic-tuner-keep-awake", output)


def panel_actions():
    header = Path(__file__).resolve().parents[1] / "src/mic_panel.h"
    body = header.read_text().split("enum class PanelAction {")[1].split("};")[0]
    return {name: i for i, name in enumerate(re.findall(r"^\s*(\w+),", body, re.M)) if name != "None"}


def check_panel(root, home, loopback, capture, running):
    env = panel_env(home)
    path = home / ".config/frame-mic-tuner/config.json"
    path.parent.mkdir(exist_ok=True)
    past = "alsa_output.usb-disconnected"
    path.write_text(json.dumps({"language": "en", "tab": "fine", "update_check": False,
                                "outputs": {past: {"name": "Old headphones"}, SPEAKER: {"noise_mode": "fft-v2",
                                                                                       "echo": False}}}))
    actions = panel_actions()
    visited = set()

    def config():
        return json.loads(path.read_text())

    def saved(key, value):
        wait_for(lambda: config().get(key) == value, f"{key}={value}")

    def profile(key, value, output=SPEAKER):
        wait_for(lambda: config()["outputs"].get(output, {}).get(key) == value, f"{output} {key}={value}")

    def click(action, key=""):
        wait_for(lambda: send(f"click {actions[action]} {key}")["ok"] == "1", f"button {action} {key}")
        visited.add(action)
        print("CLICK", action, key, flush=True)
        time.sleep(0.09)

    def status():
        return send("status")

    def route(mode, echo="eq"):
        if mode == 2:
            capture(mode, loopback, "ns_source", echo)
        else:
            capture(mode, loopback, echo=echo)

    with driver(root, env=env) as send:
        wait_for(lambda: config()["outputs"][SPEAKER].get("last_used"), "initial profile")
        route(4)
        click("TabFine")
        click("EchoOn")
        route(4, "echo_cancel")
        click("GainOff")
        route(4, "frame_mic_ec")
        click("TabQuick")
        saved("tab", "quick")
        click("Earphone")
        route(1)
        click("Speaker")
        route(1, "frame_mic_ec")
        profile("auto_gain", False)
        click("TabFine")
        click("GainOn")
        route(1, "echo_cancel")
        click("EchoOff")
        route(1)
        for mode, name in [(2, "steamos-rnn"), (3, "fft-legacy"), (5, "xiphrnn"), (6, "fft-v3"),
                           (1, "off"), (4, "fft-v2")]:
            click("NoiseModeMenu")
            click("NoiseModePick", name)
            route(mode)
            profile("noise_mode", name)
            if mode == 2:
                click("NsVadSlider")
                click("NsGraceSlider")
                wait_for(lambda: config()["outputs"][SPEAKER]["ns_vad_threshold_percent"] != 23
                         and config()["outputs"][SPEAKER]["ns_vad_grace_ms"] != 500, "both RNN sliders")
                click("NsReset")
                profile("ns_vad_threshold_percent", 23)
                profile("ns_vad_grace_ms", 500)
            if mode == 4:
                click("SteadySlider")
                wait_for(lambda: config()["outputs"][SPEAKER]["steady_noise_db"] != 20, "FFT slider")
                click("SteadyReset")
                profile("steady_noise_db", 20)
        for muted in (True, False):
            click("MuteToggle", "mute" if muted else "unmute")
            wait_for(lambda: ("MUTED" in shared.run("wpctl", "get-volume", "@DEFAULT_AUDIO_SOURCE@").stdout)
                     == muted, f"mute={muted}")
        for language in ("sc", "en"):
            click("LanguageMenu")
            click("LanguagePick", language)
            saved("language", language)
        for enabled in (True, False):
            click("AutostartOn" if enabled else "AutostartOff")
            wait_for(lambda: (home / "enabled").exists() == enabled, "autostart")
        click("ShowUpdates")
        click("UpdateCheckNow")
        click("UpdateInstall")
        click("UpdateConfirmNo")
        require("install" not in (home / "updates").read_text(), "Cancel started an install")
        click("UpdateInstall")
        click("UpdateConfirmYes")
        click("UpdateRetry")
        wait_for(lambda: (home / "updates").read_text().count("--detach install") == 2, "two install requests")
        click("UpdateDismiss")
        click("UpdateCheckOn")
        saved("update_check", True)
        click("UpdateCheckOff")
        saved("update_check", False)
        click("ShowSettings")
        # Leave AGC off on the new profile. Undo must not copy the previous
        # speaker's enabled AGC over the explicit per-device choice.
        click("OpenOutputPicker")
        click("OutputForget", past)
        wait_for(lambda: past not in config()["outputs"], "forget disconnected profile")
        click("OutputView", USB)
        click("EchoOn")
        click("GainOff")
        click("EchoOff")
        profile("auto_gain", False, USB)
        click("NoiseModeMenu")
        click("NoiseModePick", "fft-legacy")
        profile("noise_mode", "fft-legacy", USB)
        route(4)  # editing an inactive output must not affect the game
        click("OpenOutputPicker")
        click("OutputUse", USB)
        wait_for(lambda: default("sink") == USB, "USB output")
        click("CloseOverlay")
        route(3)
        click("TabQuick")
        click("UndoSwitch")
        click("TabFine")
        route(4)
        profile("noise_mode", "fft-v2", USB)
        profile("auto_gain", False, USB)
        click("OpenOutputPicker")
        click("KeepAwakeOn", USB)
        profile("keep_awake", True, USB)
        wait_for(lambda: keep_awake(USB), "keep-awake stream")
        send("hide")
        require(keep_awake(USB), "Keep-awake stopped on panel close")
        send("show")
        click("OpenOutputPicker")
        click("KeepAwakeOff", USB)
        profile("keep_awake", False, USB)
        wait_for(lambda: not keep_awake(USB), "stop keep-awake stream")
        click("OutputUse", BT)
        wait_for(lambda: default("sink") == BT + ".1", "Bluetooth output")
        route(1)
        speaker = "alsa_loopback_device.stereo." + SPEAKER
        with running("pw-play", "--properties", "{ node.name=panel-playback }", "--raw", "--rate", "48000",
                     "--format", "s16", "--channels", "1", home / "vowels.raw"):
            wait_for(lambda: active_link("panel-playback", BT + ".1"), "playback starts on Bluetooth")
            click("OutputUse", SPEAKER)
            wait_for(lambda: default("sink") == speaker, "one speaker click with Bluetooth connected")
            wait_for(lambda: active_link("panel-playback", speaker), "existing playback follows speaker")
            route(4)
            click("OutputUse", BT)
            wait_for(lambda: default("sink") == BT + ".1", "return to Bluetooth")
            wait_for(lambda: active_link("panel-playback", BT + ".1"), "existing playback returns to Bluetooth")
        click("CloseOverlay")
        route(1)
        send("hide")
        shared.run("wpctl", "set-default", str(node_id(speaker)))
        route(4)
        send("show")
        for mic in (USB_MIC, BT_MIC):
            click("OpenMicPicker")
            click("MicUse", mic)
            target = mic + ".1" if mic == BT_MIC else mic
            wait_for(lambda: default("source") == target, target)
            wait_for(lambda: not has_recorder(target), "no external standby capture")
            click("Record", "start")
            wait_for(lambda: status()["recording"] == "1" and has_recorder(target), "external recording")
            time.sleep(0.45)
            click("Record", "stop")
            wait_for(lambda: status()["recording"] == "0" and not has_recorder(target), "external release")
            clip = status()
            require(clip["external"] == "1" and float(clip["peak"]) > -100, clip)
            click("UseBuiltinMic")
            wait_for(lambda: default("source") == shared.FRAME_MIC, "restore built-in mic")
            route(4)

        def record(close=False, auto=False):
            before = int(status().get("clip", "0"))
            click("Record", "start")
            wait_for(lambda: status()["recording"] == "1", "record start")
            if auto:
                wait_for(lambda: status()["recording"] == "0", "automatic recording limit", 13)
            else:
                time.sleep(0.48)
                if close:
                    send("hide")
                else:
                    click("Record", "stop")
            wait_for(lambda: int(status().get("clip", "0")) > before, "retained clip")
            if close:
                send("show")
            clip = status()
            require(clip["known"] == "1" and clip["mode"] == "4" and float(clip["peak"]) > -100, clip)
            if auto:
                require(int(clip["frames"]) == 480000, clip)
            return clip

        # The first click after a selection must work without waiting for a
        # separate probe, reopening the panel or starting a second recording.
        click("NoiseModeMenu")
        click("NoiseModePick", "fft-legacy")
        route(3)
        click("NoiseModeMenu")
        click("NoiseModePick", "fft-v2")
        record(close=True)
        for _ in range(4):
            record()
        last = record(auto=True)
        require(last["history"] == "5" and last["oldest"] == "4", f"Wrong eviction: {last}")
        click("Play")
        wait_for(lambda: status()["playing"] != "0", "history playback")
        click("Play")
        wait_for(lambda: status()["playing"] == "0", "manual stop")
        click("ExportRecording")
        directory = home / ".local/share/frame-mic-tuner/recordings"
        wait_for(lambda: list(directory.glob("*.wav")), "WAV export")
        wav, = directory.glob("*.wav")
        require("_ns-fft-v2_test-8_ec-off_agc-na_mic-frame-mic_out-frame-speaker" in wav.name, wav)
        with wave.open(str(wav)) as f:
            require((f.getnchannels(), f.getsampwidth(), f.getframerate(), f.getnframes()) == (1, 2, 48000, 480000)
                    and any(f.readframes(2400)), f.getparams())
        click("Play")
        click("DeleteRecording")
        wait_for(lambda: status()["history"] == "4" and status()["playing"] == "0", "delete while playing")
        require(wav.exists(), "Deleting history removed an export")
        # Export another clip repeatedly, exercising duplicate filenames and
        # rotation without touching unrelated files in the recordings folder.
        other = directory / "unrelated.wav"
        other.touch()
        for _ in range(20):
            click("ExportRecording")
        wait_for(lambda: not wav.exists(), "oldest export rotated")
        require(len(list(directory.glob("voice-*.wav"))) == 20 and other.exists(), "export retention")
        # Only the system RNN must record through the shared path. FFT can
        # keep processing the pre-noise tap independently of a game switch.
        click("NoiseModeMenu")
        click("NoiseModePick", "steamos-rnn")
        route(2)
        profile("noise_mode", "steamos-rnn")
        time.sleep(1.5)
        click("Record", "start")
        wait_for(lambda: status()["recording"] == "1", "mixed recording")
        time.sleep(0.45)
        shared.run("wpctl", "settings", shared.NOISE_MODE_KEY, "5")
        route(5)
        time.sleep(0.45)
        click("Record", "stop")
        wait_for(lambda: status()["history"] == "5", "mixed clip")
        mixed = status()
        require(mixed["known"] == "0" and float(mixed["peak"]) > -100, mixed)
        click("ExportRecording")
        wait_for(lambda: list(directory.glob("*_ns-unknown_ns-setting-steamos-rnn_test-9_*_mic-unknown_*.wav")), "mixed export")
        click("NoiseModeMenu")
        click("NoiseModePick", "fft-v2")
        route(4)
        profile("noise_mode", "fft-v2")
        click("Quit")
        click("Quit")
    with driver(root, env=env) as send:
        wait_for(lambda: send(f"has {actions['NoiseModeMenu']}")["ok"] == "1", "restored advanced tab")
        require(status()["history"] == "0", "In-memory history survived restart")
        route(4)
        click("Quit")
        click("Quit")
    require(visited == set(actions), f"Untested panel actions: {set(actions) - visited}")
    print("PASS panel actions", len(visited), flush=True)


def check_stress(root, home, loopback, capture, running, compat):
    app = root / shared.APP
    game = home / "stress.raw"

    def switch(option, value):
        subprocess.run([app, "--set-" + option, "on" if value else "off"], check=True,
                       timeout=15, stdout=subprocess.DEVNULL)

    def route(mode, ec, agc):
        name = {1: None, 2: "ns_source", 3: "frame_mic_denoise_source", 4: "frame_mic_fft_v2_source"}[mode]
        if not compat and mode != 2:
            name = "frame_mic_live_noise_source"
        capture(mode, loopback, name, ("echo_cancel" if agc else "frame_mic_ec") if ec else "eq")

    def epoch():
        return shared.metadata(shared.graph(), "filters")["frame-mic.capture-epoch"]

    cmd = ["pw-record", "--target", shared.FRAME_MIC, "--channels", "2", "--latency", "10ms", "--raw", game]
    with driver(root, "--voice-lab") as send:
        # Change each toggle while a native RNN handoff is in flight.
        with running(*cmd):
            switch("echo", True)
            route(4, True, True)
            transitions = [("gain", 1, 0), ("gain", 1, 1), ("echo", 0, 1), ("echo", 1, 1),
                           ("gain", 1, 0), ("echo", 0, 0), ("echo", 1, 0), ("gain", 1, 1)]
            for i, (option, ec, agc) in enumerate(transitions):
                mode = (3 if compat else 1) if i % 2 else 2
                with subprocess.Popen([app, "--set-steady" if mode == 3 else "--set-ns", "off" if mode == 1 else "on"],
                                      stdout=subprocess.DEVNULL) as other:
                    try:
                        wait_for(lambda: (shared.metadata(shared.graph(), "filters") or {}).get("frame-mic.compat-prepare")
                                 or other.poll() is not None, "handoff preparation", 5)
                        require(other.poll() is None, f"Missed handoff {i}")
                        switch(option, ec if option == "echo" else agc)
                        require(other.wait(timeout=15) == 0, f"handoff {i}")
                    finally:
                        if other.poll() is None:
                            other.kill()
                route(mode, ec, agc)
                print("PASS handoff", i, option, verify_clip(send, mode, ec, agc), flush=True)

        for mode in (4, 2):
            require(send(f"select {mode}")["error"] == "0", f"PTT selection {mode}")
            for ec, agc in ((1, 0), (0, 0), (0, 1), (1, 1)):
                switch("echo", ec)
                switch("gain", agc)
                route(mode, ec, agc)
                before = epoch()
                for i in range(4):
                    game.unlink(missing_ok=True)
                    with running(*cmd):
                        time.sleep(0.18)
                        require(epoch() == before, f"PTT rebuilt the chain {mode}/{ec}/{agc}/{i}")
                    data = game.read_bytes()
                    require(len(data) >= 9600 and any(data[:9600]), f"PTT lost audio {mode}/{ec}/{agc}/{i}")
                print("PASS rapid PTT", mode, ec, agc, verify_clip(send, mode, ec, agc), flush=True)

    with running(*cmd):
        for i in range(100):
            switch("gain" if i % 2 else "echo", bool((i // 2) % 2))
            if i % 20 == 19:
                route(2, True, True)
                require(any(game.read_bytes()[-9600:]), f"Silent after {i+1} writes")
                print("PASS writes", i + 1, flush=True)


def check_devices(root, home, loopback, capture, running):
    speaker = "alsa_loopback_device.stereo." + SPEAKER
    game = home / "devices.raw"
    with running("pw-record", "--target", shared.FRAME_MIC, "--channels", "2", "--raw", game), \
            driver(root, "--voice-lab") as send:
        shared.run("wpctl", "settings", "frame-mic.echo-cancel", "true")
        for mode in (4, 2):
            require(send(f"select {mode}")["error"] == "0", f"Device selection {mode}")
            for gain in (True, False):
                subprocess.run([root / shared.APP, "--set-gain", "on" if gain else "off"],
                               check=True, timeout=12, stdout=subprocess.DEVNULL)
                for output in (BT + ".1", speaker, USB, speaker):
                    shared.run("wpctl", "set-default", str(node_id(output)))
                    wait_for(lambda: default("sink") == output, output)
                    ec = output == speaker
                    expected = ("echo_cancel" if gain else "frame_mic_ec") if ec else "eq"
                    capture(mode, loopback, "ns_source" if mode == 2 else "frame_mic_live_noise_source", expected)
                    offset = game.stat().st_size
                    print("PASS device", output, mode, gain, verify_clip(send, mode, ec, gain), flush=True)
                    with game.open("rb") as f:
                        f.seek(offset + 8192)
                        require(any(f.read()), f"Game silenced by {output}")


FAULTS = {"fault-ec": "frame_mic_ec_capture", "fault-live": "frame_mic_live_noise_capture",
          "fault-rnn-compat": "ns_capture", "fault-fft-compat": "frame_mic_fft_v2_capture"}


def fault_tracker(home, tracker, suite):
    # Block one input in a private copy of the lab policy, leaving the
    # application's fallback selection and recovery timers untouched.
    anchor = '    local target_name = target and target:get_property ("node.name")'
    source = tracker.read_text()
    require(source.count(anchor) == 1, "Tracker target hook changed")
    cut = f'''    if lab_cut and name == "{FAULTS[suite]}" then
      event:set_data ("target", nil)
      return
    end
'''
    path = home / tracker.name
    path.write_text("local lab_cut = true\nCore.timeout_add (7500, function () lab_cut = false return false end)\n"
                    + source.replace(anchor, cut + anchor))
    return path


def check_fault(suite, home, loopback, capture, running):
    pcm = home / "fault.raw"
    expected = "bypass" if suite == "fault-live" else "fallback"
    seen = set()
    deadline = time.monotonic() + 21
    record = ("pw-record", "--target", shared.FRAME_MIC, "--channels", "2", "--raw")
    with ExitStack() as game:
        game.enter_context(running(*record, pcm))
        released = False
        while time.monotonic() < deadline:
            graph = shared.graph()
            nodes = {o["id"]: shared.node_props(o).get("node.name") for o in graph if o["type"].endswith(":Node")}
            active = {nodes.get(o["info"]["output-node-id"]) for o in graph
                      if o["type"].endswith(":Link") and o["info"]["state"] == "active"}
            status = shared.metadata(graph, "filters").get("frame-mic.capture-status")
            require(not active.intersection({"echo_cancel_source", "echo_cancel_fallback_source", "dsp_source"}),
                    f"{suite}: unwanted AGC during {status}")
            if status == expected and suite == "fault-ec":
                require("frame_mic_ec_source" not in active, "EC fault did not bypass EC")
                # EC recovery is intentionally retried on the next idle window.
                if not released and time.monotonic() > deadline - 13:
                    require(any(pcm.read_bytes()[-9600:]), "Silent during EC fallback")
                    game.close()
                    released = True
            if status == "ready" and expected in seen:
                break
            seen.add(status)
            time.sleep(0.08)
        else:
            raise RuntimeError(f"{suite}: expected {expected} then ready, saw {seen}")
        mode = 2 if suite == "fault-rnn-compat" else 4
        source = {"fault-rnn-compat": "ns_source", "fault-fft-compat": "frame_mic_fft_v2_source"}
        capture(mode, loopback, source.get(suite, "frame_mic_live_noise_source"), "frame_mic_ec")
        if released:
            pcm = home / "reopened.raw"
            game.enter_context(running(*record, pcm))
        offset = 0 if released else pcm.stat().st_size
        time.sleep(0.4)
        require(any(pcm.read_bytes()[offset + 8192:]), f"{suite}: recovery silent")
    print("PASS", suite, expected, "-> ready", flush=True)


def check_roaming(home, loopback, capture, running):
    """Follow defaults with one unpinned game and remove both virtual inputs."""
    game = home / "roaming.raw"
    speaker = "alsa_loopback_device.stereo." + SPEAKER
    bt_in, bt_out = BT_MIC + ".1", BT + ".1"

    def game_input(name):
        graph = shared.graph()
        nodes = {o["id"]: shared.node_props(o).get("node.name") for o in graph if o["type"].endswith(":Node")}
        return {nodes.get(link["output-node-id"]) for o in graph if o["type"].endswith(":Link")
                and (link := o["info"])["state"] == "active" and nodes.get(link["input-node-id"]) == "roaming"} == {name}

    def flowing(name):
        wait_for(lambda: game_input(name), f"game follows {name}")
        with game.open("rb") as pcm:
            pcm.seek(0, os.SEEK_END)
            time.sleep(0.35)
            require(any(pcm.read()[8192:]), f"No new samples from {name}")

    with running("pw-record", "-P", "node.name=roaming", "--channels", "1", "--raw", game):
        for mic, sink in ((USB_MIC, USB), (bt_in, bt_out), (shared.FRAME_MIC, bt_out),
                          (shared.FRAME_MIC, USB), (shared.FRAME_MIC, speaker)):
            shared.run("wpctl", "set-default", str(node_id(sink)))
            shared.run("wpctl", "set-default", str(node_id(mic)))
            wait_for(lambda: default("sink") == sink and default("source") == mic, "device pair")
            flowing(mic)
        for mic in (USB_MIC, bt_in):
            shared.run("wpctl", "set-default", str(node_id(mic)))
            flowing(mic)
            shared.run("pw-cli", "destroy", str(node_id(mic)))
            wait_for(lambda: default("source") == shared.FRAME_MIC, "unplug fallback")
            flowing(shared.FRAME_MIC)
            capture(4, loopback)
            print("PASS unplug", mic, flush=True)


def check_repairs(home, loopback, capture, running):
    pcm = home / "stereo.raw"
    ports = capture(4, loopback)
    with running("pw-record", "--target", shared.FRAME_MIC, "--channels", "2", "--format", "s16",
                 "--rate", "48000", "--raw", pcm):
        for index in range(10):
            out, inp = sorted(ports)[index % 2]
            shared.run("pw-link", "-d", str(out), str(inp))
            require(capture(4, loopback) == ports, "Repair replaced the live ports")
            with pcm.open("rb") as f:
                f.seek(0, os.SEEK_END)
                time.sleep(0.4)
                samples = memoryview(f.read()[-19200:]).cast("h")
                require(len(samples) == 9600 and any(samples) and samples[::2] == samples[1::2],
                        f"Stereo not restored on repair {index + 1}")
        print("PASS alternating channel repairs", index + 1, flush=True)
