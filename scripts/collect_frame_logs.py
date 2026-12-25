"""Run on Steam Frame via stdin. Stream a diagnostic tar.gz to stdout."""

from concurrent.futures import ThreadPoolExecutor
from datetime import datetime, timezone
import io
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tarfile
import time


APP = "frame-mic-tuner"
MIB = 1024 * 1024
HOME = Path.home()
APP_STATE = HOME / ".local/state" / APP / "restore.json"
RECORDINGS = HOME / ".local/share" / APP / "recordings"
INSTALL = HOME / ".local/bin" / APP
USERCTL = ("systemctl", "--user", "--no-pager")
APP_UNITS = tuple(f"{APP}{suffix}.service" for suffix in ("", "-denoise", "-update"))
AUDIO_UNITS = ("pipewire.service", "pipewire.socket", "pipewire-pulse.service", "pipewire-pulse.socket", "wireplumber.service")
SESSION_UNITS = (*APP_UNITS, *AUDIO_UNITS, "steamvr.service")
AUDIO_PROCESSES = f"{APP},frame-mic-audio,pipewire,pipewire-pulse,wireplumber,vrserver,vrdashboard"


def utc_now():
    return datetime.now(timezone.utc).isoformat()


class Bundle:
    def __init__(self, archive):
        self.archive = archive
        self.report = {
            "format": 1,
            "collected_at": utc_now(),
            "commands": {},
            "files": {},
            "recordings": 0,
        }

    def add(self, name, content):
        entry = tarfile.TarInfo(name)
        entry.mode = 0o600
        entry.size = len(content)
        self.archive.addfile(entry, io.BytesIO(content))

    def add_command(self, name, result, output, stderr=b""):
        self.report["commands"][name] = result
        self.add(name, output)
        if stderr:
            self.add(name + ".stderr", stderr)
        return output

    def command(self, name, args, timeout=10):
        result = {"argv": [os.fspath(arg) for arg in args], "started_at": utc_now()}
        try:
            run = subprocess.run(args, stdin=subprocess.DEVNULL, capture_output=True, timeout=timeout)
            output, stderr = run.stdout, run.stderr
            result["exit"] = run.returncode
        except subprocess.TimeoutExpired as error:
            output, stderr = error.stdout or b"", error.stderr or b""
            result["error"] = f"Timed out after {timeout} seconds"
        except OSError as error:
            output, stderr = b"", b""
            result["error"] = str(error)
        result["finished_at"] = utc_now()
        return self.add_command(name, result, output, stderr)

    def copy(self, name, path, limit=2 * MIB, tail=False):
        result = {"source": str(path)}
        self.report["files"][name] = result
        try:
            resolved = path.resolve(strict=True)
            if not resolved.is_file():
                raise ValueError("Expected a regular file")
            result["resolved"] = str(resolved)
            with resolved.open("rb") as source:
                size = os.fstat(source.fileno()).st_size
                if tail and size > limit:
                    source.seek(size - limit)
                    result["tail"] = True
                content = source.read(limit + 1)
            if len(content) > limit:
                raise ValueError(f"File exceeds {limit} bytes")
        except (OSError, ValueError, RuntimeError) as error:
            result["error"] = str(error)
            return None
        self.add(name, content)
        result["bytes"] = len(content)
        return content


def location_roots(manager, state):
    defaults = {
        "config": HOME / ".config",
        "data": HOME / ".local/share",
        "cache": HOME / ".cache",
        "wp_state": HOME / ".local/state/wireplumber",
    }
    variables = {"config": "XDG_CONFIG_HOME", "data": "XDG_DATA_HOME", "cache": "XDG_CACHE_HOME"}
    roots = [defaults]
    for env in (os.environ, manager):
        paths = {key: Path(env.get(var) or defaults[key]) for key, var in variables.items()}
        wp_state_default = Path(env.get("XDG_STATE_HOME") or defaults["wp_state"].parent) / "wireplumber"
        paths["wp_state"] = Path(env.get("WIREPLUMBER_STATE_DIR") or wp_state_default)
        roots.append(paths)
    # The installer remembers every XDG root it has used.
    for root in state.get("roots", []):
        if isinstance(root, dict):
            roots.append({key: Path(value) for key, value in root.items() if isinstance(value, str)})
    return {
        key: sorted({Path(root[key]) for root in roots if key in root and Path(root[key]).is_absolute()})
        for key in defaults
    }


