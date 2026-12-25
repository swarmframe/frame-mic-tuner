import fcntl
import errno
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

import apply_release as installer
import install_shared as shared
import uninstall as removal


class UninstallTests(unittest.TestCase):
    def test_tracker_fallbacks_and_trial_expiry(self):
        lua = shutil.which("lua5.4") or shutil.which("lua")
        if not lua:
            self.skipTest("Lua interpreter is unavailable")
        root = Path(removal.__file__).parent
        subprocess.run([lua, str(root / "tests/test_tracker.lua"),
                        str(root / "contrib/wireplumber/frame-mic-tracker.lua")], check=True)

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.home = Path(self.temp.name).resolve()
        self.paths = shared.locations({"XDG_RUNTIME_DIR": str(self.home / "run")}, self.home)
        self.state_path = self.home / ".local/state/frame-mic-tuner/restore.json"
        self.script = self.home / "uninstall.py"
        self.installed = self.home / ".local/bin/frame-mic-tuner-uninstall"
        self.binary = self.home / ".local/bin/frame-mic-tuner"
        self.config = self.paths["config"] / shared.APP / "config.json"
        self.dropin = shared.wp_dropin(self.paths["config"])
        self.denoise = self.paths["data"] / shared.APP / "frame-mic-denoise.conf"
        self.recording = self.denoise.parent / "recordings/voice-example.wav"
        self.cache = self.paths["cache"] / shared.APP / "update.log"
        self.catalog = self.cache.parent / "apps.json"
        self.icon = self.cache.parent / "icons/companion.png"
        for file in (self.script, self.installed, self.binary, self.config, self.denoise, self.recording, self.cache,
                     self.catalog, self.icon):
            self.write(file, "application file\n")
        self.write(self.dropin, "custom.frame-mic-tracker\n")
        self.shared = self.paths["cache"] / "unrelated-app/catalog.json"
        self.write(self.shared, "shared cache\n")
        self.system_calls = []
        self.pipewire_active = True
        self.wireplumber_active = True
        self.pulse_active = False
        self.pulse_socket_active = False
        self.filter_active = False
        self.install_graph = []
        self.wait_for_graph = shared.wait_for_graph
        self.stop_unit = removal.stop_unit
        for module, name, fake in (
                (shared, "systemctl", self.fake_systemctl),
                (removal, "stop_unit", self.fake_stop_unit),
                (removal, "disable_unit", lambda unit: self.system_calls.append(("disable", unit))),
                (removal, "stop_processes", lambda *_: None),
                (removal, "app_processes", lambda *_: iter(())),
                (removal, "verify_units", lambda: self.system_calls.append(("verify",))),
                (shared, "refresh_desktop", lambda *_: None),
                (shared, "wait_for_graph", lambda *_, **__: []),
                (shared, "log", lambda *_: None)):
            mock = patch.object(module, name, fake)
            mock.start()
            self.addCleanup(mock.stop)
        collect = removal.collected_paths

        def isolated_paths(home, roots):
            files, trees, *other = collect(home, roots)
            return ({path for path in files if self.home in path.parents},
                    {path for path in trees if self.home in path.parents}, *other)

        mock = patch.object(removal, "collected_paths", isolated_paths)
        mock.start()
        self.addCleanup(mock.stop)

    def write(self, path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def fake_systemctl(self, *args, **kwargs):
        self.system_calls.append(args)
        if args[:2] == ("show", "--property=LoadState,ActiveState,ControlPID,MainPID"):
            if args[-1] == removal.PIPEWIRE_PULSE_SOCKET:
                active = "active" if self.pulse_socket_active else "inactive"
                return SimpleNamespace(stdout=f"LoadState=loaded\nActiveState={active}\nControlPID=0\n")
            running = {removal.PIPEWIRE: self.pipewire_active, shared.WIREPLUMBER: self.wireplumber_active,
                       removal.PIPEWIRE_PULSE: self.pulse_active}
            if args[-1] in running:
                active = "active" if running[args[-1]] else "inactive"
                pid = 123 if running[args[-1]] else 0
                return SimpleNamespace(stdout=f"LoadState=loaded\nActiveState={active}\nControlPID=0\nMainPID={pid}\n")
        if args in (("restart", removal.PIPEWIRE), ("start", removal.PIPEWIRE)):
            self.pipewire_active = True
        if args in (("start", shared.WIREPLUMBER), ("stop", shared.WIREPLUMBER)):
            self.wireplumber_active = args[0] == "start"
        if args == ("stop", removal.PIPEWIRE_PULSE_SOCKET):
            self.pulse_socket_active = False
        if args == ("stop", removal.PIPEWIRE_PULSE):
            # A reconnect immediately activates the daemon if its listener is up.
            self.pulse_active = self.pulse_socket_active
        if args == ("start", removal.PIPEWIRE_PULSE_SOCKET):
            self.pulse_socket_active = True
        if args == ("start", removal.PIPEWIRE_PULSE):
            self.pulse_active = self.pulse_socket_active = True
        status = 0
        if args == ("is-active", "--quiet", shared.FILTER) and not self.filter_active:
            status = 3
        if args in (("start", shared.FILTER), ("restart", shared.FILTER), ("stop", shared.FILTER)):
            self.filter_active = args[0] != "stop"
        if status and kwargs.get("check", True):
            raise shared.OperationError(f"{args[-1]} is inactive")
        stdout = "enabled\n" if args[0] == "is-enabled" and kwargs.get("check", True) else ""
        return SimpleNamespace(stdout=stdout, stderr="", returncode=status)

    @staticmethod
    def filter_node(name, state="suspended"):
        return {"type": "PipeWire:Interface:Node", "info": {"state": state, "props": {"node.name": name}}}

    def run_uninstall(self):
        removal.uninstall(self.home, self.state_path, self.paths, self.script)

    def fake_stop_unit(self, unit):
        self.system_calls.append(("stop", unit))
        if unit == shared.WIREPLUMBER:
            self.wireplumber_active = False

    def stop_pulse_unit(self, unit):
        if unit in (removal.PIPEWIRE_PULSE_SOCKET, removal.PIPEWIRE_PULSE):
            self.stop_unit(unit)
        else:
            self.fake_stop_unit(unit)

    def test_legacy_cleanup_preserves_unrelated_audio_and_shared_cache(self):
        guard = self.write(self.paths["config"] / shared.TRACKER_GUARD, "application startup guard\n")
        unrelated_guard = self.write(guard.with_name("50-other-settings.conf"), "unrelated settings\n")
        marker = self.write(self.paths["runtime"] / f"{shared.APP}-wireplumber" / "last-start", "")
        settings = self.write(self.paths["wp_state"] / "sm-settings",
                              "[sm-settings]\nframe-mic.echo-cancel=true\nbluetooth.autoswitch=true\n")
        streams = self.write(self.paths["wp_state"] / "stream-props",
                             "[stream-props]\nAudio/Sink:application.name:Frame Mic Tuner={}\n"
                             "Audio/Sink:application.name:game={}\n")
        legacy_links = [self.paths[root] / "systemd/user" / link
                        for root in ("config", "runtime")
                        for link in (shared.LEGACY_FILTER_WANTS, f"other.target.requires/{shared.FILTER}")]
        for link in legacy_links:
            link.parent.mkdir(parents=True)
            link.symlink_to(self.paths["config"] / "systemd/user" / shared.FILTER)
        unrelated_link = legacy_links[-1].with_name("other.service")
        unrelated_link.symlink_to(self.home / "missing-other.service")

        self.run_uninstall()

        for link in legacy_links:
            self.assertFalse(shared.present(link), str(link))
        self.assertTrue(unrelated_link.is_symlink())
        self.assertEqual(settings.read_text(), "[sm-settings]\nbluetooth.autoswitch=true\n")
        self.assertEqual(streams.read_text(), "[stream-props]\nAudio/Sink:application.name:game={}\n")
        self.assertTrue(self.shared.is_file())
        self.assertFalse(guard.exists())
        self.assertFalse(marker.parent.exists())
        self.assertTrue(unrelated_guard.is_file())
        for path in (self.script, self.installed, self.binary, self.config, self.dropin, self.denoise, self.recording, self.cache,
                     self.catalog, self.icon, self.state_path):
            self.assertFalse(path.exists(), str(path))
        self.assertLess(self.system_calls.index(("stop", shared.UPDATE)),
                        self.system_calls.index(("restart", removal.PIPEWIRE)))
        self.assertIn(("verify",), self.system_calls)

    def test_never_installed_skips_audio_reload(self):
        for path in (self.binary, self.installed, self.dropin):
            path.unlink()
        for directory in (self.config.parent, self.denoise.parent, self.cache.parent):
            shutil.rmtree(directory)
        self.write(self.script.parent / "CMakeLists.txt", "")
        with patch.object(shared, "graph", return_value=self.native_audio_graph()):
            self.run_uninstall()

        audio_units = {removal.PIPEWIRE, shared.WIREPLUMBER, removal.PIPEWIRE_PULSE, removal.PIPEWIRE_PULSE_SOCKET}
        self.assertFalse(any(call[0] in ("start", "stop", "restart") and call[-1] in audio_units
                             for call in self.system_calls))
        self.assertTrue(self.script.is_file())
        self.assertTrue(self.shared.is_file())
        self.assertFalse(self.state_path.parent.exists())

    def test_no_install_record_cleans_orphaned_wireplumber_settings(self):
        for path in (self.binary, self.installed, self.dropin, self.denoise):
            path.unlink()
        settings = self.write(self.paths["wp_state"] / "0.5/sm-settings",
                              "[sm-settings]\nframe-mic.echo-cancel=true\nbluetooth.autoswitch=true\n")
        streams = self.write(self.paths["wp_state"] / "0.5/stream-props",
                             "[stream-props]\nAudio/Sink:application.name:Frame Mic Tuner={}\n"
                             "Audio/Sink:application.name:game={}\n")
        staging = self.write(shared.install_tmp(settings), "interrupted application write")
        self.pulse_active = self.pulse_socket_active = True
        with patch.object(shared, "graph", return_value=self.native_audio_graph()), \
                patch.object(removal, "stop_unit", self.stop_pulse_unit):
            self.run_uninstall()

        self.assertEqual(settings.read_text(), "[sm-settings]\nbluetooth.autoswitch=true\n")
        self.assertEqual(streams.read_text(), "[stream-props]\nAudio/Sink:application.name:game={}\n")
        self.assertFalse(staging.exists())
        self.assertFalse(self.state_path.parent.exists())
        self.assertIn(("restart", removal.PIPEWIRE), self.system_calls)
        self.assertTrue(self.pulse_active and self.pulse_socket_active)

    def test_uninstall_removes_only_owned_playback_rows_and_the_private_steam_log(self):
        for path in (self.binary, self.dropin, self.denoise):
            path.unlink()
        stream = self.paths["wp_state"] / "stream-properties"
        stream.parent.mkdir(parents=True)
        header = b"[stream-properties]\r\n"
        old_key = b"Audio/Sink:media.name:frame-mic-tuner-play.1036.spatialize_filter_chain"
        retained = (b"# " + old_key + b"={}\r\n"
                    b"Output/Audio:application.id:other:frame-mic-tuner-play:other={}\r\n"
                    b"Output/Audio:media.name:frame-mic-tuner-play.1036.spatialize_filter_chain-extra={}\r\n"
                    b"Audio/Source:media.name:frame-mic-tuner-play.1036.spatialize_filter_chain={}\r\n"
                    b"Output/Audio:application.name:some-other-app={\"mute\":true}\r\n"
                    b"[other]\r\n" + old_key + b"={}")
        original = (header + old_key + b"={}\r\n"
                    b"Output/Audio:media.name:frame-mic-tuner-play.1036.spatialize_filter_chain={}\r\n"
                    b"Audio/Sink:application.id:frame-mic-tuner-play={}\r\n"
                    b"Output/Audio:application.id:frame-mic-tuner-play={}\r\n"
                    b"Output/Audio:application.name:Frame\\sMic\\sTuner={}\r\n" + retained)
        stream.write_bytes(original)
        stream.chmod(0o640)
        private_log = self.write(self.paths["data"] / "Steam/logs/vrclient_frame-mic-tuner.txt", "app log\n")
        shared_log = self.write(private_log.with_name("vrserver.txt"), "shared log\n")
        unrelated_log = self.write(private_log.with_name("vrclient_frame-mic-tuner-other.txt"), "unrelated log\n")
        alias = self.home / ".steam/steam"
        alias.parent.mkdir()
        alias.symlink_to(private_log.parent.parent, target_is_directory=True)

        with patch.object(shared, "graph", return_value=self.native_audio_graph()), stream.open("rb") as reader:
            self.run_uninstall()
            self.assertEqual(reader.read(), original)

        self.assertEqual(stream.read_bytes(), header + retained)
        self.assertEqual(stream.stat().st_mode & 0o777, 0o640)
        self.assertFalse(private_log.exists())
        self.assertEqual(shared_log.read_text(), "shared log\n")
        self.assertEqual(unrelated_log.read_text(), "unrelated log\n")
        self.assertTrue(alias.is_symlink())
        self.assertEqual(self.system_calls.count(("restart", removal.PIPEWIRE)), 1)

    def test_wireplumber_state_under_lock_is_preserved_and_audio_recovers(self):
        state_file = self.write(self.paths["wp_state"] / "stream-properties",
                                "[stream-properties]\nOutput/Audio:application.id:frame-mic-tuner-play={}\n")
        original = state_file.read_bytes()
        with state_file.open("r+b") as handle:
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
            with self.assertRaisesRegex(shared.OperationError, "File is locked"):
                self.run_uninstall()
        self.assertEqual(state_file.read_bytes(), original)
        self.assertTrue(self.wireplumber_active)
        self.assertTrue(self.installed.is_file())
        self.assertFalse(shared.read_state(self.state_path)["audio_reloaded"])
        self.run_uninstall()
        self.assertEqual(state_file.read_text(), "[stream-properties]\n")

    def test_wireplumber_cleanup_aborts_on_concurrent_edit_or_reactivation(self):
        original = "[stream-properties]\nOutput/Audio:application.id:frame-mic-tuner-play={}\n"
        changed = original + "Output/Audio:application.id:another-app={\"mute\":true}\n"
        for change, error in (("in-place", "changed during cleanup"), ("replace", "changed during cleanup"),
                              ("reactivate", "started again"), ("queued", "queued")):
            with self.subTest(change=change):
                path = self.write(self.paths["wp_state"] / "stream-properties", original)
                check_stopped = removal.verify_wp_stopped

                def concurrent_change():
                    if change == "queued":
                        jobs = SimpleNamespace(stdout="42 wireplumber.service start waiting\n")
                        with patch.object(shared, "systemctl", return_value=jobs):
                            check_stopped()
                        return
                    if change == "reactivate":
                        self.wireplumber_active = True
                    elif change == "replace":
                        self.write(path.with_suffix(".external"), changed).replace(path)
                    else:
                        path.write_text(changed)
                    check_stopped()

                with patch.object(removal, "verify_wp_stopped", concurrent_change):
                    with self.assertRaisesRegex(shared.OperationError, error):
                        self.run_uninstall()
                self.assertEqual(path.read_text(), changed if change in ("in-place", "replace") else original)
                self.assertTrue(self.wireplumber_active)
                self.assertTrue(self.installed.is_file())
                self.assertFalse(shared.present(shared.install_tmp(path)))

    @unittest.skipUnless(sys.platform == "linux", "Requires Linux process and POSIX lock checks")
    def test_wireplumber_state_cleanup_detects_other_linux_writers(self):
        original = "[stream-properties]\nOutput/Audio:application.id:frame-mic-tuner-play={}\n"
        path = self.write(self.paths["wp_state"] / "stream-properties", original)
        holder = """
import ctypes
import fcntl
import sys

with open(sys.argv[1], "r+b") as source:
    if sys.argv[2] == "lock":
        fcntl.lockf(source.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
    if sys.argv[2] == "daemon":
        assert ctypes.CDLL(None).prctl(15, b"wireplumber", 0, 0, 0) == 0
        source.close()
    print("ready", flush=True)
    sys.stdin.read()
"""
        for mode, error in (("lock", "File is locked"), ("open", "File is open for writing"),
                            ("daemon", "Another WirePlumber process")):
            with self.subTest(mode=mode), subprocess.Popen(
                    [sys.executable, "-B", "-c", holder, str(path), mode],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as process:
                try:
                    self.assertEqual(process.stdout.readline(), "ready\n")
                    with self.assertRaisesRegex(shared.OperationError, error):
                        self.run_uninstall()
                    self.assertEqual(path.read_text(), original)
                    self.assertTrue(self.wireplumber_active)
                finally:
                    process.communicate(timeout=5)
        self.run_uninstall()
        self.assertEqual(path.read_text(), "[stream-properties]\n")

    def test_uninstall_refuses_to_remove_a_foreign_log_at_the_exact_path(self):
        log = self.paths["data"] / "Steam/logs/vrclient_frame-mic-tuner.txt"
        log.parent.mkdir(parents=True)
        private_file = self.write(self.home / "important.log", "keep\n")
        for link in (log.symlink_to, log.hardlink_to):
            link(private_file)
            with self.assertRaisesRegex(shared.OperationError, "Unexpected file type, owner, links or permissions"):
                self.run_uninstall()
            self.assertTrue(shared.present(log))
            self.assertEqual(private_file.read_text(), "keep\n")
            self.assertTrue(self.installed.is_file())
            log.unlink()
        self.write(log, "app log\n")
        self.run_uninstall()
        self.assertFalse(log.exists())
        self.assertEqual(private_file.read_text(), "keep\n")
        self.assertEqual(self.system_calls.count(("restart", removal.PIPEWIRE)), 1)

    def test_no_install_record_reloads_a_surviving_live_app_node(self):
        for path in (self.binary, self.installed, self.dropin, self.denoise):
            path.unlink()
        native = self.native_audio_graph()

        def live_graph():
            if ("restart", removal.PIPEWIRE) in self.system_calls:
                return native
            return [*native, self.filter_node("frame_mic_denoise_source")]

        with patch.object(shared, "graph", side_effect=live_graph), \
                patch.object(shared, "wait_for_graph", self.check_graph):
            self.run_uninstall()

        self.assertIn(("restart", removal.PIPEWIRE), self.system_calls)
        self.assertFalse(self.state_path.parent.exists())

    def test_compatible_tracker_layouts_require_the_builtin_mic_and_filter_pair(self):
        def node(name, **props):
            return {"info": {"props": {"node.name": name, **props}}}

        def microphone_filter(name):
            return node(name, **{"steamos.mic_filter": "true", "filter.smart": True})

        filters = [microphone_filter(name) for name in ("eq_source", "echo_cancel_source",
                                                      "echo_cancel_sink", "ns_source")]
        metadata = [{"props": {"metadata.name": name}} for name in ("default", "filters")]
        builtin = node(shared.FRAME_MIC, **{"media.class": "Audio/Source"})
        legacy = [builtin, *metadata, *filters]
        fallback = microphone_filter("echo_cancel_fallback_source")
        self.assertTrue(shared.tracker_graph_compatible(legacy))
        self.assertTrue(shared.tracker_graph_compatible([*legacy, fallback,
                                                        microphone_filter("echo_cancel_fallback_sink")]))
        self.assertTrue(shared.tracker_graph_compatible([builtin, *metadata, microphone_filter("dsp_source")]))
        self.assertFalse(shared.tracker_graph_compatible([*legacy, fallback]))
        self.assertFalse(shared.tracker_graph_compatible(legacy[1:]))
        self.assertFalse(shared.tracker_graph_compatible(legacy[:-1]))

    def test_tracker_start_requires_its_marker_and_observed_filter_values(self):
        def node(node_id, name, media_class, **props):
            return {"id": node_id, "info": {"props": {"node.name": name, "media.class": media_class, **props}}}

        def metadata(name, **values):
            return {"props": {"metadata.name": name},
                    "metadata": [{"subject": 0, "key": key, "value": value} for key, value in values.items()]}

        mic = node(10, shared.FRAME_MIC, "Audio/Source")
        speaker = node(11, "speaker", "Audio/Sink")
        filtered = [node(12, "dsp_source", "Audio/Source",
                         **{"steamos.mic_filter": True, "filter.smart": True})]
        defaults = metadata("default", **{"default.audio.source": {"name": shared.FRAME_MIC},
                                          "default.audio.sink": {"name": "speaker"}})
        filters = metadata("filters")
        settings = metadata("sm-settings", **dict.fromkeys(removal.SETTINGS, True))
        client = {"type": "PipeWire:Interface:Client",
                  "info": {"props": {shared.TRACKER_READY: True, "application.process.id": 123}}}
        graph = [mic, speaker, *filtered, defaults, filters, settings, client]

        self.assertFalse(removal.tracker_start_ready([obj for obj in graph if obj is not filters], "123"))
        self.assertFalse(removal.tracker_start_ready(graph, "123"))
        observed = {"subject": 12, "key": "filter.smart.disabled", "value": True}
        filters["metadata"] = [{**observed, "subject": 999}]
        self.assertFalse(removal.tracker_start_ready(graph, "123"))
        filters["metadata"] = [{**observed, "value": "unexpected"}]
        self.assertFalse(removal.tracker_start_ready(graph, "123"))
        filters["metadata"] = [observed]
        self.assertFalse(removal.tracker_start_ready(graph, "999"))
        self.assertTrue(removal.tracker_start_ready([obj for obj in graph if obj is not speaker], "123"))
        recorder = node(13, "recorder", "Stream/Input/Audio", **{"target.object": shared.FRAME_MIC})
        recorder["info"]["state"] = "running"
        self.assertTrue(removal.tracker_start_ready([*graph, recorder], "123"))

    def test_systemd_guard_only_fails_after_successful_recovery_staging(self):
        guard = Path(removal.__file__).parent / "contrib/wireplumber" / Path(shared.TRACKER_GUARD).name
        hooks = dict(line.split("=:", 1) for line in guard.read_text().splitlines() if line.startswith("Exec"))
        self.assertEqual(set(hooks), {"ExecStartPre", "ExecStartPost", "ExecStopPost"})
        helper = self.write(self.home / "startup-check.py",
                            "import os, sys\nprint(sys.argv[1])\nraise SystemExit(int(os.environ['CHECK_RESULT']))\n")

        def run_hook(name, **env):
            argv = shlex.split(hooks[name])
            argv[0] = shutil.which("bash")
            argv[2] = argv[2].replace("/usr/bin/python3", shlex.quote(sys.executable))
            argv[4:] = (str(helper), str(self.dropin), str(self.home / "run"))
            return subprocess.run(argv, env={**os.environ, **env}, capture_output=True, text=True)

        starting = run_hook("ExecStartPre", CHECK_RESULT="2")
        self.assertEqual(starting.returncode, 0)
        self.assertEqual(starting.stdout.strip(), "--guard-tracker-before-start")
        for result, expected in ((0, 0), (1, 0), (2, 0), (42, 1)):
            with self.subTest(result=result):
                self.assertEqual(run_hook("ExecStartPost", CHECK_RESULT=str(result)).returncode, expected)
        for result in ("success", "", "exit-code"):
            with self.subTest(service_result=result):
                stopped = run_hook("ExecStopPost", SERVICE_RESULT=result, CHECK_RESULT="42")
                self.assertEqual(stopped.returncode, 0)
                self.assertEqual(stopped.stdout.strip(), "--guard-tracker-after-failure" if result == "exit-code" else "")

    def test_guard_only_rolls_back_current_release_with_confirmed_load_failure(self):
        runtime = self.home / "run"
        runtime.mkdir()
        feature = f"{shared.TRACKER_FEATURE}." + "a" * 32
        policy = f'provides = "{feature}",\n'
        self.write(self.dropin, policy)
        invocation = "b" * 32
        failure = f"optional component '{feature} [script/lua: /path/to/tracker.lua]' failed to load: example"
        with patch.dict(os.environ, {"INVOCATION_ID": invocation, "MAINPID": "123"}), \
                patch.object(shared, "graph", side_effect=AssertionError("WirePlumber startup must not wait for the graph")), \
                patch.object(shared, "run", return_value=SimpleNamespace(stdout="")) as journal:
            self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime))
            self.assertEqual(self.dropin.read_text(), policy)
            for message in (failure.replace(feature, f"{shared.TRACKER_FEATURE}." + "c" * 32),
                            failure.replace("optional component", "loading unrelated component")):
                journal.return_value.stdout = message
                self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime))
                self.assertEqual(self.dropin.read_text(), policy)

            def publish_new(*args, **kwargs):
                self.write(self.dropin, policy.replace("a" * 32, "c" * 32))
                return SimpleNamespace(stdout=failure)
            journal.side_effect = publish_new
            self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime))
            self.assertTrue(self.dropin.exists())
            self.assertFalse((runtime / "native-pending").exists())

            self.write(self.dropin, policy)
            journal.side_effect = None
            journal.return_value.stdout = failure
            self.assertTrue(removal.guard_tracker(self.home, self.dropin, runtime))
            self.assertEqual(self.dropin.read_text(), policy)
            self.assertTrue((runtime / "native.env").is_file())
            self.assertTrue((runtime / "native-pending").is_file())
            self.assertIn(f"_SYSTEMD_INVOCATION_ID={invocation}", journal.call_args.args)
            self.assertIn("_PID=123", journal.call_args.args)

            with patch.object(shared, "graph", side_effect=shared.OperationError("default devices still settling")):
                self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime))
            self.assertFalse((runtime / "native-pending").exists())

    def test_guard_recovers_from_fatal_dependency_resolution_after_wireplumber_exits(self):
        runtime = self.home / "run"
        runtime.mkdir()
        feature = f"{shared.TRACKER_FEATURE}.{'a' * 32}"
        invocation = "b" * 32
        failure = f"no component provides 'support.settings', required by '{feature} [script/lua: /tracker.lua]'"
        self.write(self.dropin, f'provides = "{feature}",\n')
        with patch.dict(os.environ, {"INVOCATION_ID": invocation, "MAINPID": ""}), \
                patch.object(removal, "check_tracker_start") as check, \
                patch.object(shared, "run", return_value=SimpleNamespace(stdout="")) as journal:
            for message in (failure.replace(feature, f"{shared.TRACKER_FEATURE}.{'c' * 32}"),
                            failure.replace("no component provides", "loading dependency")):
                journal.return_value.stdout = message
                self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime, after_failure=True))
                self.assertTrue(self.dropin.exists())

            journal.return_value.stdout = failure
            self.assertTrue(removal.guard_tracker(self.home, self.dropin, runtime, after_failure=True))
            journal.assert_called_with("journalctl", "--user", "--boot", "--no-pager", "--output=cat",
                                       f"_SYSTEMD_USER_UNIT={shared.WIREPLUMBER}",
                                       f"_SYSTEMD_INVOCATION_ID={invocation}", "_COMM=wireplumber", timeout=2)
            check.assert_not_called()
            self.assertTrue(self.dropin.is_file())
            self.assertTrue((runtime / "native.env").is_file())
            self.assertTrue((runtime / "native-pending").is_file())

            journal.reset_mock()
            self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime, after_failure=True))
            journal.assert_not_called()
            self.assertTrue((runtime / "native-pending").is_file())

    def test_guard_recovers_when_the_policy_disables_a_required_native_tracker(self):
        runtime = self.home / "run"
        runtime.mkdir()
        source = Path(removal.__file__).parent / "contrib/wireplumber" / self.dropin.name
        policy = source.read_text().replace("@POLICY_ID@", "a" * 32).replace("@SCRIPT_PATH@", "/tracker.lua")
        invocation = "b" * 32
        failure = ("failed to load components: component 'steamos.microphone-tracker [virtual]'"
                   " is disabled, required by \n")
        self.write(self.dropin, policy)
        with patch.dict(os.environ, {"INVOCATION_ID": invocation}), \
                patch.object(shared, "run", return_value=SimpleNamespace(stdout=failure)) as journal:
            self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime, after_failure=True))
            removal.remember_tracker_start(self.dropin, runtime, "c" * 32)
            self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime, after_failure=True))

            removal.remember_tracker_start(self.dropin, runtime, invocation)
            self.write(self.dropin, policy + "# Replaced after startup\n")
            self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime, after_failure=True))
            self.assertTrue(self.dropin.is_file())

            self.write(self.dropin, policy)
            journal.return_value.stdout = failure.replace("steamos.microphone-tracker", "other.feature")
            self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime, after_failure=True))
            journal.return_value.stdout = failure
            self.assertTrue(removal.guard_tracker(self.home, self.dropin, runtime, after_failure=True))
            self.assertEqual(self.dropin.read_text(), policy)
            self.assertTrue((runtime / "native.env").is_file())
            self.assertTrue((runtime / "native-pending").is_file())

    def test_guard_waits_for_the_operation_lock_and_rechecks_the_policy(self):
        runtime = self.home / "run"
        runtime.mkdir()
        policy = f'provides = "{shared.TRACKER_FEATURE}.{"a" * 32}",\n'
        replacement = policy.replace("a" * 32, "b" * 32)
        lock = os.open(self.home, os.O_RDONLY | os.O_DIRECTORY)
        self.addCleanup(os.close, lock)

        for changed in (True, False):
            with self.subTest(changed=changed):
                self.write(self.dropin, policy)
                fcntl.flock(lock, fcntl.LOCK_EX)

                def release_lock(_):
                    if changed:
                        self.write(self.dropin, replacement)
                    fcntl.flock(lock, fcntl.LOCK_UN)

                sleep = Mock(side_effect=release_lock)
                clock = SimpleNamespace(monotonic=shared.time.monotonic, sleep=sleep)
                with patch.object(shared, "time", clock), \
                        patch.object(removal, "tracker_load_failed", return_value=True):
                    staged = removal.guard_tracker(self.home, self.dropin, runtime, after_failure=True)
                sleep.assert_called_once()
                self.assertEqual(staged, not changed)
                if changed:
                    self.assertEqual(self.dropin.read_text(), replacement)
                else:
                    self.assertEqual(self.dropin.read_text(), policy)
                    self.assertTrue((runtime / "native.env").is_file())
                self.assertEqual((runtime / "native-pending").exists(), not changed)

    def test_startup_guard_can_bypass_a_fragment_in_a_read_only_config(self):
        runtime = self.home / "run"
        runtime.mkdir()
        user_conf = self.paths["config"]
        other = self.write(self.dropin.with_name("80-other.conf"), "other WirePlumber rules\n")
        client = self.write(user_conf / "pipewire/client.conf", "client rules\n")
        feature = f"{shared.TRACKER_FEATURE}." + "a" * 32
        self.write(self.dropin, f'provides = "{feature}",\n')
        unlink = Path.unlink

        def unlink_read_only_fragment(path, *args, **kwargs):
            if path == self.dropin:
                raise OSError(errno.EROFS, "read-only")
            return unlink(path, *args, **kwargs)

        with patch.dict(os.environ, {"XDG_CONFIG_HOME": str(user_conf), "WIREPLUMBER_CONFIG_DIR": ""}), \
                patch.object(Path, "unlink", new=unlink_read_only_fragment), \
                patch.object(removal, "tracker_load_failed", return_value=True), \
                patch.object(removal, "check_tracker_start", side_effect=shared.OperationError("tracker missing")):
            self.assertTrue(removal.guard_tracker(self.home, self.dropin, runtime))
        self.assertTrue(self.dropin.exists())
        self.assertTrue((runtime / "native-pending").exists())
        shadow = Path(json.loads((runtime / "native.env").read_text().removeprefix("XDG_CONFIG_HOME=")))
        self.assertFalse(shared.wp_dropin(shadow).exists())
        self.assertEqual((shared.wp_dropin(shadow).parent / other.name).resolve(), other)
        self.assertEqual((shadow / "pipewire/client.conf").resolve(), client)

    def test_override_is_enabled_only_after_the_startup_guard_is_loaded(self):
        source = Path(removal.__file__).parent / "contrib/wireplumber"
        native_tracker = self.write(self.home / "valve.lua", "Valve tracker\n")
        paths = {**self.paths, "config": self.home / "new config"}
        fragment = shared.wp_dropin(paths["config"])
        guard_id = f"frame-mic-guard-v7-{os.fsencode(fragment).hex()}"
        hook = f"{{ path=/usr/bin/bash ; argv[]=/usr/bin/bash -c script {guard_id} arg ; }}"
        phases = ("ExecStartPre", "ExecStartPost", "ExecStopPost")
        loaded = "\n".join(f"{phase}={hook}" for phase in phases)
        with patch.object(installer, "VALVE_TRACKER", native_tracker):
            old_guard = f"frame-mic-guard-v6-{os.fsencode(fragment).hex()}"
            wrong_path = f"frame-mic-guard-v7-{os.fsencode(self.dropin).hex()}"
            invalid = ("", loaded.replace(guard_id, old_guard), loaded.replace(guard_id, wrong_path),
                       *("\n".join(f"{other}={hook}" for other in phases if other != phase) for phase in phases))
            for properties in invalid:
                with patch.object(shared, "systemctl", return_value=SimpleNamespace(stdout=properties)):
                    self.assertEqual(installer.stage_tracker(source, paths), shared.NATIVE_POLICY)

            with patch.object(shared, "systemctl", return_value=SimpleNamespace(stdout=loaded)):
                first = installer.stage_tracker(source, paths)
                second = installer.stage_tracker(source, paths)
                self.assertRegex(first, r'provides = "custom\.frame-mic-tracker\.[0-9a-f]{32}",')
                # A hard dependency would disable the tracker on older WirePlumber.
                self.assertRegex(first, r'\bafter\s*=\s*\[\s*support\.client-context\s*\]')
                self.assertNotRegex(first, r'\brequires\s*=\s*\[[^\]]*support\.client-context')
                self.assertNotEqual(first, second)
            guard_text = (paths["config"] / shared.TRACKER_GUARD).read_text()
            self.assertEqual(guard_text.count(guard_id), 3)
            self.assertIn(f'"{fragment}"', guard_text)

            with patch.object(shared, "wait_for_graph", side_effect=shared.OperationError("Incompatible")):
                self.assertEqual(installer.stage_tracker(source, self.paths), shared.NATIVE_POLICY)
            self.assertEqual(self.dropin.read_text(), "custom.frame-mic-tracker\n")

    def test_install_checks_the_registry_when_idle_filter_metadata_is_omitted(self):
        graph = self.native_audio_graph()
        graph[3]["info"]["props"]["node.name"] = shared.FRAME_MIC
        graph.extend({"info": {"props": {"node.name": name, "steamos.mic_filter": True, "filter.smart": True}}}
                     for name in ("eq_source", "echo_cancel_source", "echo_cancel_sink", "ns_source",
                                  "echo_cancel_fallback_source", "echo_cancel_fallback_sink"))
        filters = {"props": {"metadata.name": "filters"}, "metadata": []}
        unrelated = 'Found "steamos-filters" metadata 78\n'
        with patch.object(shared, "run", return_value=SimpleNamespace(stdout=unrelated)) as run:
            self.assertFalse(installer.tracker_install_compatible(graph[:-1]))
            self.assertTrue(installer.tracker_install_compatible([*graph, filters]))
            run.assert_not_called()
            for invalid in (unrelated, unrelated + 'Found "filters" metadata invalid\n', ""):
                run.return_value.stdout = invalid
                with self.assertRaisesRegex(shared.OperationError, 'did not list the "filters" metadata object'):
                    installer.tracker_install_compatible(graph)
            run.return_value.stdout = unrelated + 'Found "filters" metadata 50\n'
            self.assertTrue(installer.tracker_install_compatible(graph))
            run.assert_called_with("pw-metadata", "--list", timeout=2)

    def test_install_recovers_from_idle_registry_failure(self):
        for path in (self.binary, self.installed, self.denoise, self.dropin):
            path.unlink()
        entry = self.fake_release(self.home / "new", "new version")
        native_tracker = self.write(self.home / "valve.lua", "Valve tracker\n")
        self.install_graph = self.native_audio_graph()
        self.install_graph[3]["info"]["props"]["node.name"] = shared.FRAME_MIC
        self.install_graph.append({"info": {"props": {"node.name": "dsp_source",
                                                     "steamos.mic_filter": True, "filter.smart": True}}})
        guard_id = f"frame-mic-guard-v7-{os.fsencode(self.dropin).hex()}"

        def systemctl(*args, **kwargs):
            if args == ("show", "--property=ExecStartPre,ExecStartPost,ExecStopPost", shared.WIREPLUMBER):
                hook = f"{{ argv[]=/usr/bin/bash -c script {guard_id} arg ; }}"
                return SimpleNamespace(stdout=f"ExecStartPre={hook}\nExecStartPost={hook}\nExecStopPost={hook}\n")
            return self.fake_systemctl(*args, **kwargs)

        def run(*args, **kwargs):
            if args == ("pw-metadata", "--list"):
                return registry()
            return SimpleNamespace(stdout="", stderr="", returncode=1)

        clock = iter(range(40))
        with patch.object(installer, "VALVE_TRACKER", native_tracker), \
                patch.object(shared, "wait_for_graph", self.wait_for_graph), \
                patch.object(shared, "time", SimpleNamespace(monotonic=lambda: next(clock), sleep=lambda _: None)), \
                patch.object(shared, "systemctl", systemctl), patch.object(shared, "log") as log, \
                patch.object(shared, "run", run):
            registry = Mock(side_effect=shared.OperationError("pw-metadata timed out"))
            self.assertEqual(self.install_package(entry), 0)
            self.assertEqual(self.dropin.read_text(), shared.NATIVE_POLICY)
            messages = [call.args[0] for call in log.call_args_list]
            self.assertTrue(any("pw-metadata timed out" in message for message in messages))
            self.assertTrue(any("Custom noise removal is unavailable" in message for message in messages))
            self.assertNotIn("INSTALLATION COMPLETE - HEADSET RESTART REQUIRED", messages)

            log.reset_mock()
            registry = Mock(side_effect=[shared.OperationError("pw-metadata timed out"),
                                         SimpleNamespace(stdout='Found "filters" metadata 50\n')])
            self.assertEqual(self.install_package(entry), 0)
            self.assertEqual(registry.call_count, 2)
            messages = [call.args[0] for call in log.call_args_list]
            self.assertIn("INSTALLATION COMPLETE - HEADSET RESTART REQUIRED", messages)
            self.assertIn("Restart your Steam Frame before using Dragon Mic.", messages)

        self.assertIn(shared.TRACKER_FEATURE, self.dropin.read_text())
        self.assertFalse(self.filter_active)
        self.assertNotIn(("restart", shared.WIREPLUMBER), self.system_calls)

    def test_failed_audio_reload_preserves_recovery_and_retries(self):
        self.pulse_active = True
        self.pulse_socket_active = True

        def fails_first(*args, **kwargs):
            result = self.fake_systemctl(*args, **kwargs)
            if args == ("restart", removal.PIPEWIRE):
                raise shared.OperationError("PipeWire restart failed")
            if args == ("start", removal.PIPEWIRE):
                raise shared.OperationError("PipeWire recovery start failed")
            return result

        with patch.object(shared, "systemctl", fails_first), patch.object(removal, "stop_unit", self.stop_pulse_unit):
            with self.assertRaisesRegex(shared.OperationError, "PipeWire restart failed"):
                self.run_uninstall()
        for path in (self.script, self.installed, self.state_path):
            self.assertTrue(path.is_file())
        self.assertLess(self.system_calls.index(("start", removal.PIPEWIRE)),
                        self.system_calls.index(("start", shared.WIREPLUMBER)))
        self.assertIn(("start", removal.PIPEWIRE_PULSE_SOCKET), self.system_calls)
        self.assertIn(("start", removal.PIPEWIRE_PULSE), self.system_calls)
        state = shared.read_state(self.state_path)
        self.assertFalse(state["audio_reloaded"])
        self.assertTrue(state["pulse_socket_active"])
        self.assertTrue(self.pulse_socket_active)
        self.assertTrue(self.pulse_active)
        self.run_uninstall()
        self.assertFalse(self.installed.exists())

    def test_wireplumber_start_failure_still_restarts_running_pulse_bridge(self):
        self.pulse_active = True

        def fail_wireplumber(*args, **kwargs):
            result = self.fake_systemctl(*args, **kwargs)
            if args == ("start", shared.WIREPLUMBER):
                raise shared.OperationError("WirePlumber start failed")
            return result

        with patch.object(shared, "systemctl", fail_wireplumber):
            with self.assertRaisesRegex(shared.OperationError, "WirePlumber start failed"):
                self.run_uninstall()

        self.assertLess(self.system_calls.index(("start", shared.WIREPLUMBER)),
                        self.system_calls.index(("start", removal.PIPEWIRE_PULSE)))
        self.assertFalse(shared.read_state(self.state_path)["audio_reloaded"])
        self.assertTrue(self.installed.is_file())
        self.run_uninstall()
        self.assertFalse(self.state_path.exists())

    def test_failed_final_verification_preserves_installed_uninstall_entry_for_retry(self):
        self.record_flat_fork_install()
        entry = self.fake_release(self.home / "package", "new version")
        self.assertEqual(self.install_package(entry), 0)
        with patch.object(removal, "verify_units", side_effect=shared.OperationError("verification failed")):
            with self.assertRaisesRegex(shared.OperationError, "verification failed"):
                removal.uninstall(self.home, self.state_path, self.paths, self.installed)

        self.assertTrue(self.installed.is_file())
        self.assertTrue((self.installed.resolve().parent / shared.SHARED_MODULE).is_file())
        self.assertTrue(shared.read_state(self.state_path)["audio_reloaded"])
        removal.uninstall(self.home, self.state_path, self.paths, self.installed)
        self.assertFalse(shared.present(self.installed))
        self.assertFalse(self.state_path.exists())

    def test_foreign_tracker_fragment_is_detected_before_uninstall_changes_services(self):
        self.dropin.write_text("another application's policy\n", encoding="utf-8")
        with self.assertRaisesRegex(shared.OperationError, "belongs to another configuration"):
            self.run_uninstall()
        self.assertTrue(self.binary.is_file())
        self.assertFalse(self.state_path.exists())
        self.assertFalse(any(call[0] in ("stop", "disable") for call in self.system_calls))

    def test_failure_to_stop_service_leaves_application_intact(self):
        def fail_stop(unit):
            if unit == shared.FILTER:
                raise shared.OperationError("filter is still running")

        with patch.object(removal, "stop_unit", fail_stop):
            with self.assertRaisesRegex(shared.OperationError, "filter is still running"):
                self.run_uninstall()
        self.assertTrue(self.script.is_file())
        self.assertTrue(self.binary.is_file())
        self.assertTrue(self.dropin.is_file())

    def test_offline_microphone_restores_only_exact_saved_mute(self):
        state = shared.make_state(False)
        key = "alsa_card.usb-mic:input:analog-input"
        state["mutes"] = {"mic-route": {"name": "usb-mic", "file": "default-routes", "key": key,
                                        "before": False, "applied": True}}
        shared.write_state(self.state_path, state)
        other_route = "alsa_card.usb-mic:input:other"
        output_route = "alsa_card.usb-mic:output:headphones"
        routes = self.write(self.paths["wp_state"] / "default-routes",
                            f'[default-routes]\n{key}={{"mute":true,"volume":0.4}}\n'
                            f'{other_route}={{"mute":true}}\n{output_route}={{"mute":true}}\n')
        with patch.object(shared, "graph", return_value=[]), patch.object(shared, "run") as run:
            self.run_uninstall()
        run.assert_not_called()
        self.assertEqual(routes.read_text(),
                         f'[default-routes]\n{key}={{"mute":false,"volume":0.4}}\n'
                         f'{other_route}={{"mute":true}}\n{output_route}={{"mute":true}}\n')
        for path in (self.installed, self.state_path, self.binary, self.cache):
            self.assertFalse(path.exists(), str(path))
        self.assertEqual(self.system_calls.count(("restart", removal.PIPEWIRE)), 1)

    def test_offline_unmatched_microphone_does_not_block_uninstall(self):
        state = shared.make_state(False)
        state["mutes"] = {"unknown": {"name": "usb-mic", "file": None, "key": None,
                                      "before": False, "applied": True}}
        shared.write_state(self.state_path, state)
        with patch.object(shared, "graph", return_value=[]), patch.object(shared, "log") as log:
            self.run_uninstall()
        self.assertFalse(self.installed.exists())
        self.assertFalse(self.state_path.exists())
        self.assertTrue(any("no matching live input or saved mute entry" in call.args[0] for call in log.call_args_list))

    def test_default_device_choices_and_history_stay_byte_identical(self):
        audio_state = self.write(self.paths["wp_state"] / "default-nodes",
                                 "[default-nodes]\ndefault.configured.audio.sink=usb\n"
                                 "default.configured.audio.source=mic\n"
                                 "default.configured.audio.sink.0=previous\n"
                                 "default.configured.video.source=camera\n")
        new_audio_state = self.write(self.paths["wp_state"] / "0.6/default-streams",
                                     "[default-streams]\ndefault.configured.audio.sink=usb\n")
        originals = [file.read_bytes() for file in (audio_state, new_audio_state)]
        state = shared.make_state(False)
        state["defaults"] = {"sink": "speakers", "source": None}
        state["default_history"] = {str(audio_state): {"sink": ["default.configured.audio.sink=speakers"]}}
        shared.write_state(self.state_path, state)
        with patch.object(shared, "graph", return_value=self.native_audio_graph()), patch.object(shared, "run") as run:
            self.run_uninstall()
        self.assertEqual(originals, [file.read_bytes() for file in (audio_state, new_audio_state)])
        run.assert_not_called()

    def test_release_cleanup_only_removes_packaged_files(self):
        for helper in ("apply_release.py", "install.py"):
            with self.subTest(helper=helper):
                release = self.home / helper
                owned = ["install.sh", helper, "uninstall.py", shared.SHARED_MODULE, shared.APP,
                         "contrib/icons/frame-mic-tuner-48.png", *shared.DENOISE_PLUGINS, *shared.PANEL_PREVIEW_FILES,
                         "third_party/rnnoise/COPYING"]
                for name in owned:
                    self.write(release / name, "owned\n")
                self.write(release / shared.RELEASE_MANIFEST, "\n".join(owned) + "\n")
                extra = self.write(release / "contrib/icons/personal.txt", "keep me\n")
                notes = self.write(release / "docs/notes.txt", "keep me\n")
                helpers = removal.remove_release(release)
                self.assertEqual(helpers, {release / "uninstall.py", release / shared.SHARED_MODULE})
                self.assertTrue(extra.is_file())
                self.assertTrue((release / "uninstall.py").is_file())
                self.assertTrue((release / shared.SHARED_MODULE).is_file())
                self.assertFalse((release / "install.sh").exists())
                self.assertFalse((release / helper).exists())
                for name in (*shared.DENOISE_PLUGINS, *shared.PANEL_PREVIEW_FILES):
                    self.assertFalse((release / name).exists())
                removal.finish_uninstall(release / "uninstall.py", self.installed, self.state_path, helpers)
                self.assertTrue(extra.is_file())
                self.assertTrue(notes.is_file())
                self.assertFalse((release / shared.SHARED_MODULE).exists())

    def test_mute_record_identifies_route_before_mutation(self):
        config = shared.make_state(False)
        shared.write_state(self.state_path, config)
        objects = [
            {"props": {"metadata.name": "default"}, "metadata": [
                {"subject": 0, "key": "default.audio.source", "value": {"name": "usb-mic"}}]},
            {"id": 27, "info": {"props": {"node.name": "usb-mic", "media.class": "Audio/Source",
                                        "device.id": "28", "card.profile.device": 3}}},
            {"id": 28, "type": "PipeWire:Interface:Device", "info": {
                "props": {"device.name": "alsa_card.usb-mic"},
                "params": {"Route": [
                    {"device": 3, "direction": "Output", "name": "output",
                     "props": {"mute": False, "channelVolumes": [0.5]}},
                    {"device": 3, "direction": "Input", "name": "mic-input",
                     "props": {"mute": False, "channelVolumes": [0.5]}},
                ]}}},
        ]

        def set_mute(*args, **kwargs):
            records = shared.read_state(self.state_path)["mutes"]
            self.assertEqual(records, {"default-routes:alsa_card.usb-mic:input:mic-input": {
                "name": "usb-mic", "file": "default-routes", "key": "alsa_card.usb-mic:input:mic-input",
                "before": False, "applied": False, "pending": True}})
            self.assertEqual(args, ("wpctl", "set-mute", "27", "1"))

        with patch.object(shared, "graph", return_value=objects), \
                patch.object(removal, "mute_value", side_effect=[False, True]) as read, \
                patch.object(shared, "run", set_mute):
            removal.change_mute(self.state_path, True)
        self.assertEqual([call.args for call in read.call_args_list], [(27,), (27,)])
        record, = shared.read_state(self.state_path)["mutes"].values()
        self.assertTrue(record["applied"])
        self.assertNotIn("pending", record)

    def test_failed_mute_reversal_preserves_uninstall_recovery(self):
        for before in (False, True):
            for fails_command in (False, True):
                with self.subTest(before=before, fails_command=fails_command):
                    shared.write_state(self.state_path, shared.make_state(False))
                    live = before

                    def set_mute(*args, **kwargs):
                        nonlocal live
                        live = args[-1] == "1"

                    with patch.object(shared, "graph", return_value=self.native_audio_graph()), \
                            patch.object(shared, "wait_for_graph", self.check_graph), \
                            patch.object(removal, "mute_value", side_effect=lambda _: live), \
                            patch.object(shared, "run", side_effect=set_mute) as run:
                        removal.change_mute(self.state_path, not before)
                        run.side_effect = shared.OperationError("wpctl failed") if fails_command else None
                        with self.assertRaises(shared.OperationError):
                            removal.change_mute(self.state_path, before)
                        state = shared.read_state(self.state_path)
                        record, = state["mutes"].values()
                        self.assertEqual(record["before"], before)
                        self.assertEqual(record["applied"], not before)
                        self.assertNotIn("pending", record)
                        run.side_effect = set_mute
                        removal.restore_audio(state)
                        self.assertEqual(live, before)

    def test_uninstall_recovers_mute_when_write_succeeded_but_readback_failed(self):
        shared.write_state(self.state_path, shared.make_state(False))
        with patch.object(shared, "graph", return_value=self.native_audio_graph()), \
                patch.object(shared, "run"), \
                patch.object(removal, "mute_value", side_effect=[False, shared.OperationError("read failed")]):
            with self.assertRaisesRegex(shared.OperationError, "read failed"):
                removal.change_mute(self.state_path, True)

        state = shared.read_state(self.state_path)
        record, = state["mutes"].values()
        self.assertFalse(record["applied"])
        stream = self.write(self.paths["wp_state"] / "stream-props",
                            '[stream-props]\nAudio/Source:node.name:microphone={"mute":true}\n')
        self.fake_stop_unit(shared.WIREPLUMBER)
        removal.clean_wp_state({self.paths["wp_state"]}, state, self.paths["wp_state"])
        self.assertEqual(stream.read_text(), '[stream-props]\nAudio/Source:node.name:microphone={"mute":false}\n')

    def test_native_stream_state_cleanup_preserves_other_properties(self):
        state = shared.make_state(False)
        identity = "stream-props:Audio/Source:node.name:virtual-mic"
        state["mutes"][identity] = {"name": "virtual-mic", "file": "stream-props",
                                    "key": "Audio/Source:node.name:virtual-mic", "before": True, "applied": False}
        payload = json.dumps({"mute": False, "volume": 0.8})
        stream = self.write(self.paths["wp_state"] / "stream-properties",
                            "[stream-properties]\n"
                            "Output/Audio:application.name:Frame Mic Tuner={}\n"
                            f"Audio/Source:node.name:virtual-mic={payload}\n"
                            "Audio/Source:node.name:another-mic={\"mute\":true}\n")
        self.fake_stop_unit(shared.WIREPLUMBER)
        self.assertEqual(removal.clean_wp_state({self.paths["wp_state"]}, state, self.paths["wp_state"]), [identity])
        self.assertEqual(stream.read_text(),
                         "[stream-properties]\n"
                         "Audio/Source:node.name:virtual-mic={\"mute\": true, \"volume\": 0.8}\n"
                         "Audio/Source:node.name:another-mic={\"mute\":true}\n")

    def test_running_pulse_bridge_restarts_with_native_stack(self):
        self.pulse_active = True
        self.pulse_socket_active = True
        with self.assertRaisesRegex(shared.OperationError, "has not stopped .*ActiveState=active"):
            self.stop_unit(removal.PIPEWIRE_PULSE)
        self.system_calls.clear()

        with patch.object(removal, "stop_unit", self.stop_pulse_unit), patch.object(shared, "log") as log:
            self.run_uninstall()

        messages = [call.args[0] for call in log.call_args_list]
        completed = next(index for index, message in enumerate(messages) if message.startswith("Uninstall verified."))
        guidance = " ".join(messages[completed + 1:])
        self.assertIn("microphone test", guidance)
        self.assertIn("reboot the headset", guidance)
        self.assertIn("systemctl --user restart steamvr.service", guidance)
        self.assertNotIn(("restart", "steamvr.service"), self.system_calls)
        self.assertLess(self.system_calls.index(("stop", removal.PIPEWIRE_PULSE_SOCKET)),
                        self.system_calls.index(("stop", removal.PIPEWIRE_PULSE)))
        self.assertLess(self.system_calls.index(("stop", removal.PIPEWIRE_PULSE)),
                        self.system_calls.index(("restart", removal.PIPEWIRE)))
        self.assertLess(self.system_calls.index(("start", shared.WIREPLUMBER)),
                        self.system_calls.index(("start", removal.PIPEWIRE_PULSE_SOCKET)))
        self.assertLess(self.system_calls.index(("start", removal.PIPEWIRE_PULSE_SOCKET)),
                        self.system_calls.index(("start", removal.PIPEWIRE_PULSE)))
        self.assertTrue(self.pulse_socket_active)
        self.assertTrue(self.pulse_active)

    def test_uninstall_restores_an_idle_pulse_listener_without_starting_the_daemon(self):
        self.pulse_socket_active = True
        with patch.object(removal, "stop_unit", self.stop_pulse_unit):
            self.run_uninstall()
        self.assertLess(self.system_calls.index(("stop", removal.PIPEWIRE_PULSE_SOCKET)),
                        self.system_calls.index(("restart", removal.PIPEWIRE)))
        self.assertIn(("start", removal.PIPEWIRE_PULSE_SOCKET), self.system_calls)
        self.assertNotIn(("start", removal.PIPEWIRE_PULSE), self.system_calls)
        self.assertTrue(self.pulse_socket_active)
        self.assertFalse(self.pulse_active)

    def test_uninstall_retries_an_old_recovery_record_with_the_pulse_listener_stopped(self):
        state = shared.make_state(False)
        state.update(uninstalling=True, pulse_active=True)
        shared.write_state(self.state_path, state)
        self.dropin.unlink()
        self.binary.unlink()
        with patch.object(removal, "stop_unit", self.stop_pulse_unit):
            self.run_uninstall()
        self.assertIn(("start", removal.PIPEWIRE_PULSE), self.system_calls)
        self.assertTrue(self.pulse_socket_active)
        self.assertTrue(self.pulse_active)
        self.assertFalse(self.state_path.exists())

    def test_interrupted_stop_reopens_pulse_and_keeps_the_retry_record(self):
        self.pulse_active = self.pulse_socket_active = True

        def interrupt_after_socket_stop(*args, **kwargs):
            result = self.fake_systemctl(*args, **kwargs)
            if args == ("stop", removal.PIPEWIRE_PULSE_SOCKET):
                raise KeyboardInterrupt
            return result

        with patch.object(shared, "systemctl", interrupt_after_socket_stop), \
                patch.object(removal, "stop_unit", self.stop_pulse_unit), self.assertRaises(KeyboardInterrupt):
            self.run_uninstall()
        self.assertTrue(self.pipewire_active and self.wireplumber_active)
        self.assertTrue(self.pulse_socket_active and self.pulse_active)
        state = shared.read_state(self.state_path)
        self.assertTrue(state["pulse_socket_active"] and state["pulse_active"])
        self.assertFalse(state["audio_reloaded"])
        self.assertTrue(self.installed.is_file())

        with patch.object(removal, "stop_unit", self.stop_pulse_unit):
            self.run_uninstall()
        self.assertFalse(self.state_path.exists())
        self.assertFalse(self.installed.exists())

    def test_uninstall_retries_a_transient_socket_start_failure(self):
        self.pulse_socket_active = True
        fail_socket_start = True

        def start_fails_once(*args, **kwargs):
            nonlocal fail_socket_start
            if args == ("start", removal.PIPEWIRE_PULSE_SOCKET) and fail_socket_start:
                self.system_calls.append(args)
                fail_socket_start = False
                raise shared.OperationError("Pulse socket could not be started")
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(shared, "systemctl", start_fails_once), \
                patch.object(removal, "stop_unit", self.stop_pulse_unit):
            self.run_uninstall()
        self.assertEqual(self.system_calls.count(("start", removal.PIPEWIRE_PULSE_SOCKET)), 2)
        self.assertTrue(self.pulse_socket_active)
        self.assertFalse(self.pulse_active)
        self.assertFalse(self.state_path.exists())

    def test_successful_start_is_not_enough_if_required_socket_stays_inactive(self):
        self.pulse_socket_active = True

        def socket_does_not_stay_up(*args, **kwargs):
            result = self.fake_systemctl(*args, **kwargs)
            if args == ("start", removal.PIPEWIRE_PULSE_SOCKET):
                self.pulse_socket_active = False
            return result

        with patch.object(shared, "systemctl", socket_does_not_stay_up), \
                patch.object(removal, "stop_unit", self.stop_pulse_unit), \
                self.assertRaisesRegex(shared.OperationError, "pipewire-pulse.socket did not stay active"):
            self.run_uninstall()
        self.assertEqual(self.system_calls.count(("start", removal.PIPEWIRE_PULSE_SOCKET)), 2)
        self.assertFalse(shared.read_state(self.state_path)["audio_reloaded"])
        self.assertTrue(self.installed.exists())

        with patch.object(removal, "stop_unit", self.stop_pulse_unit):
            self.run_uninstall()
        self.assertTrue(self.pulse_socket_active)
        self.assertFalse(self.state_path.exists())

    def test_missing_pulse_units_do_not_block_audio_recovery(self):
        def systemctl(*args, **kwargs):
            if args[:2] == ("show", "--property=LoadState,ActiveState,ControlPID,MainPID") and \
                    args[-1] in (removal.PIPEWIRE_PULSE_SOCKET, removal.PIPEWIRE_PULSE):
                return SimpleNamespace(stdout="LoadState=not-found\nActiveState=inactive\n")
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(shared, "systemctl", systemctl), patch.object(removal, "stop_unit", self.stop_pulse_unit):
            self.run_uninstall()
        self.assertNotIn(("stop", removal.PIPEWIRE_PULSE_SOCKET), self.system_calls)
        self.assertNotIn(("start", removal.PIPEWIRE_PULSE_SOCKET), self.system_calls)
        self.assertNotIn(("start", removal.PIPEWIRE_PULSE), self.system_calls)
        self.assertFalse(self.state_path.exists())

    def test_uninstall_keeps_preexisting_optional_pulse_failures_from_blocking_a_retry(self):
        units = (removal.PIPEWIRE_PULSE_SOCKET, removal.PIPEWIRE_PULSE)

        def systemctl(*args, **kwargs):
            if args[:2] == ("show", "--property=LoadState,ActiveState,ControlPID,MainPID") and args[-1] in units:
                return SimpleNamespace(stdout="LoadState=loaded\nActiveState=failed\nControlPID=0\nMainPID=0\n")
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(shared, "systemctl", systemctl), patch.object(removal, "stop_unit", self.stop_pulse_unit):
            with patch.object(removal, "verify_wp_state", side_effect=shared.OperationError("state check failed")):
                with self.assertRaisesRegex(shared.OperationError, "state check failed"):
                    self.run_uninstall()
            state = shared.read_state(self.state_path)
            self.assertEqual(state["preexisting_pulse_failures"], list(units))
            self.assertFalse(state["pulse_socket_active"] or state["pulse_active"])
            self.run_uninstall()

        self.assertFalse(any(call in self.system_calls for unit in units
                             for call in (("start", unit), ("stop", unit))))
        self.assertFalse(self.state_path.exists())

    def test_uninstall_rejects_a_new_pulse_failure_after_restoring_the_socket(self):
        self.pulse_socket_active = True
        listener_restored = False

        def systemctl(*args, **kwargs):
            nonlocal listener_restored
            if args == ("start", removal.PIPEWIRE_PULSE_SOCKET):
                listener_restored = True
            if listener_restored and args == (
                    "show", "--property=LoadState,ActiveState,ControlPID,MainPID", removal.PIPEWIRE_PULSE):
                return SimpleNamespace(stdout="LoadState=loaded\nActiveState=failed\nControlPID=0\nMainPID=0\n")
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(shared, "systemctl", systemctl), patch.object(removal, "stop_unit", self.stop_pulse_unit):
            with self.assertRaisesRegex(shared.OperationError, "Could not verify native audio service pipewire-pulse"):
                self.run_uninstall()
        state = shared.read_state(self.state_path)
        self.assertEqual(state["preexisting_pulse_failures"], [])
        self.assertFalse(state["pulse_active"] or state["audio_reloaded"])
        self.assertTrue(self.installed.exists())

    def test_connected_microphone_restores_previous_mute_only_for_that_node(self):
        state = shared.make_state(False)
        state["mutes"]["source"] = {"name": "usb-mic", "file": None, "key": None,
                                    "before": True, "applied": False}
        nodes = self.native_audio_graph() + [
            {"id": 12, "info": {"props": {"node.name": "other-mic", "media.class": "Audio/Source"}}},
            {"id": 27, "info": {"props": {"node.name": "usb-mic", "media.class": "Audio/Source"}}},
        ]
        with patch.object(shared, "graph", return_value=nodes), \
                patch.object(removal, "mute_value", side_effect=[False, True]), \
                patch.object(shared, "wait_for_graph", self.check_graph), \
                patch.object(shared, "run") as run:
            removal.restore_audio(state)
        run.assert_called_once_with("wpctl", "set-mute", "27", "1")

    def fake_release(self, path, version):
        repo = Path(__file__).resolve().parents[1]
        shutil.copytree(repo / "contrib", path / "contrib")
        for name in ("apply_release.py", "uninstall.py", shared.SHARED_MODULE):
            shutil.copyfile(repo / name, path / name)
        self.write(path / shared.APP, version)
        for plugin in shared.DENOISE_PLUGINS:
            self.write(path / plugin, version)
        self.write(path / "vendor/frame-updater/frame-update.sh", version)
        return path / "apply_release.py"

    def install_package(self, entry, *args, read_graph=None):
        with patch.object(sys, "platform", "linux"), \
                patch.object(sys, "argv", [str(entry), *args]), \
                patch.object(installer, "__file__", str(entry)), \
                patch.object(installer, "check_requirements"), \
                patch.object(Path, "home", return_value=self.home), \
                patch.dict(os.environ, {"XDG_CACHE_HOME": str(self.paths["cache"])}), \
                patch.object(shared, "graph", return_value=self.install_graph, side_effect=read_graph):
            return installer.main()

    def record_flat_fork_install(self):
        shared.write_state(self.state_path, shared.make_state(legacy=True))

    def test_upstream_install_blocks_manual_install_and_panel_update(self):
        self.installed.unlink()
        entries = (self.fake_release(self.home / "new", "new version"),
                   self.fake_release(self.cache.parent / "update/2/files", "new version"))
        old_binary = self.binary.read_bytes()
        old_policy = self.dropin.read_bytes()
        for entry in entries:
            with self.subTest(entry=entry), \
                    self.assertRaisesRegex(shared.OperationError, "upstream edition.*--uninstall"):
                self.install_package(entry)
        self.assertEqual(self.binary.read_bytes(), old_binary)
        self.assertEqual(self.dropin.read_bytes(), old_policy)
        self.assertFalse(self.state_path.parent.exists())
        self.assertEqual(self.system_calls, [])

    def test_upstream_tracker_in_default_xdg_config_blocks_install_after_xdg_changes(self):
        self.binary.unlink()
        self.installed.unlink()
        self.denoise.unlink()
        entry = self.fake_release(self.home / "new", "new version")
        with patch.dict(os.environ, {"XDG_CONFIG_HOME": str(self.home / "alternate config")}), \
                self.assertRaisesRegex(shared.OperationError, "90-frame-mic.conf"):
            self.install_package(entry)
        self.assertFalse(self.state_path.parent.exists())
        self.assertEqual(self.system_calls, [])

    def test_upstream_binary_replacing_fork_binary_blocks_install(self):
        self.record_flat_fork_install()
        entry = self.fake_release(self.home / "new", "fork version")
        self.assertEqual(self.install_package(entry), 0)
        self.binary.unlink()
        self.write(self.binary, "upstream version")
        self.system_calls.clear()

        with self.assertRaisesRegex(shared.OperationError, "upstream edition.*--uninstall"):
            self.install_package(entry)
        self.assertEqual(self.binary.read_text(), "upstream version")
        self.assertEqual(self.system_calls, [])

    def test_panel_update_preserves_disabled_autostart_and_snapshots_flat_install(self):
        self.record_flat_fork_install()
        entry = self.fake_release(self.cache.parent / "update/2/files", "new version")
        old_app = self.binary.read_bytes()
        historical_args = self.write(self.config.parent / "install-args", "--autostart\n")

        self.assertEqual(self.install_package(entry, "--autostart"), 0)

        self.assertNotIn(("enable", shared.PANEL), self.system_calls)
        self.assertIn(("is-enabled", shared.PANEL), self.system_calls)
        self.assertFalse(historical_args.exists())
        store = self.state_path.parent / "installations"
        self.assertEqual((store / "previous" / shared.APP).read_bytes(), old_app)
        self.assertEqual(self.binary.read_text(), "new version")
        self.assertEqual(self.dropin.read_text(), shared.NATIVE_POLICY)
        self.run_uninstall()
        self.assertFalse(store.exists())
        self.assertFalse(os.path.lexists(self.binary))

    def test_fresh_install_backs_up_audio_after_default_metadata_is_ready(self):
        for path in (self.binary, self.installed, self.denoise, self.dropin):
            path.unlink()
        entry = self.fake_release(self.home / "new", "new version")
        icon = self.write(entry.parent / "assets/app-icon.png", "release icon")
        self.write(entry.parent / shared.RELEASE_MANIFEST,
                   f"install.sh\nuninstall.py\n{shared.APP}\nassets/app-icon.png\n")
        defaults = [{"props": {"metadata.name": "default"}}]

        def wait_for_defaults(predicate, _description):
            self.assertFalse(predicate([]))
            self.assertTrue(predicate(defaults))
            return defaults

        with patch.object(shared, "wait_for_graph", side_effect=wait_for_defaults):
            self.assertEqual(self.install_package(entry), 0)
        state = shared.read_state(self.state_path)
        self.assertFalse(state["legacy"])
        self.assertEqual(state["releases"], [str(entry.parent)])
        self.assertIn(icon, shared.release_files(entry.parent))
        marker = self.state_path.parent / "installations/current" / installer.FIRST_INSTALL_BOOT
        self.assertFalse(marker.exists())

    def test_first_install_restart_marker_follows_the_active_release(self):
        for path in (self.binary, self.installed, self.denoise, self.dropin):
            path.unlink()
        boot_id = self.write(self.home / "boot_id", "install-boot\n")
        entry = self.fake_release(self.home / "first", "first version")
        update = self.fake_release(self.home / "update", "new version")
        marker = self.state_path.parent / "installations/current" / installer.FIRST_INSTALL_BOOT

        with patch.object(installer, "BOOT_ID", boot_id), \
                patch.object(installer, "stage_tracker", return_value=f"{shared.TRACKER_FEATURE}\n"):
            self.assertEqual(self.install_package(entry), 0)
            self.assertEqual(marker.read_text(), f"install-boot\n{self.dropin}")
            self.assertEqual(self.install_package(update), 0)
            self.assertEqual(marker.read_text(), f"install-boot\n{self.dropin}")
            boot_id.write_text("later-boot\n")
            self.assertEqual(self.install_package(update), 0)
            self.assertFalse(marker.exists())

    def test_panel_update_restart_marker_follows_successful_activations_in_the_current_boot(self):
        self.record_flat_fork_install()
        boot = self.write(self.home / "boot_id", "update-boot\n")
        update = self.fake_release(self.cache.parent / "update/2/files", "panel update")
        manual = self.fake_release(self.home / "manual", "manual install")
        marker = self.state_path.parent / "installations/current" / installer.PANEL_UPDATE_BOOT
        publish = shared.atomic_write

        def fail_launcher_write(path, *args, **kwargs):
            if path == self.paths["data"] / f"applications/{shared.APP}.desktop":
                raise OSError("launcher write failed")
            publish(path, *args, **kwargs)

        with patch.object(installer, "BOOT_ID", boot):
            self.assertEqual(self.install_package(manual), 0)
            self.assertFalse(marker.exists())
            with patch.object(shared, "atomic_write", fail_launcher_write), self.assertRaisesRegex(
                    OSError, "launcher write failed"):
                self.install_package(update)
            self.assertFalse(marker.exists())

            self.assertEqual(self.install_package(update), 0)
            self.assertEqual(marker.read_text(), "update-boot\n")
            self.assertEqual(self.install_package(manual), 0)
            self.assertEqual(marker.read_text(), "update-boot\n")

            boot.write_text("next-boot\n")
            self.assertEqual(self.install_package(manual), 0)
            self.assertFalse(marker.exists())

    def test_panel_update_keeps_the_live_filter_through_activation_and_rollback(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        update = self.fake_release(self.cache.parent / "update/2/files", "panel update")
        self.assertEqual(self.install_package(old), 0)
        boot = self.write(self.home / "boot_id", "update-boot\n")
        current = self.state_path.parent / "installations/current"
        launcher = self.paths["data"] / f"applications/{shared.APP}.desktop"
        atomic_write = shared.atomic_write
        self.filter_active = True
        self.system_calls.clear()

        def fail_launcher(path, *args, **kwargs):
            if path == launcher:
                raise OSError("launcher write failed")
            atomic_write(path, *args, **kwargs)

        with patch.object(installer, "BOOT_ID", boot), \
                patch.object(installer, "stage_tracker", return_value=f"{shared.TRACKER_FEATURE}\n"):
            with patch.object(shared, "atomic_write", fail_launcher), self.assertRaisesRegex(
                    OSError, "launcher write failed"):
                self.install_package(update)
            self.assertEqual(self.binary.read_text(), "old version")
            self.assertFalse((current / installer.PANEL_UPDATE_BOOT).exists())
            self.assertEqual(self.install_package(update), 0)

        self.assertEqual(self.binary.read_text(), "panel update")
        self.assertEqual((current / installer.PANEL_UPDATE_BOOT).read_text(), "update-boot\n")
        self.assertTrue(self.filter_active)
        for action in ("start", "stop", "restart"):
            self.assertNotIn((action, shared.FILTER), self.system_calls)

    def test_install_replaces_legacy_launcher_symlink_with_a_file(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        new = self.fake_release(self.home / "new", "new version")
        self.assertEqual(self.install_package(old), 0)
        destinations = shared.release_destinations(self.home, self.paths)
        desktop = f"{shared.APP}.desktop"
        launcher = destinations[desktop]
        current = self.state_path.parent / "installations/current"
        old_launcher = self.write(current / desktop, "[Desktop Entry]\nIcon=frame-mic-tuner\n")
        launcher.unlink()
        launcher.symlink_to(old_launcher)
        old_bytes = launcher.read_bytes()
        atomic_write = shared.atomic_write

        def fail_after_publishing(path, *args, **kwargs):
            atomic_write(path, *args, **kwargs)
            if path == launcher:
                raise OSError("launcher write failed")

        with patch.object(shared, "atomic_write", fail_after_publishing), self.assertRaisesRegex(
                OSError, "launcher write failed"):
            self.install_package(new)

        self.assertEqual(launcher.readlink(), old_launcher)
        self.assertEqual(launcher.read_bytes(), old_bytes)
        self.assertEqual(self.binary.read_text(), "old version")
        self.assertEqual(self.install_package(new), 0)
        self.assertTrue(launcher.is_file())
        self.assertFalse(launcher.is_symlink())
        entries = launcher.read_text().splitlines()
        icon = destinations[f"{shared.APP}-256.png"]
        self.assertIn(f"Icon={icon}", entries)
        self.assertIn(f"Exec={self.binary}", entries)
        self.assertTrue(icon.read_bytes().startswith(b"\x89PNG\r\n\x1a\n"))
        self.run_uninstall()
        self.assertFalse(shared.present(launcher))
        self.assertFalse(shared.present(icon))

    def test_playback_state_policy_is_installed_with_native_tracker_and_uninstalled(self):
        self.record_flat_fork_install()
        entry = self.fake_release(self.home / "new", "new version")
        fragment = shared.wp_playback_dropin(self.paths["config"])
        template = entry.parent / "contrib/wireplumber" / shared.PLAYBACK_POLICY
        with patch.object(installer, "stage_tracker", return_value=shared.NATIVE_POLICY):
            self.assertEqual(self.install_package(entry), 0)

        self.assertEqual(fragment.read_bytes(), template.read_bytes())
        self.assertEqual(self.dropin.read_text(), shared.NATIVE_POLICY)
        self.run_uninstall()
        self.assertFalse(shared.present(fragment))

    def test_fresh_install_enable_failure_removes_published_links(self):
        for path in (self.binary, self.installed, self.denoise, self.dropin):
            path.unlink()
        entry = self.fake_release(self.home / "new", "new version")
        destinations = shared.release_destinations(self.home, self.paths)
        store = self.state_path.parent / "installations"

        def fail_enable(*args, **kwargs):
            if args == ("enable", shared.FILTER):
                raise shared.OperationError("filter enable failed")
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(shared, "systemctl", fail_enable), self.assertRaisesRegex(
                shared.OperationError, "filter enable failed"):
            self.install_package(entry)

        self.assertFalse(any(shared.present(path) for path in destinations.values()))
        self.assertFalse(shared.present(store / "current"))
        self.assertFalse(shared.present(store / "previous"))
        self.assertFalse(shared.present(store / "pending-activation.json"))
        self.assertEqual(self.install_package(entry), 0)
        self.assertEqual(self.binary.read_text(), "new version")

    def test_uninstall_after_interrupted_first_install_clears_the_activation_journal(self):
        for path in (self.binary, self.installed, self.denoise, self.dropin):
            path.unlink()
        entry = self.fake_release(self.home / "new", "new version")
        store = self.state_path.parent / "installations"

        def exit_during_enable(*args, **kwargs):
            if args == ("enable", shared.FILTER):
                raise SystemExit(99)
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(shared, "systemctl", exit_during_enable), self.assertRaises(SystemExit):
            self.install_package(entry)
        self.assertTrue((store / "pending-activation.json").is_file())
        self.assertTrue(shared.present(self.binary))

        self.pulse_active = self.pulse_socket_active = True
        with patch.object(removal, "stop_unit", self.stop_pulse_unit):
            self.run_uninstall()
        self.assertFalse(any(shared.present(path) for path in
                             shared.release_destinations(self.home, self.paths).values()))
        self.assertFalse(self.state_path.parent.exists())
        self.assertTrue(self.pipewire_active and self.wireplumber_active)
        self.assertTrue(self.pulse_socket_active and self.pulse_active)

    def test_install_failure_before_commit_keeps_every_live_file_on_the_old_version(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        new = self.fake_release(self.home / "new", "new version")
        self.assertEqual(self.install_package(old, "--autostart"), 0)
        self.assertIn(("enable", shared.PANEL), self.system_calls)
        paths = shared.release_destinations(self.home, self.paths)
        old_bytes = {name: path.read_bytes() for name, path in paths.items()}
        current = self.state_path.parent / "installations/current"
        old_target = current.readlink()
        unit_dir = self.paths["config"] / "systemd/user"
        unit = unit_dir / shared.FILTER
        guard = self.write(self.paths["config"] / shared.TRACKER_GUARD, "old guard\n")
        old_unit = unit.read_bytes()
        self.write(new.parent / "contrib/denoise" / shared.FILTER, "new filter unit\n")
        point_to = installer.point_to

        def interrupt_commit(path, target):
            if path == current:
                raise KeyboardInterrupt
            point_to(path, target)

        def stage_tracker(*_args):
            self.write(guard, "new guard\n")
            return shared.NATIVE_POLICY

        with patch.object(installer, "point_to", interrupt_commit), \
                patch.object(installer, "stage_tracker", stage_tracker), self.assertRaises(KeyboardInterrupt):
            self.install_package(new)

        self.assertEqual(current.readlink(), old_target)
        self.assertEqual({name: path.read_bytes() for name, path in paths.items()}, old_bytes)
        self.assertEqual(unit.read_bytes(), old_unit)
        self.assertEqual(guard.read_text(), "old guard\n")
        self.assertEqual(self.install_package(new), 0)
        self.assertEqual(self.binary.read_text(), "new version")
        self.assertEqual((self.denoise.parent / "frame-update.sh").read_text(), "new version")
        compat = (self.denoise.parent / shared.FILTER_COMPAT_CONFIG).read_text()
        for plugin, (_, node) in shared.DENOISE_PLUGINS.items():
            self.assertEqual((self.home / ".local/lib" / shared.APP / plugin).read_text(), "new version")
            self.assertIn(node, self.denoise.read_text())
            self.assertEqual(node in compat, plugin == "frame-mic-denoise.so")
        self.assertEqual(len(list(current.parent.glob("release-*"))), 2)

    def test_enable_failure_restores_units_and_partially_written_enablement_links(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        new = self.fake_release(self.home / "new", "new version")
        self.assertEqual(self.install_package(old), 0)
        units = self.paths["config"] / "systemd/user"
        panel = units / shared.PANEL
        old_unit = panel.read_bytes()
        self.write(new.parent / "contrib" / shared.PANEL, "new panel unit\n")
        manager_config = self.home / "manager config"
        manager_units = manager_config / "systemd/user"
        panel_link = manager_units / "steamvr.service.wants" / shared.PANEL
        filter_link = manager_units / "pipewire.service.wants" / shared.FILTER
        old_target = ".././" + shared.FILTER
        filter_link.parent.mkdir(parents=True)
        filter_link.symlink_to(old_target)
        legacy_link = manager_units / shared.LEGACY_FILTER_WANTS
        legacy_link.parent.mkdir(parents=True)
        legacy_link.symlink_to(units / shared.FILTER)
        manager_env = SimpleNamespace(stdout=f"XDG_CONFIG_HOME={shlex.quote(str(manager_config))}\n")

        def enable_failure(*args, **kwargs):
            if args == ("show-environment",):
                return manager_env
            if args == ("enable", shared.FILTER):
                self.assertFalse(shared.present(legacy_link))
                filter_link.unlink()
                filter_link.symlink_to(units / shared.FILTER)
            if args == ("enable", shared.PANEL):
                panel_link.symlink_to(panel)
                raise shared.OperationError("autostart failed after writing a link")
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(shared, "systemctl", enable_failure), \
                self.assertRaisesRegex(shared.OperationError, "autostart failed"):
            self.install_package(new, "--autostart")
        self.assertEqual(self.binary.read_text(), "old version")
        self.assertEqual(panel.read_bytes(), old_unit)
        self.assertEqual(os.readlink(filter_link), old_target)
        self.assertEqual(legacy_link.readlink(), units / shared.FILTER)
        self.assertFalse(shared.present(panel_link))

        def show_manager_env(*args, **kwargs):
            if args == ("show-environment",):
                return manager_env
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(shared, "systemctl", show_manager_env):
            self.assertEqual(self.install_package(new), 0)
        self.assertFalse(shared.present(legacy_link))

    def test_upgrade_rejects_a_loaded_filter_override_ordered_before_steamvr(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        new = self.fake_release(self.home / "new", "new version")
        self.assertEqual(self.install_package(old), 0)
        store = self.state_path.parent / "installations"
        old_target = (store / "current").readlink()
        query = ("show", "--property=Before", "--value", shared.FILTER)

        def systemctl(*args, **kwargs):
            if args == query:
                return SimpleNamespace(stdout="shutdown.target steamvr.service\n")
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(shared, "systemctl", systemctl), \
                self.assertRaisesRegex(shared.OperationError, "is still ordered before SteamVR"):
            self.install_package(new)
        self.assertEqual((store / "current").readlink(), old_target)
        self.assertEqual(self.binary.read_text(), "old version")
        self.assertFalse((store / "pending-activation.json").exists())

    def test_update_retries_a_temporary_tracker_graph_failure(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        new = self.fake_release(self.home / "new", "new version")
        self.assertEqual(self.install_package(old), 0)
        self.filter_active = True
        self.system_calls.clear()
        graph = [
            {"type": "PipeWire:Interface:Client", "info": {"props": {shared.TRACKER_READY: True}}},
            self.filter_node("frame_mic_denoise_capture"), self.filter_node("frame_mic_denoise_source"),
        ]
        with patch.object(installer, "stage_tracker", return_value="custom.frame-mic-tracker\n"), \
                patch.object(shared, "wait_for_graph", self.check_graph):
            self.assertEqual(self.install_package(new, read_graph=[shared.OperationError("pw-dump timed out"),
                                                                   graph, graph]), 0)
        self.assertEqual(self.binary.read_text(), "new version")
        self.assertIn(("restart", shared.FILTER), self.system_calls)
        self.assertNotIn(("stop", shared.FILTER), self.system_calls)
        self.assertTrue(self.filter_active)

    def test_update_keeps_running_filter_if_tracker_graph_stays_unreadable(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        new = self.fake_release(self.home / "new", "new version")
        self.assertEqual(self.install_package(old), 0)
        self.filter_active = True
        self.system_calls.clear()
        store = self.state_path.parent / "installations"
        old_release = (store / "current").readlink()

        with patch.object(installer, "stage_tracker", return_value="custom.frame-mic-tracker\n"), \
                patch.object(shared, "wait_for_graph", self.check_graph), \
                self.assertRaisesRegex(shared.OperationError, "pw-dump timed out"):
            self.install_package(new, read_graph=shared.OperationError("pw-dump timed out"))
        self.assertEqual((store / "current").readlink(), old_release)
        self.assertEqual(self.binary.read_text(), "old version")
        self.assertTrue(self.filter_active)
        self.assertNotIn(("stop", shared.FILTER), self.system_calls)
        self.assertNotIn(("restart", shared.FILTER), self.system_calls)
        self.assertFalse((store / "pending-activation.json").exists())

    def test_filter_failure_rolls_back_and_does_not_report_install_success(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        new = self.fake_release(self.home / "new", "new version")
        self.assertEqual(self.install_package(old), 0)
        tracker = {"type": "PipeWire:Interface:Client", "info": {"props": {shared.TRACKER_READY: True}}}
        current_store = self.state_path.parent / "installations"
        old_previous = (current_store / "previous").readlink()
        for failure in ("enable", "not-enabled", "restart", "missing-source", "capture-error"):
            with self.subTest(failure=failure):
                capture = self.filter_node("frame_mic_denoise_capture", "error" if failure == "capture-error" else "idle")
                self.install_graph = [tracker, capture]
                if failure != "missing-source":
                    self.install_graph.append(self.filter_node("frame_mic_denoise_source"))
                self.filter_active = True
                restarts = []

                def filter_failure(*args, **kwargs):
                    if args == ("enable", shared.FILTER) and failure == "enable":
                        raise shared.OperationError("filter enable failed")
                    if args == ("is-enabled", shared.FILTER) and failure == "not-enabled":
                        return SimpleNamespace(stdout="static\n")
                    if args == ("restart", shared.FILTER):
                        self.assertGreater(kwargs.get("timeout", 15), 20)
                        restarts.append(self.binary.read_text())
                        if restarts[-1] == "new version" and failure == "restart":
                            raise shared.OperationError("filter restart failed")
                    return self.fake_systemctl(*args, **kwargs)

                with patch.object(shared, "systemctl", filter_failure), patch.object(shared, "log") as log, \
                        patch.object(shared, "wait_for_graph", self.check_graph):
                    with self.assertRaises(shared.OperationError):
                        self.install_package(new)
                    messages = [call.args[0] for call in log.call_args_list]
                    self.assertFalse(any(message.startswith("Installed ") for message in messages))
                    self.assertNotIn("INSTALLATION COMPLETE - HEADSET RESTART REQUIRED", messages)
                self.assertEqual(restarts, [] if failure in ("enable", "not-enabled")
                                 else ["new version", "old version"])
                self.assertEqual(self.binary.read_text(), "old version")
                self.assertEqual((current_store / "previous").readlink(), old_previous)
                self.assertTrue(self.filter_active)
                self.assertFalse((current_store / "pending-activation.json").exists())

    def test_next_install_recovers_activation_after_abrupt_exit(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        new = self.fake_release(self.home / "new", "new version")
        self.assertEqual(self.install_package(old), 0)
        unit = self.paths["config"] / "systemd/user" / shared.FILTER
        old_unit = unit.read_bytes()
        self.write(new.parent / "contrib/denoise" / shared.FILTER, "new filter unit\n")
        store = self.state_path.parent / "installations"

        def abrupt_exit(*args, **kwargs):
            if args == ("stop", shared.FILTER) and self.binary.read_text() == "new version":
                raise SystemExit(99)
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(shared, "systemctl", abrupt_exit), self.assertRaises(SystemExit):
            self.install_package(new)
        self.assertTrue((store / "pending-activation.json").is_file())

        state = shared.read_state(self.state_path)
        state["uninstalling"] = True
        shared.write_state(self.state_path, state)
        with patch.object(installer, "restore_activation") as restore, \
                self.assertRaisesRegex(shared.OperationError, "Uninstall recovery is pending"):
            self.install_package(new)
        restore.assert_not_called()
        state["uninstalling"] = False
        shared.write_state(self.state_path, state)

        (new.parent / "frame-mic-denoise.so").unlink()
        with self.assertRaises(FileNotFoundError):
            self.install_package(new)
        self.assertEqual(self.binary.read_text(), "old version")
        self.assertEqual(unit.read_bytes(), old_unit)
        self.assertFalse((store / "pending-activation.json").exists())

    def test_interrupted_update_with_new_xdg_paths_keeps_old_installation_usable(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        new = self.fake_release(self.home / "new", "new version")
        self.assertEqual(self.install_package(old), 0)
        installed_paths = shared.release_destinations(self.home, self.paths)
        old_bytes = {name: path.read_bytes() for name, path in installed_paths.items()}
        env = {"XDG_CONFIG_HOME": str(self.home / "new-config"), "XDG_DATA_HOME": str(self.home / "new-data")}
        point_to = installer.point_to
        interrupted = False

        def interrupt_commit(path, target):
            nonlocal interrupted
            if not interrupted and path.name == "current" and (path.parent / "previous").readlink() == path.readlink():
                interrupted = True
                raise KeyboardInterrupt
            point_to(path, target)

        with patch.dict(os.environ, env):
            with patch.object(installer, "point_to", interrupt_commit), self.assertRaises(KeyboardInterrupt):
                self.install_package(new)
            self.assertTrue(all(path.is_file() for path in installed_paths.values()))
            self.assertEqual({name: path.read_bytes() for name, path in installed_paths.items()}, old_bytes)

            new_paths = shared.release_destinations(self.home, shared.locations(os.environ, self.home))
            self.assertFalse(any(shared.present(path) for path in set(new_paths.values()) - set(installed_paths.values())))
            self.assertEqual(self.install_package(new), 0)
            self.assertEqual(new_paths["frame-update.sh"].read_text(), "new version")
        self.run_uninstall()
        self.assertTrue(all(not shared.present(path) for path in new_paths.values()))

    def test_installed_uninstall_helper_can_import_from_current_and_previous_release(self):
        self.record_flat_fork_install()
        old = self.fake_release(self.home / "old", "old version")
        new = self.fake_release(self.home / "new", "new version")
        self.assertEqual(self.install_package(old), 0)
        # The WirePlumber guard may have unlinked the policy before the next update.
        # This forces a new rollback snapshot from the current installation.
        self.dropin.unlink()
        self.assertEqual(self.install_package(new), 0)

        store = self.state_path.parent / "installations"
        previous = store / "previous" / self.installed.name
        env = {key: value for key, value in os.environ.items() if key != "PYTHONPATH"}
        for entry in (self.installed, previous):
            help_result = subprocess.run([sys.executable, entry, "--help"], cwd=self.home, env=env,
                                         capture_output=True, text=True, check=True)
            self.assertIn("Remove Frame Mic Tuner", help_result.stdout)
            self.assertFalse((entry.resolve().parent / "__pycache__").exists())
        self.assertFalse((self.installed.parent / shared.SHARED_MODULE).exists())

    def test_interrupted_flat_install_migration_preserves_old_bytes(self):
        self.record_flat_fork_install()
        entry = self.fake_release(self.home / "new", "new version")
        paths = shared.release_destinations(self.home, self.paths)
        old_paths = {name: path for name, path in paths.items() if name != shared.PLAYBACK_POLICY}
        for name, path in old_paths.items():
            if path != self.dropin:
                self.write(path, f"old {name}")
        self.binary.write_bytes(b"\x7fELF\xff")
        self.binary.chmod(0o751)
        old_bytes = {name: path.read_bytes() for name, path in old_paths.items()}
        point_to = installer.point_to

        def interrupt_migration(path, target):
            if path == self.installed:
                raise KeyboardInterrupt
            point_to(path, target)

        with patch.object(installer, "point_to", interrupt_migration), self.assertRaises(KeyboardInterrupt):
            self.install_package(entry)

        self.assertFalse(self.binary.is_symlink())
        self.assertFalse(self.installed.is_symlink())
        self.assertEqual({name: path.read_bytes() for name, path in old_paths.items()}, old_bytes)
        self.assertFalse(shared.present(paths[shared.PLAYBACK_POLICY]))
        self.assertEqual(self.binary.stat().st_mode & 0o777, 0o751)
        self.assertEqual(self.install_package(entry), 0)
        self.assertEqual(self.binary.read_text(), "new version")

    def test_late_panel_update_cannot_reinstall_a_removed_application(self):
        for path in (self.binary, self.installed, self.denoise, self.dropin):
            path.unlink()
        entry = self.fake_release(self.cache.parent / "update/2/files", "new version")
        with self.assertRaisesRegex(shared.OperationError, "removed before the update"):
            self.install_package(entry)
        self.assertFalse(self.binary.exists())
        self.assertFalse(self.state_path.exists())

    def test_uninstall_waits_for_install_lock_before_stopping_services(self):
        lock = shared.operation_lock
        with lock(self.home), patch.object(shared, "operation_lock", side_effect=lambda home, **_: lock(home)):
            with self.assertRaisesRegex(shared.OperationError, "Another install"):
                self.run_uninstall()
        self.assertFalse(any(call[0] == "stop" for call in self.system_calls))

    def native_audio_graph(self):
        return [
            {"props": {"metadata.name": "default"}, "metadata": [
                {"subject": 0, "key": "default.audio.sink", "value": {"name": "speakers"}},
                {"subject": 0, "key": "default.audio.source", "value": '{"name": "microphone"}'},
            ]},
            {"props": {"metadata.name": "sm-settings"}, "metadata": []},
            {"props": {"metadata.name": "persistent-sm-settings"}, "metadata": []},
            {"id": 10, "info": {"props": {"node.name": "microphone", "media.class": "Audio/Source"}}},
            {"id": 11, "info": {"props": {"node.name": "speakers", "media.class": "Audio/Sink"}}},
        ]

    def check_graph(self, predicate, description, **_kwargs):
        objects = shared.graph()
        if not predicate(objects):
            raise shared.OperationError(f"Could not verify {description}")
        return objects

    def test_native_audio_check_requires_live_defaults_and_rejects_own_settings_and_filters(self):
        objects = self.native_audio_graph()
        self.assertFalse(removal.native_audio(objects[:3]))
        self.assertFalse(removal.native_audio(objects[:-1]))
        self.assertTrue(removal.native_audio(objects))
        mic_props = objects[3]["info"]["props"]
        mic_props["media.class"] = "Audio/Sink"
        self.assertFalse(removal.native_audio(objects))
        mic_props["media.class"] = "Audio/Source/Virtual"
        self.assertTrue(removal.native_audio(objects))
        for metadata in objects[1:3]:
            with self.subTest(metadata=metadata["props"]["metadata.name"]):
                metadata["metadata"].append({"subject": 0, "key": shared.NOISE_MODE_KEY, "value": 5})
                self.assertFalse(removal.native_audio(objects))
                metadata["metadata"].clear()
        tracker = {"type": "PipeWire:Interface:Client", "info": {"props": {shared.TRACKER_READY: "true"}}}
        self.assertFalse(removal.native_audio([*objects, tracker]))
        objects.append({"info": {"props": {"node.name": "frame_mic_denoise_source"}}})
        self.assertFalse(removal.native_audio(objects))

    def test_tracker_startup_fallback_accepts_saved_settings_when_native_audio_is_live(self):
        objects = self.native_audio_graph()
        saved_setting = {"subject": 0, "key": shared.NOISE_MODE_KEY, "value": 5}
        objects[2]["metadata"].append(saved_setting)
        with patch.object(sys, "argv", [str(self.script), "--tracker-native"]), \
                patch.object(shared, "user_paths", return_value=(self.home, self.paths, self.state_path)), \
                patch.object(shared, "graph", return_value=objects):
            self.assertEqual(removal.main(), 0)
            self.assertFalse(removal.native_audio(objects))
            objects[1]["metadata"].append(saved_setting)
            self.assertEqual(removal.main(), 0)

    def test_filter_start_retries_graph_read_and_skips_native_tracker(self):
        tracker = {"type": "PipeWire:Interface:Client", "info": {"props": {shared.TRACKER_READY: True}}}
        with patch.object(sys, "argv", [str(self.script), "--tracker-active"]), \
                patch.object(shared, "user_paths", return_value=(self.home, self.paths, self.state_path)), \
                patch.object(shared, "wait_for_graph", self.wait_for_graph), \
                patch.object(shared.time, "sleep"), \
                patch.object(shared, "graph", side_effect=[shared.OperationError("timeout"), [tracker], []]) as graph:
            self.assertEqual(removal.main(), 0)
            self.assertEqual(graph.call_count, 2)
            self.assertEqual(removal.main(), 1)
            self.assertEqual(graph.call_count, 3)

        with patch.object(sys, "argv", [str(self.script), "--tracker-active"]), \
                patch.object(shared, "user_paths", return_value=(self.home, self.paths, self.state_path)), \
                patch.object(shared, "wait_for_graph", side_effect=shared.OperationError("timeout")):
            self.assertEqual(removal.main(), 255)

    def test_manager_connection_is_scoped_to_app_and_removed_with_service(self):
        self.record_flat_fork_install()
        entry = self.fake_release(self.home / "upgrade", "manager support")
        self.assertEqual(self.install_package(entry), 0)
        unit = self.paths["config"] / "systemd/user" / shared.FILTER
        remote = "[pipewire-0-manager,pipewire-0]"
        self.assertIn(f'Environment="PIPEWIRE_REMOTE={remote}"', unit.read_text())
        for line in ("Slice=session.slice", "CPUWeight=150", "MemoryLow=32M", "ManagedOOMPreference=avoid",
                     "Restart=on-failure", "RestartSec=1s", "RestartSteps=4", "RestartMaxDelaySec=15s"):
            self.assertIn(line, unit.read_text().splitlines())
        for config in (self.denoise, self.denoise.parent / shared.FILTER_COMPAT_CONFIG):
            self.assertIn("nice.level = -11 rt.prio = 87", config.read_text())
        with patch.dict(os.environ, {"PIPEWIRE_REMOTE": "pipewire-0"}), \
                patch.object(subprocess, "run", return_value=SimpleNamespace(returncode=0)) as run:
            for tool in ("pw-cli", "pw-dump", "pw-metadata", "pw-link", "wpctl"):
                shared.run(tool, "--help")
                self.assertEqual(run.call_args.kwargs["env"]["PIPEWIRE_REMOTE"], remote)
            shared.run("systemctl", "--user", "show-environment")
            self.assertEqual(run.call_args.kwargs["env"]["PIPEWIRE_REMOTE"], "pipewire-0")
            self.assertEqual(os.environ["PIPEWIRE_REMOTE"], "pipewire-0")
        with patch.object(shared, "wait_for_graph", self.check_graph), \
                patch.object(shared, "graph", return_value=self.native_audio_graph()):
            self.run_uninstall()
        for path in (unit, self.binary, self.dropin):
            self.assertFalse(shared.present(path), str(path))

    def test_filter_host_matches_the_running_tracker_capability(self):
        settings = {"props": {"metadata.name": "sm-settings"},
                    "metadata": [{"subject": 0, "key": shared.NOISE_MODE_KEY, "value": 4}]}
        client = {"type": "PipeWire:Interface:Client", "info": {"props": {shared.TRACKER_READY: True}}}
        argv = [str(self.script), "--run-filters", str(self.denoise)]
        with patch.object(sys, "argv", argv), \
                patch.object(shared, "user_paths", return_value=(self.home, self.paths, self.state_path)), \
                patch.object(shared, "wait_for_graph", self.check_graph), \
                patch.object(shared, "graph", return_value=[settings, client]), \
                patch.dict(os.environ), \
                patch.object(os, "execv", side_effect=SystemExit) as execv:
            with self.assertRaises(SystemExit):
                removal.main()
            execv.assert_called_once_with("/usr/bin/pipewire", ["pipewire", "-c", str(self.denoise)])

            execv.reset_mock()
            client["info"]["props"]["frame-mic.capture-preflight"] = "true"
            with self.assertRaises(SystemExit):
                removal.main()
            execv.assert_called_once_with(self.binary, [str(self.binary), "--run-filter-host", str(self.denoise)])

    def test_cold_boot_restarts_native_audio_once_after_both_graph_clients_fail(self):
        runtime = self.paths["runtime"] / f"{shared.APP}-wireplumber"
        runtime.mkdir(parents=True)
        invocation = "a" * 32
        policy = (f'provides = "{shared.TRACKER_FEATURE}.{"b" * 32}",\n'
                  '"steamos.microphone-tracker" = "disabled"\n')
        installed = self.write(self.home / "versioned-policy.conf", policy)
        self.dropin.unlink()
        self.dropin.symlink_to(installed)
        removal.remember_tracker_start(self.dropin, runtime, invocation)
        properties = (f"Id=wireplumber.service\nActiveState=active\nInvocationID={invocation}\nMainPID=123\n\n"
                      "Id=steamvr.service\nActiveState=failed\nActiveEnterTimestampMonotonic=0\n")
        query = ("show", "--property=Id,ActiveState,ActiveEnterTimestampMonotonic,InvocationID,MainPID",
                 shared.WIREPLUMBER, "steamvr.service")
        restart = ("restart", "--no-block", removal.PIPEWIRE, shared.WIREPLUMBER)
        original_read_bytes = Path.read_bytes

        def process_environment(path):
            if path == Path("/proc/123/environ"):
                return os.fsencode(f"XDG_CONFIG_HOME={self.paths['config']}") + b"\0"
            return original_read_bytes(path)

        with patch.object(Path, "read_bytes", process_environment), \
                patch.object(shared, "systemctl", return_value=SimpleNamespace(stdout=properties)) as systemctl, \
                patch.object(shared, "wait_for_graph", side_effect=shared.OperationError("pw-dump timed out")), \
                patch.object(shared, "run", return_value=SimpleNamespace(stdout="ok")) as wpctl:
            with self.assertRaisesRegex(shared.OperationError, "pw-dump timed out"):
                removal.filters_boot_graph(self.home, self.paths)
            self.assertTrue(self.dropin.is_symlink())

            systemctl.return_value.stdout = properties.replace("Monotonic=0", "Monotonic=1000")
            wpctl.reset_mock()
            with self.assertRaisesRegex(shared.OperationError, "pw-dump timed out"):
                removal.filters_boot_graph(self.home, self.paths)
            wpctl.assert_not_called()

            systemctl.return_value.stdout = properties
            wpctl.side_effect = shared.OperationError("wpctl timed out")
            self.assertIsNone(removal.filters_boot_graph(self.home, self.paths))
            self.assertTrue(self.dropin.is_symlink())
            shadow = Path(json.loads((runtime / "native.env").read_text().removeprefix("XDG_CONFIG_HOME=")))
            self.assertFalse(shared.present(shared.wp_dropin(shadow)))
            self.assertEqual(installed.read_text(), policy)
            self.assertEqual((runtime / "native-pending").read_text(), f"audio {invocation}\n")
            self.assertEqual([call.args for call in systemctl.call_args_list if call.args != query], [restart])
            self.assertFalse(removal.guard_tracker(self.home, self.dropin, runtime))
            self.assertIsNone(removal.filters_boot_graph(self.home, self.paths))
            self.assertEqual([call.args for call in systemctl.call_args_list if call.args != query], [restart])
        # A new boot has a fresh runtime directory and can run the installed policy again.
        fresh_paths = {**self.paths, "runtime": self.home / "fresh-boot"}
        tracker = {"type": "PipeWire:Interface:Client", "info": {"props": {shared.TRACKER_READY: True}}}
        with patch.object(shared, "wait_for_graph", self.check_graph), \
                patch.object(shared, "graph", return_value=[tracker]):
            self.assertEqual(removal.filters_boot_graph(self.home, fresh_paths), [tracker])

    def test_startup_waits_for_capture_outcome(self):
        status = {"subject": 0, "key": "frame-mic.capture-status", "value": "pending"}
        epoch = {"subject": 0, "key": "frame-mic.capture-epoch", "value": "4/2/61,62"}
        metadata = {"props": {"metadata.name": "filters"}, "metadata": [status, epoch]}
        props = {"node.name": "frame-mic-tuner-capture-health", "frame-mic.capture-warm": True,
                 "frame-mic.capture-health": "flowing", "frame-mic.capture-epoch": "4/1/52,53"}
        probe = {"type": "PipeWire:Interface:Node", "info": {"state": "running", "props": props}}
        links = [{"type": "PipeWire:Interface:Link", "info": {"state": "active", "props": {"object.serial": serial}}}
                 for serial in (61, 62)]
        self.assertFalse(removal.capture_startup_settled([metadata, probe, *links]))
        for result in ("ready", "fallback", "bypass"):
            with self.subTest(result=result):
                status["value"] = result
                props["frame-mic.capture-epoch"] = "4/1/52,53"
                self.assertFalse(removal.capture_startup_settled([metadata, *links]))
                self.assertFalse(removal.capture_startup_settled([metadata, probe, *links]))
                props["frame-mic.capture-epoch"] = epoch["value"]
                self.assertFalse(removal.capture_startup_settled([metadata, probe, links[0]]))
                self.assertTrue(removal.capture_startup_settled([metadata, probe, *links]))
        status["value"] = "disabled"
        self.assertTrue(removal.capture_startup_settled([metadata]))
        metadata["metadata"].clear()
        self.assertFalse(removal.capture_startup_settled([metadata]))
        legacy_tracker = {"type": "PipeWire:Interface:Client", "info": {"props": {shared.TRACKER_READY: True}}}
        self.assertTrue(removal.capture_startup_settled([metadata, legacy_tracker]))
        metadata["metadata"].append(epoch)
        self.assertFalse(removal.capture_startup_settled([metadata, legacy_tracker]))

    def test_uninstall_removes_plugins_and_unit_without_persistent_settings_metadata(self):
        objects = [obj for obj in self.native_audio_graph()
                   if obj.get("props", {}).get("metadata.name") != "persistent-sm-settings"]
        self.assertIsNone(shared.metadata(objects, "persistent-sm-settings"))
        plugins = [self.write(self.home / ".local/lib" / shared.APP / name, "plugin")
                   for name in shared.DENOISE_PLUGINS]
        unit = self.write(self.paths["config"] / "systemd/user" / shared.FILTER, "filter unit")
        settings = self.write(self.paths["wp_state"] / "sm-settings",
                              f"[sm-settings]\n{shared.NOISE_MODE_KEY}=6\n")

        with patch.object(shared, "wait_for_graph", self.check_graph), \
                patch.object(shared, "graph", return_value=objects):
            self.run_uninstall()

        self.assertEqual(settings.read_text(), "[sm-settings]\n")
        for path in (*plugins, unit, self.installed, self.state_path):
            self.assertFalse(shared.present(path), str(path))
        self.assertNotIn(("start", removal.PIPEWIRE_PULSE), self.system_calls)

    def test_uninstall_retains_mute_recovery_until_native_devices_are_ready(self):
        state = shared.make_state(False)
        change = {"name": "microphone", "file": None, "key": None, "before": False, "applied": True}
        state["mutes"]["microphone"] = change
        objects = self.native_audio_graph()

        with patch.object(shared, "wait_for_graph", self.check_graph), patch.object(shared, "graph") as graph, \
                patch.object(shared, "run") as run, patch.object(removal, "mute_value") as mute:
            graph.return_value = objects[:3]
            for already_reloaded in (False, True):
                state["audio_reloaded"] = already_reloaded
                shared.write_state(self.state_path, state)
                with self.assertRaisesRegex(shared.OperationError, "Could not verify native SteamOS audio"):
                    self.run_uninstall()
                pending = shared.read_state(self.state_path)
                self.assertFalse(pending["audio_reloaded"])
                self.assertEqual(pending["mutes"]["microphone"], change)
                self.assertTrue(self.installed.is_file())
            mute.assert_not_called()

            self.system_calls.clear()
            graph.return_value = objects
            mute.side_effect = [True, False]
            self.run_uninstall()
            self.assertIn(("restart", removal.PIPEWIRE), self.system_calls)
            run.assert_called_once_with("wpctl", "set-mute", "10", "0")
        self.assertFalse(self.state_path.exists())

    def test_uninstall_retries_if_restoring_preferences_fails_after_audio_verification(self):
        state = shared.make_state(False)
        state.update(audio_reloaded=True, uninstalling=True, vad=[23.0, 500.0])
        shared.write_state(self.state_path, state)
        self.dropin.unlink()
        with patch.object(removal, "restore_audio", side_effect=shared.OperationError("PipeWire graph disappeared")):
            with self.assertRaisesRegex(shared.OperationError, "PipeWire graph disappeared"):
                self.run_uninstall()
        pending = shared.read_state(self.state_path)
        self.assertFalse(pending["audio_reloaded"])
        self.assertEqual(pending["vad"], [23.0, 500.0])
        self.assertNotIn(("restart", removal.PIPEWIRE), self.system_calls)
        self.assertTrue(self.installed.exists())

        with patch.object(removal, "restore_audio") as restore:
            self.run_uninstall()
        restore.assert_called_once()
        self.assertIn(("restart", removal.PIPEWIRE), self.system_calls)
        self.assertFalse(self.state_path.exists())

    def test_uninstall_requires_the_stock_filter_metadata_observed_before_install(self):
        stock = {"props": {"metadata.name": shared.STEAMOS_FILTERS}, "metadata": [
            {"subject": 0, "key": shared.FRAME_MIC, "value": {"ns": True, "aec": True}},
        ]}
        objects = self.native_audio_graph()
        shared.write_state(self.state_path, shared.make_state(False, [*objects, stock]))

        with patch.object(shared, "graph", return_value=objects), \
                patch.object(shared, "wait_for_graph", self.check_graph), patch.object(shared, "run") as registry:
            registry.return_value.stdout = 'Found "filters" metadata 50\nFound "steamos-filters-other" metadata 79\n'
            with self.assertRaisesRegex(shared.OperationError, "Could not verify native SteamOS audio"):
                self.run_uninstall()
            self.assertTrue(self.installed.exists())
            self.assertFalse(shared.read_state(self.state_path)["audio_reloaded"])

            registry.return_value.stdout = 'Found "filters" metadata 50\nFound "steamos-filters" metadata 78\n'
            self.run_uninstall()
            registry.assert_called_with("pw-metadata", "--list", timeout=2)
        self.assertFalse(self.installed.exists())

    def test_uninstall_reloads_again_when_application_state_reappears_after_restart(self):
        path = self.paths["wp_state"] / "0.5" / "sm-settings"
        residue = f"{shared.NOISE_MODE_KEY}=5\n"

        def write_late_state(predicate, description, **kwargs):
            if description == "native SteamOS audio after cleanup":
                self.write(path, "[sm-settings]\n" + residue)
            return self.native_audio_graph()

        with patch.object(shared, "wait_for_graph", write_late_state), \
                self.assertRaisesRegex(shared.OperationError, "Application audio state remains"):
            self.run_uninstall()
        self.assertFalse(shared.read_state(self.state_path)["audio_reloaded"])
        self.assertTrue(self.installed.exists())

        self.run_uninstall()
        self.assertNotIn(residue, path.read_text())
        self.assertFalse(self.state_path.exists())

    def test_uninstall_finishes_and_allows_reinstall_when_saved_vad_is_unavailable(self):
        state = shared.make_state(False)
        state["vad"] = [23.0, 500.0]
        shared.write_state(self.state_path, state)

        with patch.object(shared, "wait_for_graph", self.check_graph), \
                patch.object(shared, "graph", return_value=self.native_audio_graph()), \
                patch.object(shared, "log") as log, patch.object(shared, "run") as run:
            self.run_uninstall()
            run.assert_not_called()
        self.assertTrue(any("does not expose the saved noise suppression controls" in call.args[0]
                            for call in log.call_args_list))
        self.assertFalse(self.state_path.exists())
        self.assertFalse(self.installed.exists())
        self.assertEqual(self.install_package(self.fake_release(self.home / "new", "new version")), 0)


if __name__ == "__main__":
    unittest.main()
