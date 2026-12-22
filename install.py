#!/usr/bin/env python3
"""Install or update Frame Mic Tuner on Steam Frame."""

import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile

if __name__ == "__main__":
    sys.dont_write_bytecode = True

import install_shared as shared


VALVE_TRACKER = Path("/etc/wireplumber/scripts/microphone-tracker.lua")


def prepare_install(path, paths, source, panel_update=False):
    state = shared.read_state(path)
    if state is not None and state["uninstalling"]:
        raise shared.OperationError("Uninstall recovery is pending. Finish uninstalling before installing again.")
    if state is None:
        dropin = shared.wp_dropin(paths["config"])
        legacy = shared.present(dropin)
        if legacy and not shared.own_tracker_fragment(dropin):
            raise shared.OperationError(f"Existing WirePlumber fragment belongs to another configuration: {dropin}")
        # Upgrading an old release must never claim the already modified settings are original.
        objects = None
        if not legacy:
            objects = shared.wait_for_graph(lambda objects: shared.metadata(objects, "default") is not None,
                                            "pre-install audio preferences")
        state = shared.make_state(legacy, objects)
    roots = {name: str(value) for name, value in paths.items()}
    if roots not in state["roots"]:
        state["roots"].append(roots)
    if not panel_update and shared.release_files(source) and str(source) not in state["releases"]:
        state["releases"].append(str(source))
    build = source / "build"
    if (source / "CMakeLists.txt").is_file() and not shared.present(build) and str(build) not in state["builds"]:
        state["builds"].append(str(build))
    shared.write_state(path, state)
    return state


def stage_tracker(source, paths):
    fragment = shared.wp_dropin(paths["config"])
    guard = paths["config"] / shared.TRACKER_GUARD
    shared.check_tracker_fragment(fragment)

    escaped = json.dumps(str(fragment), ensure_ascii=False)[1:-1].replace("%", "%%")
    # systemctl show joins the hook arguments with spaces. Use one token to
    # identify the guard version and its exact fragment, including paths with spaces.
    guard_id = f"frame-mic-guard-v2-{os.fsencode(fragment).hex()}"
    guard_text = (source / guard.name).read_text(encoding="utf-8").replace("@GUARD_ID@", guard_id).replace(
        "@FRAGMENT@", escaped)
    script = paths["data"] / "wireplumber/scripts/frame-mic-tracker.lua"
    policy = (source / fragment.name).read_text(encoding="utf-8").replace(
        '"@SCRIPT_PATH@"', json.dumps(str(script), ensure_ascii=False))
    try:
        if not VALVE_TRACKER.is_file():
            raise shared.OperationError("Valve's microphone tracker was not found")
        shared.wait_for_graph(shared.tracker_graph_compatible, "the Steam Frame microphone filter layout", timeout=5)
        install_integration(guard, guard_text)
        shared.systemctl("daemon-reload")
        phases = ("ExecStartPre", "ExecStartPost", "ExecStopPost")
        hooks = shared.systemctl("show", f"--property={','.join(phases)}", shared.WIREPLUMBER).stdout
        properties = dict(line.split("=", 1) for line in hooks.splitlines() if "=" in line)
        if not all(guard_id in properties.get(phase, "").split() for phase in phases):
            raise shared.OperationError(f"WirePlumber did not load the startup guard for {fragment}")
    except (shared.OperationError, OSError, ValueError) as error:
        shared.log(f"Using the SteamOS microphone tracker at the next start: {error}")
        return shared.NATIVE_POLICY
    return policy


def install_integration(path, text):
    # Keep regular units at their stable paths. systemctl enable resolves unit
    # symlinks, so a versioned unit could pin autostart to an obsolete release.
    if path.is_symlink() and path.readlink() == Path("/dev/null"):
        return False
    if not path.is_file() or path.read_text(encoding="utf-8") != text:
        shared.durable_mkdir(path.parent)
        shared.atomic_write(path, text, mode=0o644)
        return True
    return False