def collect_recordings(bundle):
    if RECORDINGS.is_symlink():
        bundle.report["recordings_error"] = "Recordings directory is a symlink"
        return
    for file in sorted(RECORDINGS.glob("voice-*.wav")):
        if file.is_symlink():
            continue
        if bundle.copy(f"recordings/{file.name}", file, limit=MIB) is not None:
            bundle.report["recordings"] += 1


def collect_graph(bundle):
    commands = {
        "pw-dump.json": ("pw-dump",),
        # pw-dump can omit idle metadata even when PipeWire has registered it.
        "metadata-objects.txt": ("pw-metadata", "--list"),
        "metadata-filters.txt": ("pw-metadata", "-n", "filters"),
        "wpctl-status.txt": ("wpctl", "status", "-n"),
        "wpctl-settings.txt": ("wpctl", "settings"),
        "default-source.txt": ("wpctl", "inspect", "--associated", "@DEFAULT_AUDIO_SOURCE@"),
        "default-sink.txt": ("wpctl", "inspect", "--associated", "@DEFAULT_AUDIO_SINK@"),
        "source-volume.txt": ("wpctl", "get-volume", "@DEFAULT_AUDIO_SOURCE@"),
        "sink-volume.txt": ("wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@"),
        "pw-link.txt": ("pw-link", "-lIv"),
        "metadata-settings.txt": ("pw-metadata", "-n", "settings"),
        "pw-top.txt": ("pw-top", "-b", "-n", "3"),
        "alsa-capture.txt": ("arecord", "-l"),
        "alsa-playback.txt": ("aplay", "-l"),
    }
    for name, args in commands.items():
        bundle.command(f"audio/{name}", args)


def summarize_capture_graph(graph):
    if not isinstance(graph, list):
        raise ValueError("Expected an array of PipeWire objects")
    # Keep the raw graph alongside this index so upstream filter and reference paths can be traced.
    nodes = {}
    incoming = {}
    defaults = {}
    settings = {}
    for obj in graph:
        kind = obj["type"]
        info = obj.get("info") or {}
        if kind == "PipeWire:Interface:Node":
            nodes[obj["id"]] = info
        elif kind == "PipeWire:Interface:Link" and info.get("state") == "active":
            incoming.setdefault(info["input-node-id"], set()).add(info["output-node-id"])
        elif kind == "PipeWire:Interface:Metadata":
            name = obj.get("props", {}).get("metadata.name")
            for entry in obj.get("metadata", []):
                key = entry["key"]
                if name == "default" and key in ("default.audio.source", "default.audio.sink"):
                    defaults[key] = entry["value"]
                elif name == "sm-settings" and key.startswith("frame-mic."):
                    settings[key] = entry["value"]

    def node_ref(node_id):
        props = nodes.get(node_id, {}).get("props") or {}
        return {"id": node_id, "serial": props.get("object.serial"), "name": props.get("node.name")}

    captures = []
    for node_id, info in nodes.items():
        props = info.get("props") or {}
        if (props.get("media.class") == "Stream/Input/Audio" and props.get("node.virtual") not in (True, "true")
                and (info.get("state") == "running" or node_id in incoming)):
            inputs = [node_ref(source_id) for source_id in sorted(incoming.get(node_id, ()))]
            captures.append({**node_ref(node_id), "inputs": inputs})
    return {"defaults": defaults, "settings": settings, "capture_streams": captures}


def run_live_profiler(seconds):
    # Keep one pw-top instance running across device and stream changes. INT allows it to flush output.
    args = ("timeout", "--preserve-status", "--signal=INT", "--kill-after=2s", f"{seconds}s",
            "stdbuf", "-oL", "pw-top", "-b")
    result = {"argv": args, "started_at": utc_now(), "samples": 0}
    output = io.BytesIO()
    try:
        with subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT) as run:
            for line in run.stdout:
                if line.split(maxsplit=3)[:3] == [b"S", b"ID", b"QUANT"]:
                    output.write(f"# {utc_now()}\n".encode())
                    result["samples"] += 1
                output.write(line)
            result["exit"] = run.wait()
    except OSError as error:
        result["error"] = str(error)
    result["finished_at"] = utc_now()
    return result, output.getvalue()


