"""Cold-start an unpacked release on Linux ARM64 in a disposable audio test container.

Run from the checkout with a C++17 compiler, PipeWire 1.6.8 and WirePlumber 0.5.18 as a non-root user
    dbus-run-session -- python3 -B tests/pipewire_startup.py /path/to/frame-mic-tuner core
"""

from array import array
from contextlib import contextmanager
import json
import math
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile
import time


@contextmanager
def running(*command):
    process = subprocess.Popen(command)
    try:
        yield process
        if process.poll() is not None:
            raise RuntimeError(f"{command} exited early with status {process.returncode}")
    finally:
        process.terminate()
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            raise


def check_graph(wp, host_running, loopback):
    deadline = time.monotonic() + 5
    # Check through a filter-host timer tick so shutdown doesn't race the
    # asynchronous activation of the capture probe.
    settled = False
    while True:
        objects = shared.graph()
        nodes = [shared.node_props(obj).get("node.name") for obj in objects
                 if obj.get("type") == "PipeWire:Interface:Node"]
        monitors = [obj for obj in objects if obj.get("type") == "PipeWire:Interface:Port"
                    and shared.node_props(obj).get("object.path", "").startswith("frame_mic_protected_silence:monitor_")]
        loop_state = next((obj["info"]["state"] for obj in objects if obj["type"] == "PipeWire:Interface:Node"
                           and shared.node_props(obj).get("node.name") == loopback), None)
        ready = (loop_state not in (None, "error") and shared.tracker_ready(objects, str(wp.pid))
                 and len(monitors) == (2 if host_running else 0)
                 and all(nodes.count(name) == int(host_running) for name in (
                     "frame_mic_protected_silence", "frame_mic_live_noise_source", "frame-mic-tuner-capture-health")))
        if ready and settled:
            if host_running:
                clients = [shared.node_props(obj) for obj in objects if obj["type"] == "PipeWire:Interface:Client"
                           and shared.node_props(obj).get("application.process.binary") == shared.APP]
                if not clients or any(client.get("pipewire.access") != "unrestricted" for client in clients):
                    raise RuntimeError("A filter or probe connected without manager access")
                # Unlike pw-dump, ordinary clients must still be unable to see these sources.
                visible = subprocess.check_output(["pw-cli", "list-objects", "Node"], text=True)
                if "frame_mic_live_noise_source" in visible or shared.FRAME_MIC not in visible:
                    raise RuntimeError("The test session is not hiding internal mic sources")
            shared.run("wpctl", "status", timeout=3)
            return
        settled = ready
        if time.monotonic() >= deadline:
            raise RuntimeError(f"Graph did not settle with {host_running=}, {loop_state=}, {len(monitors)=}, {nodes=}")
        time.sleep(0.1)


def fixture_setting(key, *args):
    # These commands drive the fixture directly, outside the app's retry path.
    # wpctl can report a missing setting or rejected write with exit status 0.
    for _ in range(3):
        result = shared.run("wpctl", "settings", key, *args)
        if not result.stdout.startswith(("Failed to set setting '", "Setting '")):
            return result.stdout
        time.sleep(0.05)
    raise RuntimeError(f"Fixture wpctl failure for {key}: {result.stdout}")


def check_capture(mode, loopback, source="frame_mic_live_noise_source", echo=None, *, warm=True):
    deadline = time.monotonic() + 4
    while True:
        objects = shared.graph()
        metadata = shared.metadata(objects, "filters") or {}
        request = int(metadata.get("frame-mic.live-noise-request", 0))
        state = int(metadata.get("frame-mic.live-noise-state", 0))
        nodes = {obj["id"]: shared.node_props(obj).get("node.name") for obj in objects
                 if obj["type"] == "PipeWire:Interface:Node"}
        channels = {obj["id"]: shared.node_props(obj).get("audio.channel") for obj in objects
                    if obj["type"] == "PipeWire:Interface:Port"}
        ports = {(link["output-port-id"], link["input-port-id"]) for obj in objects
                 if obj["type"] == "PipeWire:Interface:Link" and (link := obj["info"])["state"] == "active"
                 and nodes.get(link["output-node-id"]) == source and nodes.get(link["input-node-id"]) == loopback}
        stereo = {(channels.get(out), channels.get(inp)) for out, inp in ports} == {("FL", "FL"), ("FR", "FR")}
        confirmed = (request & 7 == mode and state >> 16 == request >> 3 and (state >> 8) & 7 == mode
                     if source == "frame_mic_live_noise_source"
                     else str(metadata.get("frame-mic.capture-epoch", "")).startswith(f"{mode}/"))
        if echo is not None:
            links = {(nodes.get(link["output-node-id"]), nodes.get(link["input-node-id"]))
                     for obj in objects if obj["type"] == "PipeWire:Interface:Link"
                     and (link := obj["info"])["state"] == "active"}
            # With independent filters and NS off, EQ or EC feeds the
            # loopback directly. These are mono sources.
            capture = loopback if source is None else source.removesuffix("_source") + "_capture"
            confirmed &= {src for src, dst in links if dst == capture} == {echo + "_source"}
            if echo != "eq":
                confirmed &= ("eq_source", echo + "_capture") in links
            if echo == "frame_mic_ec":
                confirmed &= not any(src in ("echo_cancel_source", "echo_cancel_fallback_source", "dsp_source")
                                     for src, _ in links)
        if metadata.get("frame-mic.capture-status") == ("ready" if warm else "disabled") and confirmed and (source is None or stereo):
            if source == "ns_source" and (request & 7 == 2 or metadata.get("frame-mic.live-noise-in-path")):
                raise RuntimeError("SteamOS RNN must run on the native capture path only")
            return ports
        if time.monotonic() >= deadline:
            probe = next((shared.node_props(obj) for obj in objects
                          if nodes.get(obj.get("id")) == "frame-mic-tuner-capture-health"), {})
            raise RuntimeError(f"Capture not ready for mode {mode}, {echo=}: {metadata}, loopback ports={ports}, "
                               f"probe={probe.get('frame-mic.capture-health')}, epoch={probe.get('frame-mic.capture-epoch')}")
        time.sleep(0.05)


