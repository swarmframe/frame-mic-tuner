# Internal helper invoked by install.sh.
"""Install or update Frame Mic Tuner on Steam Frame."""

import argparse
import json
import os
from pathlib import Path
import platform
import shutil
import stat
import subprocess
import sys
import tempfile
import uuid

if __name__ == "__main__":
    sys.dont_write_bytecode = True

import install_shared as shared


VALVE_TRACKER = Path("/etc/wireplumber/scripts/microphone-tracker.lua")
BOOT_ID = Path("/proc/sys/kernel/random/boot_id")
FIRST_INSTALL_BOOT = "first-install-boot"
PANEL_UPDATE_BOOT = "panel-update-boot"
# Rollback can restore a pre-0.6.4 unit with two synchronous graph probes.
FILTER_START_TIMEOUT = 55


def check_install_conflict(home, paths, state_path, state):
    binary = home / ".local/bin" / shared.APP
    if state is not None:
        # Older fork releases installed flat files but still wrote the recovery record.
        # If an upstream install replaced the live binary of a versioned fork, the
        # recovery record alone no longer identifies what is installed.
        published = state_path.parent / "installations/current" / shared.APP
        if not binary.is_file() or not published.is_file() or points_to(binary, published):
            return
        if binary.read_bytes() == published.read_bytes():
            return
        conflict = binary
    else:
        # Upstream uses the same paths and has no recovery record. Its uninstaller
        # keeps user settings by default. These paths indicate an installed copy.
        candidates = [binary]
        defaults = shared.locations({}, home)
        for root in (paths, defaults):
            destinations = shared.release_destinations(home, root)
            candidates.extend(destinations[name] for name in (
                f"{shared.APP}.desktop", "frame-update.sh", "frame-mic-denoise.so",
                shared.FILTER_CONFIG, "frame-mic-tracker.lua"))
            candidates.extend(root["config"] / "systemd/user" / unit for unit in (shared.PANEL, shared.FILTER))
            fragment = shared.wp_dropin(root["config"])
            if fragment.is_file() and shared.own_tracker_fragment(fragment):
                candidates.append(fragment)
        conflict = next((path for path in candidates if path.is_file()), None)
        if conflict is None:
            return
    raise shared.OperationError(
        f"Conflicting Frame Mic Tuner installation found at {conflict}. "
        "Uninstall the upstream edition first by running './install.sh --uninstall' from the "
        "upstream release or source checkout (https://github.com/sasaken1102r/frame-mic-tuner). "
        "Use the original account and XDG directories. "
        "Restart the headset before installing Dragon Mic"
    )


def prepare_install(path, state, paths, source, panel_update=False):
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


def tracker_install_compatible(objects):
    if not shared.tracker_graph_compatible(objects):
        return False
    if not shared.metadata_object_present(objects, "filters"):
        raise shared.OperationError('PipeWire did not list the "filters" metadata object')
    return True


def stage_tracker(source, paths):
    fragment = shared.wp_dropin(paths["config"])
    guard = paths["config"] / shared.TRACKER_GUARD
    shared.check_tracker_fragment(fragment)

    escaped = json.dumps(str(fragment), ensure_ascii=False)[1:-1].replace("%", "%%")
    # systemctl show joins the hook arguments with spaces. Use one token to
    # identify the guard version and its exact fragment, including paths with spaces.
    guard_id = f"frame-mic-guard-v7-{os.fsencode(fragment).hex()}"
    guard_text = (source / guard.name).read_text(encoding="utf-8").replace("@GUARD_ID@", guard_id).replace(
        "@FRAGMENT@", escaped)
    script = paths["data"] / "wireplumber/scripts/frame-mic-tracker.lua"
    template = (source / fragment.name).read_text(encoding="utf-8").replace("@POLICY_ID@", uuid.uuid4().hex)
    policy = template.replace('"@SCRIPT_PATH@"', json.dumps(str(script), ensure_ascii=False))
    try:
        if not VALVE_TRACKER.is_file():
            raise shared.OperationError("Valve's microphone tracker was not found")
        shared.wait_for_graph(tracker_install_compatible, "the Steam Frame microphone filter layout", timeout=5)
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
    # Publish the dashboard launcher as a regular file in the applications directory.
    linked_destinations = {name: path for name, path in destinations.items() if name != f"{shared.APP}.desktop"}
    if all(points_to(path, current / name) for name, path in linked_destinations.items()):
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
    for name, path in linked_destinations.items():
        if not points_to(path, current / name):
            point_to(path, current / name)