def point_to(path, target):
    shared.durable_mkdir(path.parent)
    staging = shared.install_tmp(path)
    staging.unlink(missing_ok=True)
    staging.symlink_to(target)
    staging.replace(path)
    shared.sync_dir(path.parent)


def points_to(path, target):
    return path.is_symlink() and path.readlink() == target


def sync_release(release):
    for path in release.iterdir():
        with path.open("rb") as file:
            os.fsync(file.fileno())
    shared.sync_dir(release)
    shared.sync_dir(release.parent)


def link_live_paths(store, destinations, known_destinations):
    current = store / "current"
    if all(points_to(path, current / name) for name, path in destinations.items()):
        return

    # Migrate a flat install without changing any live bytes. This also handles
    # the startup guard unlinking the policy to fall back to the stock tracker.
    baseline = Path(tempfile.mkdtemp(prefix="release-", dir=store))
    # The current generation can be served from an earlier XDG location. Take
    # its published bytes even when the new location has no installed files yet.
    published = {name: path for locations in known_destinations for name, path in locations.items()
                 if points_to(path, current / name) and path.is_file()}
    for name, path in destinations.items():
        path = published.get(name, path)
        if path.is_file():
            shutil.copy2(path, baseline / name)
    # The uninstaller imports its helper from the same release as its script.
    helper = current / shared.SHARED_MODULE
    if helper.is_file():
        shutil.copy2(helper, baseline / helper.name)
    if not (baseline / "90-frame-mic.conf").exists():
        (baseline / "90-frame-mic.conf").write_text(shared.NATIVE_POLICY, encoding="utf-8")
    sync_release(baseline)
    point_to(current, Path(baseline.name))
    for name, path in destinations.items():
        if not points_to(path, current / name):
            point_to(path, current / name)