MODES = {1: "off", 2: "steamos-rnn", 3: "fft-legacy", 4: "fft-v2", 5: "xiphrnn", 6: "fft-v3"}
LIVE = "frame_mic_live_noise_source"
INDEPENDENT = {1: None, 2: "ns_source", 3: "frame_mic_denoise_source", 4: "frame_mic_fft_v2_source",
               5: "frame_mic_xiphrnn_source", 6: "frame_mic_fft_v3_source"}


def check_matrix(root, recording, loopback, compat):
    with lab.driver(root, "--voice-lab") as send:
        exercise_switches(root, recording, loopback, compat, send)


def exercise_switches(root, recording, loopback, compat, send):
    # Visit all four EC/AGC states one switch at a time without closing the game stream.
    covered = set()
    # Retain the legacy -> Xiph -> experimental -> v2 -> off handoffs.
    for mode in ((3, 5, 6, 4, 1, 2) if compat else MODES):
        source = INDEPENDENT[mode] if compat or mode == 2 else LIVE
        case = f"host={'independent' if compat else 'live'} mode={MODES[mode]}"
        lab.require(send(f"select {mode}")["error"] == "0", f"Selection failed: {case}")
        check_capture(mode, loopback, source, echo="eq")
        check_fresh_pcm(recording, case)
        if not compat:
            check_controls(root, mode)
        echo, gain = False, True
        steps = ("echo", "gain") * 2 + ("gain", "echo") * 2
        for option in steps:
            if option == "echo":
                echo = not echo
                key, value = "frame-mic.echo-cancel", echo
            else:
                gain = not gain
                key, value = "frame-mic.auto-gain", gain
            label = f"{case} ec={int(echo)} agc={int(gain)}"
            subprocess.run([root / shared.APP, "--set-" + option, "on" if value else "off"],
                           check=True, timeout=12, stdout=subprocess.DEVNULL)
            readback = fixture_setting(key)
            if f"Saved: {str(value).lower()}" not in readback:
                raise RuntimeError(f"{label} did not persist {key}: {readback}")
            expected = ("echo_cancel" if gain else "frame_mic_ec") if echo else "eq"
            check_capture(mode, loopback, source, echo=expected)
            check_fresh_pcm(recording, label)
            covered.add((mode, echo, gain, option))
            print("PASS", label, option, lab.verify_clip(send, mode, echo, gain), flush=True)
    if len(covered) != 8 * len(MODES):
        raise RuntimeError(f"Incomplete EC/AGC matrix: {covered}")
    print(f"PASS {len(covered)} directional cases ({'independent' if compat else 'live'})", flush=True)


def check_fresh_pcm(recording, change, muted=False):
    # Ignore one buffered block from before the switch.
    with recording.open("rb") as pcm:
        pcm.seek(0, os.SEEK_END)
        time.sleep(0.4)
        data = pcm.read()[8192:]
        if len(data) < 4800 or any(data) == muted:
            raise RuntimeError(f"Unexpected PCM after {change}: {len(data)} bytes, silent={not any(data)}")


def check_mute(root, recording):
    shared.write_state(shared.user_paths()[2], shared.make_state(False))
    for muted in (True, False):
        subprocess.run([sys.executable, "-B", root / "uninstall.py", "--set-mute", str(int(muted))],
                       check=True, timeout=12)
        check_fresh_pcm(recording, f"mute={muted}", muted=muted)
    print("PASS mute/unmute", flush=True)