def collect_live_audio(bundle, seconds):
    print(f"Sampling audio for {seconds} seconds. Start recording or switch devices now.", file=sys.stderr, flush=True)
    started_at = utc_now()
    start = time.monotonic()
    deadline = start + seconds
    samples = []
    with ThreadPoolExecutor(max_workers=1) as worker:
        profile = worker.submit(run_live_profiler, seconds)
        for index in range(seconds):
            delay = start + index - time.monotonic()
            if delay > 0:
                time.sleep(delay)
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            path = f"audio/live/pw-dump-{index:03}.json"
            output = bundle.command(path, ("pw-dump",), timeout=min(1, remaining))
            result = bundle.report["commands"][path]
            sample = {"file": path, "started_at": result["started_at"], "finished_at": result["finished_at"],
                      "graph": None}
            if result.get("exit") == 0:
                try:
                    sample["graph"] = summarize_capture_graph(json.loads(output))
                except (ValueError, TypeError, KeyError, AttributeError):
                    sample["error"] = "Could not decode the PipeWire graph"
            samples.append(sample)
        profile_result, output = profile.result()
    bundle.add_command("audio/live/pw-top.txt", profile_result, output)

    finished_at = utc_now()
    graphs = [sample["graph"] for sample in samples if sample["graph"] is not None]
    trace = {"requested_seconds": seconds, "started_at": started_at, "finished_at": finished_at,
             "graph_samples": len(graphs), "samples_with_capture": sum(bool(graph["capture_streams"]) for graph in graphs),
             "profile_samples": profile_result["samples"]}
    bundle.report["audio_trace"] = trace
    bundle.add("audio/live/timeline.json", json.dumps({**trace, "samples": samples}, indent=2).encode() + b"\n")

    since, until = (stamp.replace("T", " ").replace("+00:00", " UTC") for stamp in (started_at, finished_at))
    units = [arg for unit in (*AUDIO_UNITS, APP_UNITS[1]) for arg in ("-u", unit)]
    bundle.command("audio/live/journal.txt",
                   ("journalctl", "--user", "--no-pager", "-o", "short-iso-precise", "-b",
                    f"--since={since}", f"--until={until}", "-n", "2000", *units), timeout=20)


def collect_journal(bundle):
    journal = ("journalctl", "--user", "--no-pager", "-o", "short-precise")
    related = [arg for unit in SESSION_UNITS for arg in ("-u", unit)]
    app = [arg for unit in APP_UNITS for arg in ("-u", unit)]
    bundle.command("journal/app.txt", (*journal, "-n", "6000", *app), timeout=20)
    bundle.command("journal/session-current-boot.txt", (*journal, "-b", "-n", "6000", *related), timeout=20)
    bundle.command("journal/session-previous-boot.txt", (*journal, "-b", "-1", "-n", "2000", *related), timeout=20)
    bundle.command("journal/app-executable.txt", (*journal, "-n", "1500", f"_EXE={INSTALL.resolve()}"))
    # Query by UID across accessible journals. The tagged overlay events also
    # arrive via syslog when Steam launched it outside the app's user unit.
    bundle.command("diagnostics/events.txt",
                   ("journalctl", "--no-pager", "--quiet", "-o", "short-iso-precise",
                    "--since=-7days", "-n", "2000", "--grep=frame-mic-diag level=", f"_UID={os.getuid()}"), timeout=20)
    bundle.command("journal/app-crashes.txt", ("coredumpctl", "--no-pager", "list", APP))
    bundle.command("journal/filter-crashes.txt", ("coredumpctl", "--no-pager", "list", "frame-mic-audio"))
    bundle.command("journal/audio-memory.txt",
                   ("journalctl", "--no-pager", "-o", "short-iso-precise", "--since=-7days", "-n", "300",
                    "--grep=(?i)(oom|out of memory|killed|memory pressure).*(frame-mic|pipewire|wireplumber)"
                    "|(frame-mic|pipewire|wireplumber).*(oom|out of memory|killed|memory pressure)"))