def install_release(home, state_path, paths, source, autostart, panel_update):
    destinations = shared.release_destinations(home, paths)
    binary = destinations[shared.APP]
    if panel_update and not binary.is_file():
        raise shared.OperationError("Frame Mic Tuner was removed before the update could be installed.")
    state = prepare_install(state_path, paths, source, panel_update)

    build = source / "build"
    if (source / "CMakeLists.txt").is_file():
        if not (build / "build.ninja").is_file():
            subprocess.run(["cmake", "-G", "Ninja", "-S", source, "-B", build, "-DBUILD_TESTING=OFF"], check=True)
        subprocess.run(["ninja", "-C", build], check=True)
    else:
        build = source

    store = state_path.parent / "installations"
    shared.durable_mkdir(store)
    release = Path(tempfile.mkdtemp(prefix="release-", dir=store))
    contrib = source / "contrib"
    denoise = contrib / "denoise"
    tracker = contrib / "wireplumber"
    inputs = {
        shared.APP: build / shared.APP,
        f"{shared.APP}-uninstall": source / "uninstall.py",
        shared.SHARED_MODULE: source / shared.SHARED_MODULE,
        "frame-update.sh": source / "vendor/frame-updater/frame-update.sh",
        "frame-mic-denoise.so": build / "frame-mic-denoise.so",
        "frame-mic-tracker.lua": tracker / "frame-mic-tracker.lua",
        **{f"{shared.APP}-{size}.png": contrib / f"icons/{shared.APP}-{size}.png" for size in (48, 128, 256)},
    }
    executables = {shared.APP, f"{shared.APP}-uninstall", "frame-update.sh"}
    for name, path in inputs.items():
        shutil.copyfile(path, release / name)
        (release / name).chmod(0o755 if name in executables else 0o644)
    desktop = f"{shared.APP}.desktop"
    (release / desktop).write_text((contrib / desktop).read_text(encoding="utf-8")
                                   .replace("@BINARY@", str(binary)), encoding="utf-8")
    if shutil.which("desktop-file-validate"):
        try:
            shared.run("desktop-file-validate", str(release / desktop))
        except shared.OperationError as error:
            shared.log(str(error))
    filter_conf = "frame-mic-denoise.conf"
    (release / filter_conf).write_text((denoise / filter_conf).read_text(encoding="utf-8")
                                      .replace("@PLUGIN_PATH@", str(destinations["frame-mic-denoise.so"])),
                                      encoding="utf-8")
    policy = stage_tracker(tracker, paths)
    (release / "90-frame-mic.conf").write_text(policy, encoding="utf-8")
    sync_release(release)

    unit_dir = paths["config"] / "systemd/user"
    install_integration(unit_dir / shared.PANEL, (contrib / shared.PANEL).read_text(encoding="utf-8"))
    config_path = json.dumps(str(destinations[filter_conf]), ensure_ascii=False)[1:-1].replace("%", "%%")
    unit_changed = install_integration(unit_dir / shared.FILTER, (denoise / shared.FILTER).read_text(encoding="utf-8")
                                       .replace("@CONFIG_PATH@", config_path))
    shared.systemctl("daemon-reload")
    shared.systemctl("enable", shared.FILTER, check=False)

    denoise_changed = unit_changed or any(not destinations[name].is_file() or
                                          destinations[name].read_bytes() != (release / name).read_bytes()
                                          for name in (filter_conf, "frame-mic-denoise.so"))
    known_destinations = [shared.release_destinations(home, {key: Path(value) for key, value in root.items()})
                          for root in state["roots"]]
    link_live_paths(store, destinations, known_destinations)
    current = store / "current"
    previous = current.readlink()
    point_to(store / "previous", previous)
    point_to(current, Path(release.name))
    for old in store.glob("release-*"):
        if old.name not in (previous.name, release.name):
            shared.remove(old, tree=True)

    # Preserve the live enablement links on updates. Older copies of the updater
    # may still pass the original install arguments on the first upgrade.
    if autostart and not panel_update:
        shared.systemctl("enable", shared.PANEL)
    autostart_state = shared.systemctl("is-enabled", shared.PANEL, check=False).stdout.strip()
    (paths["config"] / shared.APP / "install-args").unlink(missing_ok=True)
    try:
        tracker_active = shared.tracker_ready(shared.graph())
    except (shared.OperationError, ValueError):
        tracker_active = False
    if tracker_active:
        verb = "restart" if denoise_changed else "start"
        shared.systemctl(verb, shared.FILTER, check=False)
    else:
        shared.systemctl("stop", shared.FILTER, check=False)
    try:
        shared.refresh_desktop({paths["data"]})
    except shared.OperationError as error:
        shared.log(f"Could not refresh the desktop caches: {error}")
    shared.log(f"Installed {binary} (start with SteamVR: {autostart_state or 'unknown'}).")
    if policy != shared.NATIVE_POLICY:
        shared.log("Restart the headset to apply the guarded microphone configuration.")
    shared.log("Open it from the SteamVR dashboard: + (launch a program) > Frame Mic Tuner, then the Mic icon.")
    if shutil.which("pgrep") and shared.run("pgrep", "-x", shared.APP, check=False).returncode == 0:
        shared.log("Quit the running panel or restart SteamVR to use the new version.")


def check_requirements(source):
    machine = platform.machine()
    if machine != "aarch64":
        raise shared.OperationError(f"This is for the Steam Frame (aarch64), but this machine is {machine}.")
    tools = ["wpctl", "pw-dump", "systemctl"]
    if (source / "CMakeLists.txt").is_file():
        tools.extend(("cmake", "ninja", "g++", "pkg-config"))
    for tool in tools:
        if not shutil.which(tool):
            raise shared.OperationError(f"Missing tool: {tool}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--autostart", action="store_true", help="Start the app with SteamVR.")
    args = parser.parse_args()
    home, paths, state_path = shared.user_paths()
    source = Path(__file__).resolve().parent
    check_requirements(source)
    # Includes the extraction directory used by already-installed updaters.
    update_root = (paths["cache"] / shared.APP / "update").resolve()
    panel_update = source.is_relative_to(update_root)
    with shared.operation_lock(home):
        install_release(home, state_path, paths, source, args.autostart, panel_update)
    return 0


if __name__ == "__main__":
    shared.run_cli(main)