def check_controls(root, mode):
    # Check the target and sibling controls, even when the CLI reports success.
    target = "ns_capture" if mode == 2 else "frame_mic_live_noise_capture"

    def controls():
        node = next(obj for obj in shared.graph() if obj["type"] == "PipeWire:Interface:Node"
                    and shared.node_props(obj).get("node.name") == target)
        params = next(p["params"] for p in node["info"]["params"]["Props"]
                      if "noise_suppressor_mono:VAD Threshold (%)" in p.get("params", []))
        return {key.removeprefix("noise_suppressor_mono:"): value
                for key, value in zip(params[::2], params[1::2])}

    strength = {3: "Legacy", 4: "FFT-v2", 6: "FFT-Experimental"}
    if mode in strength:
        changes = [("steady-db", strength[mode] + " Strength (dB)", 7)]
    elif mode == 2:
        changes = [("ns-vad", "VAD Threshold (%)", 12), ("ns-grace", "VAD Grace Period (ms)", 250)]
    else:
        return
    initial = controls()
    expected = {key: value for key, value in initial.items() if "Strength" in key or "VAD" in key}
    for option, key, value in changes + [(opt, k, initial[k]) for opt, k, _ in changes]:
        subprocess.run([root / shared.APP, "--set-" + option, str(value)], check=True,
                       stdout=subprocess.DEVNULL, timeout=12)
        expected[key] = value
        actual = controls()
        if not expected.items() <= actual.items():
            raise RuntimeError(f"{option}={value}: expected {expected}, got {actual}")
    print("PASS controls", MODES[mode], flush=True)


def check_voice(root, mode, external=False):
    # Use the application's VoiceCheck path and its verified route, including
    # playback completion. A successful exit alone also accepts silent clips.
    result = subprocess.run([root / shared.APP, "--test-record", "0.5"], timeout=16,
                            capture_output=True, text=True)
    events = {}
    for line in result.stderr.splitlines():
        if "event=voice." in line:
            fields = dict(word.split("=", 1) for word in line.split() if "=" in word)
            events[fields["event"]] = fields
    start = events.get("voice.record_started", {})
    end = events.get("voice.record_finished", {})
    play = events.get("voice.play_finished", {})
    route = "bypass" if external else MODES[mode]
    if (result.returncode or start.get("input") != ("external" if external else "built_in")
            or start.get("noise_prepared") != "1" or end.get("noise_verified") != "1"
            or end.get("noise_start") != route or end.get("noise_end") != route
            or end.get("reason") != "user_stop" or int(end.get("frames", 0)) < 19200
            or float(end.get("peak_dbfs", -120)) <= -100 or play.get("reason") != "drained"
            or play.get("frames") != end["frames"]):
        raise RuntimeError(f"Voice Check failed for {route}: {result.stderr} {result.stdout}")
    print("PASS Voice Check", route, end["frames"], end["peak_dbfs"], flush=True)


def set_input(name):
    node = next(obj for obj in shared.graph() if obj["type"] == "PipeWire:Interface:Node"
                and shared.node_props(obj).get("node.name") == name)
    shared.run("wpctl", "set-default", str(node["id"]))
    deadline = time.monotonic() + 3
    while (shared.metadata(shared.graph(), "default") or {}).get("default.audio.source", {}).get("name") != name:
        if time.monotonic() >= deadline:
            raise RuntimeError(f"Could not select {name}")
        time.sleep(0.05)


def check_reopen(root, home, loopback):
    for mode in (2, 1, 3, 5, 6, 4):
        fixture_setting(shared.NOISE_MODE_KEY, str(mode))
        source = "ns_source" if mode == 2 else LIVE
        ports = check_capture(mode, loopback, source, echo="eq")
        for attempt in range(2):
            pcm = home / f"ptt-{mode}-{attempt}.raw"
            with running("pw-record", "--target", shared.FRAME_MIC, "--channels", "1", "--rate", "48000",
                         "--format", "s16", "--latency", "10ms", "--raw", pcm):
                time.sleep(0.3)
            data = pcm.read_bytes()
            if len(data) < 9600 or not any(data[:4800]) or not any(data[-4800:]):
                raise RuntimeError(f"PTT {pcm.name}: missing audio, {len(data)} bytes")
        if check_capture(mode, loopback, source, echo="eq") != ports:
            raise RuntimeError(f"PTT changed the prepared ports for {MODES[mode]}")
        print("PASS PTT", MODES[mode], flush=True)
        check_voice(root, mode)

    # An untargeted game must follow the selected USB mic directly, even
    # while the internal path changes algorithm and Voice Check opens.
    usb = "alsa_input.usb-test"
    set_input(usb)
    check_voice(root, 4, external=True)
    recording = home / "usb.raw"
    with running("pw-record", "-P", "node.name=test-usb-game", "--channels", "1", "--raw", recording):
        for mode in (2, 4):
            fixture_setting(shared.NOISE_MODE_KEY, str(mode))
            check_capture(mode, loopback, "ns_source" if mode == 2 else LIVE)
            check_fresh_pcm(recording, f"USB game, internal mode={mode}")
            objects = shared.graph()
            nodes = {obj["id"]: shared.node_props(obj).get("node.name") for obj in objects
                     if obj["type"] == "PipeWire:Interface:Node"}
            sources = {nodes.get(link["output-node-id"]) for obj in objects
                       if obj["type"] == "PipeWire:Interface:Link" and (link := obj["info"])["state"] == "active"
                       and nodes.get(link["input-node-id"]) == "test-usb-game"}
            if sources != {usb}:
                raise RuntimeError(f"USB mic must feed the game directly: {sources}")
        check_voice(root, 4, external=True)
    set_input(shared.FRAME_MIC)
    check_capture(4, loopback, echo="eq")
    check_voice(root, 4)