def collect_installation(bundle, roots, state):
    file_sets = {
        "config": (
            f"{APP}/config.json", f"{APP}/install-args",
            "wireplumber/wireplumber.conf.d/90-frame-mic.conf",
            "systemd/user/wireplumber.service.d/90-frame-mic-guard.conf",
        ),
        "data": (f"{APP}/frame-mic-denoise.conf", f"{APP}/frame-mic-denoise-compat.conf",
                 "wireplumber/scripts/frame-mic-tracker.lua", f"applications/{APP}.desktop"),
        "cache": (f"{APP}/update.log", f"{APP}/update-check.json", f"{APP}/update-state.json"),
        "wp_state": ("sm-settings", "default-nodes", "default-profile", "default-routes", "stream-props"),
    }
    for key, files in file_sets.items():
        for index, root in enumerate(roots[key]):
            for name in files:
                bundle.copy(f"app/{key}-{index}/{name}", root / name, tail=key == "cache")
            if key == "wp_state":
                for version in sorted(root.glob("[0-9]*.[0-9]*")):
                    if version.is_dir() and not version.is_symlink():
                        for name in files:
                            bundle.copy(f"app/{key}-{index}/{version.name}/{name}", version / name)
    for index, path in enumerate(state.get("extra_configs", [])):
        if isinstance(path, str) and Path(path).is_absolute():
            bundle.copy(f"app/extra-config-{index}.json", Path(path))

    bundle.copy("app/steamos-microphone-tracker.lua", Path("/etc/wireplumber/scripts/microphone-tracker.lua"))
    store = APP_STATE.parent / "installations"
    bundle.copy("app/pending-activation.json", store / "pending-activation.json")
    library = HOME / ".local/lib" / APP
    installed = (INSTALL, HOME / ".local/bin" / f"{APP}-uninstall",
                 *(library / name for name in ("frame-mic-denoise.so", "frame-mic-fft-v2.so", "frame-mic-xiphrnn.so",
                                               "frame-mic-fft-v3.so", "frame-mic-live-noise.so")))
    bundle.command("app/installed-paths.txt", ("ls", "-ld", store / "current", store / "previous", *installed))
    bundle.command("app/installed-checksums.txt", ("sha256sum", *installed), timeout=20)
    bundle.command("app/version.txt", (INSTALL, "--version"))
    bundle.command("app/status.txt", (INSTALL, "--print"), timeout=20)

    # Steam can start the overlay outside its systemd unit. Keep app-related
    # lines from its recent console and VR logs in that case.
    steam_logs = HOME / ".local/share/Steam/logs"
    if not steam_logs.is_dir():
        steam_logs = HOME / ".steam/steam/logs"
    for name in ("console_log.txt", "vrserver.txt", "vrdashboard.txt", "vrmonitor.txt"):
        try:
            with (steam_logs / name).open("rb") as source:
                source.seek(max(0, os.fstat(source.fileno()).st_size - 4 * MIB))
                lines = [line for line in source.read(4 * MIB).splitlines() if APP.encode() in line.lower()]
            bundle.add(f"app/steam/{name}", b"\n".join(lines))
        except OSError:
            continue


