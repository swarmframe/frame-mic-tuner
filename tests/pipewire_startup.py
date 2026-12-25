"""Cold-start an unpacked release on Linux ARM64 in a disposable audio test container.

Run as an unprivileged user with PipeWire 1.6.8 and WirePlumber 0.5.18
    dbus-run-session -- python3 -B tests/pipewire_startup.py /path/to/frame-mic-tuner
"""

from contextlib import contextmanager
import json
import os
from pathlib import Path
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


def check_graph(wp, host_running):
    deadline = time.monotonic() + 5
    # Check through a filter-host timer tick so shutdown doesn't race the
    # asynchronous activation of the capture probe.
    settled = False
    while True:
        objects = shared.graph()
        nodes = [shared.node_props(obj).get("node.name") for obj in objects
                 if obj.get("type") == "PipeWire:Interface:Node"]
        monitor = any(shared.node_props(obj).get("object.path") == "frame_mic_protected_silence:monitor_0"
                      for obj in objects if obj.get("type") == "PipeWire:Interface:Port")
        ready = (shared.tracker_ready(objects, str(wp.pid)) and monitor == host_running
                 and all(nodes.count(name) == int(host_running) for name in (
                     "frame_mic_protected_silence", "frame_mic_live_noise_source", "frame-mic-tuner-capture-health")))
        if ready and settled:
            shared.run("wpctl", "status", timeout=3)
            return
        settled = ready
        if time.monotonic() >= deadline:
            raise RuntimeError(f"Graph did not settle with host_running={host_running}, nodes={nodes}")
        time.sleep(0.1)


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
    # The tracker reads back a SteamOS filter's metadata. The host also needs
    # the public microphone target for its passive capture probe.
    pw = config / "pipewire/pipewire.conf.d"
    pw.mkdir(parents=True)
    (pw / "test.conf").write_text("""context.objects = [
      { factory = adapter args = {
          factory.name = support.null-audio-sink node.name = echo_cancel_source
          media.class = Audio/Source/Virtual audio.position = [ MONO ]
          steamos.mic_filter = true filter.smart = true filter.smart.disabled = true
      } }
      { factory = adapter args = {
          factory.name = support.null-audio-sink node.name = @FRAME_MIC@
          media.class = Audio/Source/Virtual audio.position = [ MONO ]
      } }
    ]""".replace("@FRAME_MIC@", shared.FRAME_MIC))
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
        with running("wireplumber") as wp:
            check_graph(wp, False)
            for _ in range(2):
                with running(sys.executable, "-B", root / "uninstall.py", "--run-filters", filters):
                    check_graph(wp, True)
                check_graph(wp, False)


if __name__ == "__main__":
    release = Path(sys.argv[1]).resolve()
    sys.path.insert(0, str(release))
    import install_shared as shared

    with tempfile.TemporaryDirectory() as tmp:
        test_startup(release, Path(tmp))