def saved_path(path, backup=None):
    if path.is_symlink():
        return {"target": os.readlink(path)}
    if shared.present(path):
        mode = path.stat().st_mode
        if not stat.S_ISREG(mode):
            raise shared.OperationError(f"Unexpected installation path type: {path}")
        if backup is not None:
            shutil.copy2(path, backup)
            return {"backup": str(backup)}
        return {"text": path.read_bytes().decode("utf-8"), "mode": stat.S_IMODE(mode)}
    return None


def restore_file(path, backup):
    shared.durable_mkdir(path.parent)
    staging = shared.install_tmp(path)
    staging.unlink(missing_ok=True)
    try:
        shutil.copy2(backup, staging)
        with staging.open("rb") as file:
            os.fsync(file.fileno())
        staging.replace(path)
        shared.sync_dir(path.parent)
    finally:
        staging.unlink(missing_ok=True)


def restore_activation(journal):
    if not shared.present(journal):
        return
    rollback = shared.read_state(journal)
    current = journal.parent / "current"
    previous_current = rollback["paths"][str(current)]
    installed_current = saved_path(current)
    # Older journals were written after migration, so any change to current
    # meant activation had started. New journals also cover the migration.
    activated = (installed_current == {"target": rollback["release"]} if "release" in rollback
                 else installed_current != previous_current)
    if not rollback.get("filter_change_tracked") and not rollback["filter_may_have_changed"] and activated:
        rollback["filter_may_have_changed"] = True
        shared.write_state(journal, rollback)
    shared.log("Restoring the installation before the interrupted or failed activation.")
    for name, before in rollback["paths"].items():
        path = Path(name)
        shared.install_tmp(path).unlink(missing_ok=True)
        if before is not None and "backup" in before:
            restore_file(path, before["backup"])
            continue
        if saved_path(path) == before:
            continue
        if before is None:
            shared.remove(path)
            shared.sync_dir(path.parent)
        elif "target" in before:
            point_to(path, before["target"])
        else:
            shared.durable_mkdir(path.parent)
            shared.atomic_write(path, before["text"], mode=before["mode"])
    shared.systemctl("daemon-reload")
    if rollback["filter_may_have_changed"]:
        if rollback["filter_was_active"]:
            shared.systemctl("restart", shared.FILTER, timeout=FILTER_START_TIMEOUT)
            shared.systemctl("is-active", "--quiet", shared.FILTER)
        else:
            status = shared.systemctl("show", "--property=LoadState,ActiveState", shared.FILTER,
                                      check=False).stdout.splitlines()
            if not {"LoadState=not-found", "ActiveState=inactive"}.issubset(status):
                shared.systemctl("stop", shared.FILTER)
    journal.unlink()
    shared.sync_dir(journal.parent)
    shared.log("Restored the previous installation and service configuration.")


def filters_ready(objects):
    settings = shared.metadata(objects, "sm-settings") or {}
    plugins = shared.DENOISE_PLUGINS
    required = plugins.values() if shared.NOISE_MODE_KEY in settings else (plugins["frame-mic-denoise.so"],)
    available = {shared.node_props(obj).get("node.name") for obj in objects
                 if obj.get("type") == "PipeWire:Interface:Node"
                 and (obj.get("info") or {}).get("state") in ("suspended", "idle", "running")}
    return all(capture in available and capture.removesuffix("_capture") + "_source" in available
               for _, capture in required)


def read_boot_id(path):
    try:
        with path.open(encoding="utf-8") as marker:
            return marker.readline().strip()
    except (OSError, UnicodeError):
        return ""