def check_tag_recovery(loopback, ports):
    # The 0.6.5 failure had an unchanged capture node with the LADSPA
    # midpoint (32767.5) instead of the tag assigned by the host.
    control = "noise_suppressor_mono:Graph tag"

    def read_tag():
        node = next(obj for obj in shared.graph() if obj["type"] == "PipeWire:Interface:Node"
                    and shared.node_props(obj).get("node.name") == "frame_mic_live_noise_capture")
        params = next(p["params"] for p in node["info"]["params"]["Props"] if control in p.get("params", []))
        return node["id"], shared.node_props(node)["object.serial"], params[params.index(control) + 1]

    original = read_tag()
    if not original[2] or original[2] == 32767.5:
        raise RuntimeError(f"Missing initial live graph tag: {original}")
    shared.run("pw-cli", "set-param", str(original[0]), "Props", f'{{ params = [ "{control}" 32767.5 ] }}')
    fixture_setting(shared.NOISE_MODE_KEY, "3")
    if check_capture(3, loopback) != ports or read_tag() != original:
        raise RuntimeError("A reset graph tag must recover without replacing the capture or its links")


def interrupt_metadata_reader(wp):
    # On 1.6.8 an interrupted initial bind can suppress all subsequent
    # notifications on existing subscriptions to this exported metadata.
    # Pause only the fixture's WirePlumber to hold the initial pong.
    wp.send_signal(signal.SIGSTOP)
    try:
        with subprocess.Popen(["pw-metadata", "-n", "filters"],
                              env=dict(os.environ, PIPEWIRE_REMOTE="pipewire-0-manager"),
                              stdout=subprocess.DEVNULL) as reader:
            time.sleep(0.25)
            if reader.poll() is not None:
                raise RuntimeError("The test reader exited before the interrupted bind")
            reader.kill()
            reader.wait(timeout=2)
        time.sleep(0.15)
    finally:
        wp.send_signal(signal.SIGCONT)


def check_settings_recovery(root, home, loopback, ports):
    # Each of these real wpctl failures exits with code 0. Reject one read,
    # write and save, then delegate to the actual session for verification.
    wrapper = home / "wpctl"
    wrapper.write_text("""#!/bin/sh
# The standalone panel/CLI and its children must also use manager access.
case "$PIPEWIRE_REMOTE" in
    *pipewire-0-manager*) ;;
    *) echo "Missing PipeWire manager connection" >&2; exit 1 ;;
esac
case "$*" in
    "settings --save frame-mic.auto-gain false") step=gain ;;
    "settings --save frame-mic.echo-cancel true") step=echo ;;
    "settings frame-mic.noise-mode") step=read ;;
    "settings frame-mic.noise-mode 3") step=write ;;
    "settings --save frame-mic.noise-mode") step=save ;;
esac
if [ -n "$step" ] && mkdir "$HOME/rejected-$step" 2>/dev/null; then
    if [ "$step" = gain ] || [ "$step" = echo ]; then
        echo "Failed to update and save setting '$3' to: $4"
    elif [ "$step" = write ]; then
        echo "Failed to set setting 'frame-mic.noise-mode' to: 3"
    else
        echo "Setting 'frame-mic.noise-mode' not found"
    fi
    exit 0
fi
exec "$REAL_WPCTL" "$@"
""")
    wrapper.chmod(0o700)
    env = dict(os.environ, LC_ALL="C", PATH=f"{home}:{os.environ['PATH']}", REAL_WPCTL=shutil.which("wpctl"))
    subprocess.run([root / "frame-mic-tuner", "--set-steady", "on"], env=env, check=True, timeout=12)
    for option, value in (("gain", "off"), ("echo", "on"), ("echo", "off"), ("gain", "on")):
        subprocess.run([root / shared.APP, "--set-" + option, value], env=env, check=True, timeout=12)
    if not all((home / f"rejected-{step}").is_dir() for step in ("read", "write", "save", "gain", "echo")):
        raise RuntimeError("The app did not exercise all five wpctl failures")
    readback = fixture_setting(shared.NOISE_MODE_KEY)
    if "Saved: 3" not in readback or check_capture(3, loopback) != ports:
        raise RuntimeError(f"Did not apply and persist the switch: {readback}")


