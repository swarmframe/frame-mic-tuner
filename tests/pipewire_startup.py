"""Cold-start an unpacked release on Linux ARM64 in a disposable audio test container.

Run as an unprivileged user with PipeWire 1.6.8 and WirePlumber 0.5.18
    dbus-run-session -- python3 -B tests/pipewire_startup.py /path/to/frame-mic-tuner
"""

from contextlib import contextmanager
import json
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


def check_capture(mode, loopback, source="frame_mic_live_noise_source", echo=None):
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
        if metadata.get("frame-mic.capture-status") == "ready" and confirmed and (source is None or stereo):
            if source == "ns_source" and (request & 7 == 2 or metadata.get("frame-mic.live-noise-in-path")):
                raise RuntimeError("SteamOS RNN must run on the native capture path only")
            return ports
        if time.monotonic() >= deadline:
            probe = next((shared.node_props(obj) for obj in objects
                          if nodes.get(obj.get("id")) == "frame-mic-tuner-capture-health"), {})
            raise RuntimeError(f"Capture not ready for mode {mode}, {echo=}: {metadata}, loopback ports={ports}, "
                               f"probe={probe.get('frame-mic.capture-health')}, epoch={probe.get('frame-mic.capture-epoch')}")
        time.sleep(0.05)


def check_switches(root, recording, loopback, mode, source="frame_mic_live_noise_source"):
    # Start and finish with EC off and AGC saved on. Visit all four settings
    # while the same game holds the mic, including AGC changes with EC off.
    for option, value, expected in (("echo", "on", "echo_cancel"), ("gain", "off", "frame_mic_ec"),
                                    ("echo", "off", "eq"), ("echo", "on", "frame_mic_ec"),
                                    ("gain", "on", "echo_cancel"), ("echo", "off", "eq"),
                                    ("gain", "off", "eq"), ("gain", "on", "eq")):
        subprocess.run([root / shared.APP, "--set-" + option, value], check=True, timeout=12,
                       stdout=subprocess.DEVNULL)
        check_capture(mode, loopback, source, echo=expected)
        check_fresh_pcm(recording, f"{option}={value}, {mode=}, {source=}, {expected=}")


def check_fresh_pcm(recording, change):
    # Ignore one buffered block from before the switch.
    with recording.open("rb") as pcm:
        pcm.seek(0, os.SEEK_END)
        time.sleep(0.4)
        if not any(pcm.read()[8192:]):
            raise RuntimeError(f"No fresh PCM after {change}")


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