def manager_paths(bundle):
    variables = {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_STATE_HOME", "WIREPLUMBER_STATE_DIR"}
    try:
        result = subprocess.run((*USERCTL, "show-environment"), stdin=subprocess.DEVNULL, capture_output=True, timeout=10)
        if result.returncode != 0:
            bundle.report["manager_paths_error"] = result.stderr.decode(errors="replace").strip()
            return {}
        entries = (token.split("=", 1) for token in shlex.split(result.stdout.decode(errors="replace")) if "=" in token)
        return {key: value for key, value in entries if key in variables}
    except (OSError, subprocess.TimeoutExpired, ValueError) as error:
        bundle.report["manager_paths_error"] = str(error)
        return {}


def collect_resources(bundle, units):
    # ps reports actual per-thread scheduling, including RTKit clamping.
    bundle.command("system/audio-threads.txt",
                   ("ps", "-L", "-C", AUDIO_PROCESSES, "-o",
                    "pid,lwp,cls,rtprio,pri,ni,psr,pcpu,stat,comm"))
    for resource in ("cpu", "memory"):
        bundle.copy(f"system/{resource}-pressure.txt", Path("/proc/pressure") / resource)
    for block in units.decode(errors="replace").split("\n\n"):
        fields = dict(line.split("=", 1) for line in block.splitlines() if "=" in line)
        unit = fields.get("Id")
        if unit not in (*APP_UNITS[:2], "pipewire.service", "wireplumber.service"):
            continue
        prefix = f"system/resources/{unit}"
        pid = fields.get("MainPID", "")
        if pid.isdecimal() and int(pid) > 0:
            for name in ("limits", "oom_score", "oom_score_adj", "schedstat"):
                bundle.copy(f"{prefix}/{name}", Path("/proc") / pid / name)
        group = fields.get("ControlGroup", "")
        if not group.startswith("/") or ".." in Path(group).parts:
            continue
        root = Path("/sys/fs/cgroup") / group.lstrip("/")
        for name in ("cpu.weight", "cpu.stat", "cpu.pressure", "memory.low", "memory.current",
                     "memory.peak", "memory.events", "memory.pressure"):
            bundle.copy(f"{prefix}/{name}", root / name)


def collect(bundle, live_seconds=0):
    if live_seconds:
        collect_live_audio(bundle, live_seconds)
    collect_recordings(bundle)
    collect_graph(bundle)

    properties = ("Id,LoadState,ActiveState,SubState,UnitFileState,FragmentPath,DropInPaths,ExecStart,MainPID,"
                  "Result,NRestarts,ExecMainCode,ExecMainStatus,ControlGroup,Slice,CPUWeight,CPUUsageNSec,"
                  "MemoryCurrent,MemoryPeak,MemoryLow,MemoryMax,ManagedOOMPreference,OOMPolicy,OOMScoreAdjust,"
                  "LimitRTPRIO,LimitNICE,LimitMEMLOCK,Restart,RestartUSec,RestartSteps,RestartMaxDelayUSec")
    bundle.command("system/user-unit-status.txt", (*USERCTL, "status", "-n", "25", *SESSION_UNITS))
    units = bundle.command("system/user-unit-properties.txt", (*USERCTL, "show", "--property", properties, *SESSION_UNITS))
    collect_resources(bundle, units)
    bundle.command("system/user-unit-files.txt", (*USERCTL, "cat", *SESSION_UNITS))
    bundle.command("system/kernel.txt", ("uname", "-a"))
    bundle.command("system/uptime.txt", ("uptime",))
    bundle.command("system/filesystems.txt", ("df", "-h", HOME, "/tmp"))
    bundle.command("system/audio-processes.txt",
                   ("ps", "-ww", "-C", AUDIO_PROCESSES,
                    "-o", "pid,ppid,%cpu,%mem,etime,stat,args"))
    bundle.command("system/packages.txt",
                   ("pacman", "-Q", "pipewire", "libpipewire", "pipewire-pulse", "wireplumber", "alsa-lib"))
    for path in ("/etc/os-release", "/etc/steamos-release", "/proc/asound/cards", "/proc/asound/pcm", "/proc/meminfo"):
        bundle.copy(f"system/{Path(path).name}.txt", Path(path))

    # Only keep the path variables needed to locate installed artifacts.
    manager = manager_paths(bundle)
    bundle.report["manager_paths"] = manager
    saved = bundle.copy("app/restore.json", APP_STATE)
    try:
        state = json.loads(saved) if saved else {}
        if not isinstance(state, dict):
            raise ValueError("Expected a JSON object")
    except (UnicodeError, ValueError):
        state = {}
        bundle.report["restore_state_error"] = "Invalid JSON"
    collect_installation(bundle, location_roots(manager, state), state)
    collect_journal(bundle)


def main():
    live_seconds = int(sys.argv[1]) if len(sys.argv) > 1 else 0
    if not 0 <= live_seconds <= 60:
        raise SystemExit("Expected a live capture duration between 0 and 60 seconds")
    os.environ.setdefault("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}")
    os.environ.setdefault("DBUS_SESSION_BUS_ADDRESS", f"unix:path={os.environ['XDG_RUNTIME_DIR']}/bus")
    os.environ["SYSTEMD_COLORS"] = "0"
    print("Collecting Frame Mic Tuner diagnostics and exported WAVs…", file=sys.stderr, flush=True)
    with tarfile.open(fileobj=sys.stdout.buffer, mode="w|gz") as archive:
        bundle = Bundle(archive)
        collect(bundle, live_seconds)
        bundle.add("manifest.json", json.dumps(bundle.report, indent=2).encode() + b"\n")


if __name__ == "__main__":
    main()