def activate_release(home, paths, release, source, autostart, panel_update, denoise_changed,
                     journal, destinations, known_roots):
    store = release.parent
    current = store / "current"
    previous = store / "previous"
    boot_id = read_boot_id(BOOT_ID)
    first_install = (not destinations[shared.APP].is_file() or
                     read_boot_id(current / FIRST_INSTALL_BOOT) == boot_id)
    update_pending = panel_update or read_boot_id(current / PANEL_UPDATE_BOOT) == boot_id
    unit_dir = paths["config"] / "systemd/user"
    guard = paths["config"] / shared.TRACKER_GUARD
    contrib = source / "contrib"
    denoise = contrib / "denoise"
    filter_conf = paths["data"] / shared.APP / shared.FILTER_CONFIG
    config_path = json.dumps(str(filter_conf), ensure_ascii=False)[1:-1].replace("%", "%%")
    fragment = shared.wp_dropin(paths["config"])
    fragment_path = json.dumps(str(fragment), ensure_ascii=False)[1:-1].replace("%", "%%")
    panel_text = (contrib / shared.PANEL).read_text(encoding="utf-8")
    filter_text = ((denoise / shared.FILTER).read_text(encoding="utf-8")
                   .replace("@CONFIG_PATH@", config_path).replace("@TRACKER_FRAGMENT@", fragment_path))

    manager_env = shared.systemd_environment(shared.systemctl("show-environment").stdout)
    manager_paths = shared.locations(manager_env, home)
    manager_units = manager_paths["config"] / "systemd/user"
    enabled_units = (shared.FILTER, shared.PANEL) if autostart else (shared.FILTER,)
    enable_links = sorted({directory / f"{target}.wants" / unit
                           for directory in (unit_dir, manager_units) for unit in enabled_units
                           for target in shared.UNIT_TARGETS[unit]})
    legacy_links = sorted({root[location] / "systemd/user" / shared.LEGACY_FILTER_WANTS
                           for root in (*known_roots, paths, manager_paths) for location in ("config", "runtime")})
    legacy_links = [path for path in legacy_links if path.is_symlink() and path.readlink().name == shared.FILTER]
    active = shared.systemctl("is-active", "--quiet", shared.FILTER, check=False)
    if active.returncode not in (0, 3, 4):
        detail = active.stderr.strip() or f"exit {active.returncode}"
        raise shared.OperationError(f"Could not check {shared.FILTER}: {detail}")
    rollback = {
        "version": 1,
        "release": release.name,
        "paths": {str(path): saved_path(path) for path in
                  (current, previous, guard, unit_dir / shared.PANEL, unit_dir / shared.FILTER,
                   *enable_links, *legacy_links)},
        "filter_was_active": active.returncode == 0,
        "filter_change_tracked": True,
        "filter_may_have_changed": False,
    }
    # A first install can publish links whose targets only exist after activation.
    # Record every changed destination before migrating any of them.
    desktop = f"{shared.APP}.desktop"
    changed = {name: path for name, path in destinations.items()
               if name == desktop or not points_to(path, current / name)}
    backup_dir = None
    for name, path in changed.items():
        backup = None
        if not path.is_symlink() and path.is_file():
            if backup_dir is None:
                backup_dir = Path(tempfile.mkdtemp(prefix="release-", dir=store))
            backup = backup_dir / name
        rollback["paths"][str(path)] = saved_path(path, backup)
    if backup_dir is not None:
        sync_release(backup_dir)
    shared.write_state(journal, rollback)
    try:
        link_live_paths(store, destinations, [shared.release_destinations(home, root) for root in known_roots])
        policy = stage_tracker(contrib / "wireplumber", paths)
        (release / "90-frame-mic.conf").write_text(policy, encoding="utf-8")

        install_integration(unit_dir / shared.PANEL, panel_text)
        unit_changed = install_integration(unit_dir / shared.FILTER, filter_text)
        for path in legacy_links:
            path.unlink(missing_ok=True)
            shared.sync_dir(path.parent)
        shared.systemctl("daemon-reload")
        for unit in enabled_units:
            shared.systemctl("enable", unit)
            status = shared.systemctl("is-enabled", unit).stdout.strip()
            if status != "enabled":
                raise shared.OperationError(f"{unit} did not become enabled ({status or 'unknown'}).")
        # SteamOS can order its audio services after SteamVR. A surviving
        # override that orders this filter before SteamVR closes that cycle.
        before = shared.systemctl("show", "--property=Before", "--value", shared.FILTER).stdout.split()
        if "steamvr.service" in before:
            raise shared.OperationError(f"{shared.FILTER} is still ordered before SteamVR.")

        # The headset reloads the WirePlumber tracker at boot. Keep all running
        # filter nodes intact while the old tracker is still in charge.
        defer_filters = bool(boot_id and update_pending)
        tracker_active = False
        if not defer_filters or (first_install and policy != shared.NATIVE_POLICY):
            # A read failure does not tell us whether the running tracker is ready.
            try:
                objects = shared.graph()
            except (shared.OperationError, ValueError):
                objects = shared.wait_for_graph(lambda _: True, "the running PipeWire graph before activation", timeout=5)
            tracker_active = shared.tracker_ready(objects)
        # Keep restart markers in the release so they follow activation and rollback.
        if boot_id and first_install and not tracker_active and policy != shared.NATIVE_POLICY:
            (release / FIRST_INSTALL_BOOT).write_text(f"{boot_id}\n{fragment}", encoding="utf-8")
        if boot_id and update_pending:
            (release / PANEL_UPDATE_BOOT).write_text(f"{boot_id}\n", encoding="utf-8")
        sync_release(release)
        old_release = current.readlink()
        point_to(previous, old_release)
        point_to(current, Path(release.name))
        if defer_filters:
            shared.log("The updated microphone filters will load after restarting the headset.")
        else:
            rollback["filter_may_have_changed"] = True
            shared.write_state(journal, rollback)
            if tracker_active:
                action = "restart" if unit_changed or denoise_changed else "start"
                shared.systemctl(action, shared.FILTER, timeout=FILTER_START_TIMEOUT)
                shared.systemctl("is-active", "--quiet", shared.FILTER)
                shared.wait_for_graph(filters_ready, f"the {shared.FILTER} PipeWire nodes", timeout=5)
            else:
                shared.systemctl("stop", shared.FILTER)
                if policy == shared.NATIVE_POLICY:
                    shared.log("Custom noise removal is unavailable with the SteamOS microphone tracker.")
        launcher = destinations[desktop]
        shared.durable_mkdir(launcher.parent)
        shared.atomic_write(launcher, (release / desktop).read_text(encoding="utf-8"), mode=0o644)
        journal.unlink()
    except (Exception, KeyboardInterrupt) as error:
        try:
            restore_activation(journal)
        except (Exception, KeyboardInterrupt) as recovery_error:
            raise shared.OperationError(f"Activation failed ({error or 'interrupted'}). "
                                        f"Recovery is pending: {recovery_error or 'interrupted'}") from error
        raise

    try:
        shared.sync_dir(store)
    except OSError as error:
        shared.log(f"Could not flush the completed installation to disk: {error}")
    return old_release, policy