def test_startup(root, home):
    # Never connect to the user's audio sockets or load their configuration.
    for key in list(os.environ):
        if key.startswith(("XDG_", "PIPEWIRE_", "WIREPLUMBER_", "FRAME_MIC_")):
            del os.environ[key]
    os.environ.update(HOME=str(home), XDG_RUNTIME_DIR=str(home), PIPEWIRE_RUNTIME_DIR=str(home))
    config = home / ".config"
    fragment = shared.wp_dropin(config)
    fragment.parent.mkdir(parents=True)
    policy = root / "contrib/wireplumber"
    fragment.write_text((policy / fragment.name).read_text().replace("@POLICY_ID@", "a" * 32)
                        .replace('"@SCRIPT_PATH@"', json.dumps(str(policy / "frame-mic-tracker.lua"))))
    # Give the tracker a stock filter for metadata readback and a test-tone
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
    (pw / "test.conf").write_text("""
    context.properties = { module.access = false }
    context.modules = [
      { name = libpipewire-module-access args = {
          access.socket = { pipewire-0 = "default" pipewire-0-manager = "unrestricted" }
      } }
      # Stand in for the SteamOS DSP without loading a second LADSPA instance.
      { name = libpipewire-module-filter-chain args = {
          filter.graph = {
              nodes = [
                  { type = builtin name = mono label = copy }
                  { type = builtin name = left label = copy }
                  { type = builtin name = right label = copy }
              ]
              links = [
                  { output = "mono:Out" input = "left:In" }
                  { output = "mono:Out" input = "right:In" }
              ]
              inputs = [ "mono:In" ]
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
    ]
    context.spa-libs = { audiotestsrc = audiotestsrc/libspa-audiotestsrc }
    context.objects = [
      { factory = spa-node-factory args = {
          factory.name = support.node.driver node.name = Mic-Clock node.group = mic-test-clock
          priority.driver = 2200
      } }
      { factory = adapter args = {
          factory.name = audiotestsrc node.name = @RAW_MIC@ media.class = Audio/Source
          audio.position = [ FL FR ] audio.channels = 2 audio.rate = 48000
          node.group = mic-test-clock node.driver = false node.force-quantum = 480
          node.param.Props = { live = false volume = 0.15 }
          alsa.card_name = "SM8250 LPASS" device.profile.description = "Mic"
      } }
    ]""".replace("@RAW_MIC@", raw))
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
    with running("pipewire"):
        deadline = time.monotonic() + 5
        while not (home / "pipewire-0").is_socket():
            if time.monotonic() >= deadline:
                raise RuntimeError("PipeWire did not start")
            time.sleep(0.05)
        with running("pw-loopback", "-r", "pipewire-0-manager", "-i",
                     f"node.name={loopback} node.passive=true target.object={raw}",
                     "-o", f"node.name={shared.FRAME_MIC} media.class=Audio/Source priority.session=2500"), \
                running("wireplumber") as wp:
            check_graph(wp, False, loopback)
            fixture_setting("frame-mic.echo-cancel", "false")
            fixture_setting(shared.NOISE_MODE_KEY, "4")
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
                            check_switches(root, recording, loopback, 4)
                        subprocess.run([root / "frame-mic-tuner", "--set-ns", "on"], check=True, timeout=12)
                        if "Saved: 2" not in fixture_setting(shared.NOISE_MODE_KEY):
                            raise RuntimeError("Native RNN route was not confirmed and saved")
                        check_capture(2, loopback, "ns_source")
                        check_fresh_pcm(recording, "native RNN handoff")
                        if attempt == 0:
                            check_switches(root, recording, loopback, 2, "ns_source")
                        subprocess.run([root / "frame-mic-tuner", "--set-ns", "off"], check=True, timeout=12)
                        check_capture(1, loopback)
                        fixture_setting(shared.NOISE_MODE_KEY, "4")
                        check_capture(4, loopback)
                    if recording.stat().st_size < 4800:
                        raise RuntimeError("No sustained PCM during the switch")
                    if attempt == 0:
                        # Reproduce a rejected channel change on a running
                        # loopback. It enters error when the host disconnects.
                        node = next(obj for obj in shared.graph() if obj["type"] == "PipeWire:Interface:Node"
                                    and shared.node_props(obj).get("node.name") == loopback)
                        shared.run("pw-cli", "set-param", str(node["id"]), "PortConfig",
                                   "{ direction: Input, mode: dsp, monitor: true, format: { mediaType: audio,"
                                   " mediaSubtype: raw, format: F32P, channels: 1, position: [ MONO ] } }")
                check_graph(wp, False, loopback)

            # Simulate an older host without the live protocol. Keep a mono
            # client open through handoffs between all independent filters.
            filters.write_text(template.replace("frame-mic.live-noise.protocol = 2", "frame-mic.live-noise.protocol = 1"))
            with running(sys.executable, "-B", root / "uninstall.py", "--run-filters", filters):
                check_graph(wp, True, loopback)
                check_capture(4, loopback, "frame_mic_fft_v2_source")
                with running("pw-record", "--target", shared.FRAME_MIC, "--channels", "1", "--raw", home / "compat.raw"):
                    check_switches(root, home / "compat.raw", loopback, 4, "frame_mic_fft_v2_source")
                    for mode, name in ((3, "denoise"), (5, "xiphrnn"), (6, "fft_v3"), (4, "fft_v2")):
                        fixture_setting(shared.NOISE_MODE_KEY, str(mode))
                        check_capture(mode, loopback, f"frame_mic_{name}_source")
                    fixture_setting(shared.NOISE_MODE_KEY, "1")
                    check_capture(1, loopback, None, echo="eq")
                    check_switches(root, home / "compat.raw", loopback, 1, None)
                if (home / "compat.raw").stat().st_size < 4800:
                    raise RuntimeError("No sustained PCM during compatibility switches")


if __name__ == "__main__":
    release = Path(sys.argv[1]).resolve()
    sys.path.insert(0, str(release))
    import install_shared as shared

    with tempfile.TemporaryDirectory() as tmp:
        test_startup(release, Path(tmp))