def check_restart(root, home, wp, loopback, filters, template):
    # Reproduce the ordering where Legacy registers after the other filters.
    start = template.index("    { name = libpipewire-module-filter-chain")
    end = template.index("\n    }\n", template.index("steamos.mic_filter", start)) + 7
    last = template.rindex("]")
    filters.write_text(template[:start] + template[end:last] + template[start:end] + template[last:])
    fixture_setting("frame-mic.auto-gain", "false")
    fixture_setting("frame-mic.echo-cancel", "true")
    game = home / "restart.raw"
    with running("pw-record", "--target", shared.FRAME_MIC, "--channels", "2", "--raw", game):
        for attempt in range(2):
            with running(sys.executable, "-B", root / "uninstall.py", "--run-filters", filters):
                check_graph(wp, True, loopback)
                check_capture(4, loopback, echo="frame_mic_ec")
                check_fresh_pcm(game, f"host start {attempt}")
                if attempt == 0:
                    for mode in (5, 6, 1, 3, 4) * 5:
                        fixture_setting(shared.NOISE_MODE_KEY, str(mode))
                        time.sleep(0.035)
                    check_capture(4, loopback, echo="frame_mic_ec")
                    check_fresh_pcm(game, "25 rapid selections")
                else:
                    for option, value, mode in (("steady", "on", 3), ("ns", "off", 3),
                                                ("steady", "off", 1), ("ns", "on", 2),
                                                ("steady", "off", 2), ("ns", "off", 1)):
                        subprocess.run([root / shared.APP, "--set-" + option, value], check=True,
                                       timeout=12, stdout=subprocess.DEVNULL)
                        check_capture(mode, loopback, "ns_source" if mode == 2 else LIVE, "frame_mic_ec")
                        check_fresh_pcm(game, f"{option} {value} -> {mode}")
            check_graph(wp, False, loopback)
            graph = shared.graph()
            nodes = {o["id"]: shared.node_props(o).get("node.name") for o in graph if o["type"].endswith(":Node")}
            if any(o["type"].endswith(":Link") and o["info"]["state"] == "active"
                   and nodes.get(o["info"]["output-node-id"]) in ("echo_cancel_source", "echo_cancel_fallback_source",
                                                                 "dsp_source") for o in graph):
                raise RuntimeError("Host shutdown restored AGC")
    print("PASS late Legacy registration, rapid selections and game across host restart", flush=True)


def write_vowels(path):
    # A steady sine can legitimately be silenced by RNNoise and FFT-v3.
    # Sweep the pitch of a harmonic signal through two vowel formants.
    samples = array("h")
    phase = 0.0
    for i in range(48000):
        t = math.tau * i / 48000
        pitch = 145 + 30 * math.sin(2 * t)
        phase += math.tau * pitch / 48000
        envelope = 0.6 + 0.4 * math.sin(5 * t)
        value = sum(math.sin(k * phase) * (
            1 / k + math.exp(-((k * pitch - 700) / 110) ** 2)
            + 0.6 * math.exp(-((k * pitch - 1200) / 150) ** 2)) for k in range(1, 16))
        samples.append(int(1500 * envelope * value))
    with path.open("wb") as output:
        for _ in range(600):
            samples.tofile(output)


def check_idle(home, loopback):
    def released():
        graph = shared.graph()
        probes = [o for o in graph if o["type"].endswith(":Node")
                  and shared.node_props(o).get("node.name") == "frame-mic-tuner-capture-health"]
        # The continuous fixture player can drive passive nodes too.
        # Only an active (non-passive) probe forces capture on its own.
        props = shared.node_props(probes[0]) if len(probes) == 1 else {}
        return (str(props.get("node.passive")).lower() == "true"
                and str(props.get("frame-mic.capture-warm")).lower() == "false"
                and (shared.metadata(graph, "filters") or {}).get("frame-mic.capture-warm") is False)

    fixture_setting("frame-mic.keep-warm", "false")
    lab.wait_for(released, "release warm capture")
    game = home / "cold.raw"
    with running("pw-record", "--target", shared.FRAME_MIC, "--raw", game):
        check_capture(4, loopback, warm=False)
        check_fresh_pcm(game, "cold game")
    lab.wait_for(released, "release after game")
    fixture_setting("frame-mic.keep-warm", "true")
    check_capture(4, loopback)
    print("PASS cold game and rewarm", flush=True)
    fixture_setting(shared.NOISE_MODE_KEY, "0")
    for rnn, steady, expected in ((False, False, 1), (True, False, 2), (True, True, 3), (False, True, 3)):
        fixture_setting("frame-mic.noise-suppression", str(rnn).lower())
        fixture_setting("frame-mic.steady-noise", str(steady).lower())
        check_capture(expected, loopback, "ns_source" if expected == 2 else LIVE)
    print("PASS legacy settings combinations", flush=True)