def install_release(home, state_path, paths, source, autostart, panel_update):
    state = shared.read_state(state_path)
    if state is not None and state["uninstalling"]:
        raise shared.OperationError("Uninstall recovery is pending. Finish uninstalling before installing again.")
    check_install_conflict(home, paths, state_path, state)
    check_requirements(source)
    store = state_path.parent / "installations"
    journal = store / "pending-activation.json"
    restore_activation(journal)
    destinations = shared.release_destinations(home, paths)
    shared.check_playback_fragment(destinations[shared.PLAYBACK_POLICY])
    binary = destinations[shared.APP]
    if panel_update and not binary.is_file():
        raise shared.OperationError("Frame Mic Tuner was removed before the update could be installed.")
    state = prepare_install(state_path, state, paths, source, panel_update)

    build = source / "build"
    if (source / "CMakeLists.txt").is_file():
        if not (build / "build.ninja").is_file():
            subprocess.run(["cmake", "-G", "Ninja", "-S", source, "-B", build, "-DBUILD_TESTING=OFF"], check=True)
        subprocess.run(["ninja", "-C", build], check=True)
    else:
        build = source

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
        **{name: build / name for name in shared.DENOISE_PLUGINS},
        "frame-mic-tracker.lua": tracker / "frame-mic-tracker.lua",
        shared.PLAYBACK_POLICY: tracker / shared.PLAYBACK_POLICY,
        **{f"{shared.APP}-{size}.png": contrib / f"icons/{shared.APP}-{size}.png" for size in (48, 128, 256)},
    }
    executables = {shared.APP, f"{shared.APP}-uninstall", "frame-update.sh"}
    for name, path in inputs.items():
        shutil.copyfile(path, release / name)
        (release / name).chmod(0o755 if name in executables else 0o644)
    desktop = f"{shared.APP}.desktop"
    icon = str(destinations[f"{shared.APP}-256.png"])
    # The desktop-entry format treats backslashes and control whitespace as escapes.
    icon = icon.translate(str.maketrans({"\\": r"\\", "\n": r"\n", "\r": r"\r", "\t": r"\t"}))
    launcher_text = (contrib / desktop).read_text(encoding="utf-8")
    launcher_text = launcher_text.replace("Icon=@ICON@", f"Icon={icon}").replace("Exec=@BINARY@", f"Exec={binary}")
    (release / desktop).write_text(launcher_text, encoding="utf-8")
    if shutil.which("desktop-file-validate"):
        try:
            shared.run("desktop-file-validate", str(release / desktop))
        except shared.OperationError as error:
            shared.log(str(error))
    template = (denoise / shared.FILTER_CONFIG).read_text(encoding="utf-8")
    extra_filters = (denoise / "extra-noise-filters.conf").read_text(encoding="utf-8")
    # A running pre-upgrade WirePlumber tracker can still use the original node.
    for name, extra in ((shared.FILTER_CONFIG, extra_filters), (shared.FILTER_COMPAT_CONFIG, "")):
        config = template.replace("@EXTRA_NS_MODULES@", extra)
        for plugin, (placeholder, _) in shared.DENOISE_PLUGINS.items():
            config = config.replace(f'"{placeholder}"', json.dumps(str(destinations[plugin]), ensure_ascii=False))
        (release / name).write_text(config, encoding="utf-8")
    denoise_changed = any(not destinations[name].is_file() or
                          destinations[name].read_bytes() != (release / name).read_bytes()
                          for name in (shared.FILTER_CONFIG, shared.FILTER_COMPAT_CONFIG, *shared.DENOISE_PLUGINS))
    known_roots = [{key: Path(value) for key, value in root.items()} for root in state["roots"]]
    shared.check_tracker_fragment(shared.wp_dropin(paths["config"]))
    # Older panel updaters may pass the original install arguments.
    previous, policy = activate_release(home, paths, release, source, autostart and not panel_update, panel_update,
                                        denoise_changed, journal, destinations, known_roots)
    try:
        for old in store.glob("release-*"):
            if old.name not in (previous.name, release.name):
                shared.remove(old, tree=True)
        (paths["config"] / shared.APP / "install-args").unlink(missing_ok=True)
    except (shared.OperationError, OSError) as error:
        shared.log(f"Could not clean up old installation files: {error}")
    try:
        shared.refresh_desktop({paths["data"]})
    except shared.OperationError as error:
        shared.log(f"Could not refresh the desktop caches: {error}")
    try:
        autostart_state = shared.systemctl("is-enabled", shared.PANEL, check=False).stdout.strip()
        panel_running = shutil.which("pgrep") and shared.run("pgrep", "-x", shared.APP, check=False).returncode == 0
    except shared.OperationError as error:
        shared.log(f"Could not read panel status: {error}")
        autostart_state, panel_running = "unknown", False
    shared.log(f"Installed {binary} (start with SteamVR: {autostart_state or 'unknown'}).")
    dashboard_path = "+ (launch a program) > Dragon Mic, then the dragon icon."
    if policy != shared.NATIVE_POLICY:
        shared.log("=" * 56)
        shared.log("INSTALLATION COMPLETE - HEADSET RESTART REQUIRED")
        shared.log("Restart your Steam Frame before using Dragon Mic.")
        shared.log("After restarting, open the SteamVR dashboard.")
        shared.log(dashboard_path)
        shared.log("=" * 56)
    else:
        shared.log(f"Open it from the SteamVR dashboard: {dashboard_path}")
        if panel_running:
            shared.log("Quit the running panel or restart SteamVR to use the new version.")
        shared.log("Restart your Steam Frame to load the WirePlumber playback state rule.")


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
    # Includes the extraction directory used by already-installed updaters.
    update_root = (paths["cache"] / shared.APP / "update").resolve()
    panel_update = source.is_relative_to(update_root)
    with shared.operation_lock(home):
        install_release(home, state_path, paths, source, args.autostart, panel_update)
    return 0


if __name__ == "__main__":
    shared.run_cli(main)