def test_startup(root, home, suite):
    # Never connect to the user's audio sockets or load their configuration.
    for key in list(os.environ):
        if key.startswith(("XDG_", "PIPEWIRE_", "WIREPLUMBER_", "FRAME_MIC_")):
            del os.environ[key]
    os.environ.update(HOME=str(home), XDG_RUNTIME_DIR=str(home), PIPEWIRE_RUNTIME_DIR=str(home))
    config = home / ".config"
    fragment = shared.wp_dropin(config)
    fragment.parent.mkdir(parents=True)
    policy = root / "contrib/wireplumber"
    tracker = policy / "frame-mic-tracker.lua"
    if suite in lab.FAULTS:
        tracker = lab.fault_tracker(home, tracker, suite)
    fragment.write_text((policy / fragment.name).read_text().replace("@POLICY_ID@", "a" * 32)
                        .replace('"@SCRIPT_PATH@"', json.dumps(str(tracker))))
    # Give the tracker a stock filter for metadata readback and a synthetic
    # stereo device with the Frame's smart-filter target properties.
    raw = shared.FRAME_MIC.removeprefix("alsa_loopback_device.")
    loopback = "alsa_loopback_stream." + raw
    # The upstream default grants unrestricted access on both sockets.
    # Model SteamOS's split so pw-dump can see a graph that normal clients
    # cannot link to, including after a filter host restart.
    (fragment.parent / "85-test-access.conf").write_text("""
    access.permission-managers = [
      { name = "test-default" default_permissions = "rwxm"
        rules = [
          { matches = [ { steamos.mic_filter = true } { node.name = "@RAW_MIC@" } ]
            actions = { set-permissions = "-" } }
        ]
      }
    ]
    access.rules = [
      { matches = [ { access = "default" application.process.binary = "!pipewire" } ]
        actions = { update-props = { permission_manager_name = "test-default" } } }
    ]""".replace("@RAW_MIC@", raw))
    pw = config / "pipewire/pipewire.conf.d"
    pw.mkdir(parents=True)
    shutil.copyfile(Path(__file__).with_name("pipewire_echo.conf"), pw / "echo.conf")
    plugin = home / "test-rnn.so"
    subprocess.run(["c++", "-std=c++17", "-shared", "-fPIC", Path(__file__).with_name("pipewire_rnn.cpp"),
                    "-o", plugin], check=True, timeout=30)
    native_filter = """
      # Native RNN has separate controls and runs in the server.
      { name = libpipewire-module-filter-chain args = {
          filter.graph = {
              nodes = [
                  { type = ladspa name = noise_suppressor_mono plugin = "@RNN@" label = test_rnn
                    control = { "VAD Threshold (%)" = 23 "VAD Grace Period (ms)" = 500 } }
                  { type = builtin name = left label = copy }
                  { type = builtin name = right label = copy }
              ]
              links = [
                  { output = "noise_suppressor_mono:Output" input = "left:In" }
                  { output = "noise_suppressor_mono:Output" input = "right:In" }
              ]
              inputs = [ "noise_suppressor_mono:Input" ]
              outputs = [ "left:Out" "right:Out" ]
          }
          capture.props = { node.name = ns_capture node.passive = true audio.position = [ MONO ] }
          playback.props = {
              node.name = ns_source media.class = Audio/Source audio.position = [ FL FR ]
              steamos.mic_filter = true filter.smart = true filter.smart.disabled = true
              filter.smart.name = filter-chain-ns
              filter.smart.before = [ filter-chain-eq filter-chain-ec-source ]
              filter.smart.target = { media.class = Audio/Source alsa.card_name = "SM8250 LPASS"
                                      device.profile.description = "Mic" }
          }
      } }
"""
    fixture = """
    context.properties = { module.access = false }
    context.modules = [
      { name = libpipewire-module-access args = {
          access.socket = { pipewire-0 = "default" pipewire-0-manager = "unrestricted" }
      } }
      { name = libpipewire-module-loopback args = {
          audio.position = [ FL FR ]
          capture.props = { node.name = fixture_input media.class = Audio/Sink priority.session = 1
                            node.force-quantum = 480 }
          playback.props = { node.name = @RAW_MIC@ media.class = Audio/Source
                             alsa.card_name = "SM8250 LPASS" device.profile.description = "Mic" }
      } }
@NATIVE_FILTER@
    ]
    context.spa-libs = { audiotestsrc = audiotestsrc/libspa-audiotestsrc }
    context.objects = [
      { factory = spa-node-factory args = {
          factory.name = support.node.driver node.name = Mic-Clock node.group = mic-test-clock
          priority.driver = 2200
      } }
      { factory = adapter args = {
          factory.name = audiotestsrc node.name = alsa_input.usb-test media.class = Audio/Source
          audio.position = [ MONO ] audio.channels = 1 audio.rate = 48000
          # Keep the external test clock at the same 10 ms period on first activation.
          priority.session = 100 node.group = mic-test-clock node.driver = false node.force-quantum = 480
          node.param.Props = { live = false volume = 0.15 }
      } }
      { factory = adapter args = {
          factory.name = audiotestsrc node.name = bluez_input.00_11_22_33_44_55.1 media.class = Audio/Source
          audio.position = [ MONO ] audio.channels = 1 audio.rate = 48000
          # Keep the external test clock at the same 10 ms period on first activation.
          priority.session = 100 node.group = mic-test-clock node.driver = false node.force-quantum = 480
          node.param.Props = { live = false volume = 0.15 }
      } }
    ]""".replace("@RAW_MIC@", raw)
    (pw / "test.conf").write_text(fixture.replace("@NATIVE_FILTER@", "" if suite == "missing-rnn" else native_filter)
                                 .replace('"@RNN@"', json.dumps(str(plugin))))
    for directory in ("bin", "lib"):
        dest = home / ".local" / directory / shared.APP
        dest.parent.mkdir(parents=True)
        dest.symlink_to(root / shared.APP if directory == "bin" else root)
    denoise = root / "contrib/denoise"
    template = (denoise / shared.FILTER_CONFIG).read_text()
    template = template.replace("@EXTRA_NS_MODULES@", (denoise / "extra-noise-filters.conf").read_text())
    for plugin, (placeholder, _) in shared.DENOISE_PLUGINS.items():
        template = template.replace(f'"{placeholder}"', json.dumps(str(root / plugin)))
    filters = home / shared.FILTER_CONFIG
    filters.write_text(template)
    signal_file = home / "vowels.raw"
    write_vowels(signal_file)
    with running("pipewire"):
        deadline = time.monotonic() + 5
        while not (home / "pipewire-0").is_socket():
            if time.monotonic() >= deadline:
                raise RuntimeError("PipeWire did not start")
            time.sleep(0.05)
        with running("pw-loopback", "-r", "pipewire-0-manager", "-i",
                     f"node.name={loopback} node.passive=true target.object={raw}",
                     "-o", f"node.name={shared.FRAME_MIC} media.class=Audio/Source priority.session=2500"), \
                running("wireplumber") as wp, \
                running("pw-play", "--target", "fixture_input", "--raw", "--rate", "48000",
                        "--format", "s16", "--channels", "1", signal_file):
            check_graph(wp, False, loopback)
            fixture_setting("frame-mic.echo-cancel", "false")
            fixture_setting(shared.NOISE_MODE_KEY, "4")
            if suite == "restart":
                check_restart(root, home, wp, loopback, filters, template)
                return
            if suite != "core":
                compat = suite.endswith("compat")
                if suite in lab.FAULTS:
                    fixture_setting("frame-mic.auto-gain", "false")
                    fixture_setting("frame-mic.echo-cancel", "true")
                    if suite == "fault-rnn-compat":
                        fixture_setting(shared.NOISE_MODE_KEY, "2")
                if compat:
                    filters.write_text(template.replace("frame-mic.live-noise.protocol = 2", "frame-mic.live-noise.protocol = 1"))
                with running(sys.executable, "-B", root / "uninstall.py", "--run-filters", filters):
                    check_graph(wp, True, loopback)
                    if suite in lab.FAULTS:
                        lab.check_fault(suite, home, loopback, check_capture, running)
                        return
                    check_capture(4, loopback, INDEPENDENT[4] if compat else LIVE)
                    if suite == "idle":
                        check_idle(home, loopback)
                    elif suite == "missing-rnn":
                        game = home / "missing.raw"
                        with running("pw-record", "--target", shared.FRAME_MIC, "--raw", game), lab.driver(root, "--voice-lab") as send:
                            lab.require(send("select 1")["error"] == "0", "Cannot disable filtering")
                            check_capture(1, loopback)
                            lab.require(send("select 2")["error"] != "0", "Missing RNN reported success")
                            check_fresh_pcm(game, "missing RNN fallback")
                            lab.require(send("select 4")["error"] == "0", "Cannot restore FFT-v2")
                            check_capture(4, loopback)
                            print("PASS missing RNN recovery", lab.verify_clip(send, 4, False, False), flush=True)
                    elif suite == "panel":
                        lab.check_panel(root, home, loopback, check_capture, running)
                    elif suite == "repairs":
                        lab.check_repairs(home, loopback, check_capture, running)
                    elif suite == "roaming":
                        lab.check_roaming(home, loopback, check_capture, running)
                    elif suite == "devices":
                        lab.check_devices(root, home, loopback, check_capture, running)
                    elif suite in ("live", "compat"):
                        with running("pw-record", "--target", shared.FRAME_MIC, "--channels", "2", "--raw", home / "game.raw"):
                            check_matrix(root, home / "game.raw", loopback, compat)
                    else:
                        lab.check_stress(root, home, loopback, check_capture, running, compat)
                return
            # A game already capturing before the host starts must pick up
            # the prepared path without reopening its stream.
            early = home / "early.raw"
            with running("pw-record", "--target", shared.FRAME_MIC, "--channels", "1", "--raw", early):
                time.sleep(0.4)
                if not early.exists() or early.stat().st_size < 4800:
                    raise RuntimeError("The early game did not start capturing")
                with running(sys.executable, "-B", root / "uninstall.py", "--run-filters", filters):
                    check_graph(wp, True, loopback)
                    check_capture(4, loopback, echo="eq")
                    check_fresh_pcm(early, "game started before filter host")
                    print("PASS game before host", flush=True)
            check_graph(wp, False, loopback)

            for attempt in range(2):
                with running(sys.executable, "-B", root / "uninstall.py", "--run-filters", filters):
                    check_graph(wp, True, loopback)
                    ports = check_capture(4, loopback)
                    recording = home / f"capture-{attempt}.raw"
                    with running("pw-record", "--target", shared.FRAME_MIC, "--channels", "1", "--raw", recording):
                        if attempt == 0:
                            check_tag_recovery(loopback, ports)
                        else:
                            interrupt_metadata_reader(wp)
                            check_settings_recovery(root, home, loopback, ports)
                            # Drop one channel without disconnecting the policy peer.
                            out, inp = sorted(ports)[-1]
                            shared.run("pw-link", "-d", str(out), str(inp))
                            if check_capture(3, loopback) != ports:
                                raise RuntimeError("Channel repair replaced the live loopback ports")
                        for mode in ((4,) if attempt == 0 else (1, 5, 6, 4)):
                            fixture_setting(shared.NOISE_MODE_KEY, str(mode))
                            if check_capture(mode, loopback) != ports:
                                raise RuntimeError("The switch replaced the live loopback ports")
                        if attempt == 1:
                            check_mute(root, recording)
                        subprocess.run([root / "frame-mic-tuner", "--set-ns", "on"], check=True, timeout=12)
                        if "Saved: 2" not in fixture_setting(shared.NOISE_MODE_KEY):
                            raise RuntimeError("Native RNN route was not confirmed and saved")
                        check_capture(2, loopback, "ns_source")
                        check_fresh_pcm(recording, "native RNN handoff")
                        subprocess.run([root / "frame-mic-tuner", "--set-ns", "off"], check=True, timeout=12)
                        check_capture(1, loopback)
                        fixture_setting(shared.NOISE_MODE_KEY, "4")
                        check_capture(4, loopback)
                    if recording.stat().st_size < 4800:
                        raise RuntimeError("No sustained PCM during the switch")
                    if attempt == 1:
                        check_reopen(root, home, loopback)
                    if attempt == 0:
                        # Reproduce a rejected channel change on a running
                        # loopback. It enters error when the host disconnects.
                        node = next(obj for obj in shared.graph() if obj["type"] == "PipeWire:Interface:Node"
                                    and shared.node_props(obj).get("node.name") == loopback)
                        shared.run("pw-cli", "set-param", str(node["id"]), "PortConfig",
                                   "{ direction: Input, mode: dsp, monitor: true, format: { mediaType: audio,"
                                   " mediaSubtype: raw, format: F32P, channels: 1, position: [ MONO ] } }")
                check_graph(wp, False, loopback)


if __name__ == "__main__":
    release = Path(sys.argv[1]).resolve()
    sys.path.insert(0, str(release))
    import install_shared as shared
    import audio_lab as lab

    suites = ("core", "live", "compat", "stress", "stress-compat", "devices", "panel", "restart", "repairs", "roaming", "missing-rnn", "idle", *lab.FAULTS)
    default = suites if (release / "audio-lab").is_file() else ("core",)
    for suite in sys.argv[2:] or default:
        lab.require(suite in suites, f"Unknown suite {suite}")
        with tempfile.TemporaryDirectory() as tmp:
            print("SUITE", suite, flush=True)
            test_startup(release, Path(tmp), suite)
