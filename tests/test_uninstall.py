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
from unittest.mock import patch

import uninstall as removal


class UninstallTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.home = Path(self.temp.name).resolve()
        self.paths = removal.locations({"XDG_RUNTIME_DIR": str(self.home / "run")}, self.home)
        self.state_path = self.home / ".local/state/frame-mic-tuner/restore.json"
        self.script = self.home / "uninstall.py"
        self.installed = self.home / ".local/bin/frame-mic-tuner-uninstall"
        self.binary = self.home / ".local/bin/frame-mic-tuner"
        self.config = self.paths["config"] / removal.APP / "config.json"
        self.dropin = removal.wp_dropin(self.paths["config"])
        self.denoise = self.paths["data"] / removal.APP / "frame-mic-denoise.conf"
        self.cache = self.paths["cache"] / removal.APP / "update.log"
        self.catalog = self.cache.parent / "apps.json"
        self.icon = self.cache.parent / "icons/companion.png"
        for file in (self.script, self.installed, self.binary, self.config, self.denoise, self.cache,
                     self.catalog, self.icon):
            self.write(file, "application file\n")
        self.write(self.dropin, "custom.frame-mic-tracker\n")
        self.shared = self.paths["cache"] / "frame-apps/apps.json"
        self.write(self.shared, "shared cache\n")
        self.system_calls = []
        self.pulse_active = False
        for name, fake in (
                ("systemctl", self.fake_systemctl), ("stop_unit", lambda unit: self.system_calls.append(("stop", unit))),
                ("disable_unit", lambda unit: self.system_calls.append(("disable", unit))),
                ("stop_processes", lambda *_: None), ("app_processes", lambda *_: iter(())),
                ("verify_units", lambda: self.system_calls.append(("verify",))),
                ("refresh_desktop", lambda *_: None), ("wait_for_graph", lambda *_, **__: []),
                ("log", lambda *_: None)):
            mock = patch.object(removal, name, fake)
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
        status = 3 if args == ("is-active", "--quiet", removal.PIPEWIRE_PULSE) and not self.pulse_active else 0
        return SimpleNamespace(stdout="", returncode=status)

    def run_uninstall(self):
        removal.uninstall(self.home, self.state_path, self.paths, self.script)

    def test_legacy_cleanup_preserves_unrelated_audio_and_shared_cache(self):
        guard = self.write(self.paths["config"] / removal.TRACKER_GUARD, "application startup guard\n")
        unrelated_guard = self.write(guard.with_name("50-other-settings.conf"), "unrelated settings\n")
        marker = self.write(self.paths["runtime"] / f"{removal.APP}-wireplumber" / "last-start", "")
        settings = self.write(self.paths["wp_state"] / "sm-settings",
                              "[sm-settings]\nframe-mic.echo-cancel=true\nbluetooth.autoswitch=true\n")
        streams = self.write(self.paths["wp_state"] / "stream-props",
                             "[stream-props]\nAudio/Sink:application.name:Frame Mic Tuner={}\n"
                             "Audio/Sink:application.name:game={}\n")

        self.run_uninstall()

        self.assertEqual(settings.read_text(), "[sm-settings]\nbluetooth.autoswitch=true\n")
        self.assertEqual(streams.read_text(), "[stream-props]\nAudio/Sink:application.name:game={}\n")
        self.assertTrue(self.shared.is_file())
        self.assertFalse(guard.exists())
        self.assertFalse(marker.parent.exists())
        self.assertTrue(unrelated_guard.is_file())
        for path in (self.script, self.installed, self.binary, self.config, self.dropin, self.denoise, self.cache,
                     self.catalog, self.icon, self.state_path):
            self.assertFalse(path.exists(), str(path))
        self.assertLess(self.system_calls.index(("stop", removal.UPDATE)),
                        self.system_calls.index(("restart", removal.PIPEWIRE)))
        self.assertIn(("verify",), self.system_calls)

    def test_compatible_tracker_layouts_require_the_builtin_mic_and_filter_pair(self):
        def node(name, **props):
            return {"info": {"props": {"node.name": name, **props}}}

        def microphone_filter(name):
            return node(name, **{"steamos.mic_filter": "true", "filter.smart": True})

        filters = [microphone_filter(name) for name in ("eq_source", "echo_cancel_source",
                                                      "echo_cancel_sink", "ns_source")]
        metadata = [{"props": {"metadata.name": name}} for name in ("default", "filters")]
        builtin = node(removal.FRAME_MIC, **{"media.class": "Audio/Source"})
        legacy = [builtin, *metadata, *filters]
        fallback = microphone_filter("echo_cancel_fallback_source")
        self.assertTrue(removal.tracker_graph_compatible(legacy))
        self.assertTrue(removal.tracker_graph_compatible([*legacy, fallback,
                                                        microphone_filter("echo_cancel_fallback_sink")]))
        self.assertTrue(removal.tracker_graph_compatible([builtin, *metadata, microphone_filter("dsp_source")]))
        self.assertFalse(removal.tracker_graph_compatible([*legacy, fallback]))
        self.assertFalse(removal.tracker_graph_compatible(legacy[1:]))
        self.assertFalse(removal.tracker_graph_compatible(legacy[:-1]))

    def test_tracker_start_requires_observed_filter_values_and_live_defaults(self):
        def node(node_id, name, media_class, **props):
            return {"id": node_id, "info": {"props": {"node.name": name, "media.class": media_class, **props}}}

        def metadata(name, **values):
            return {"props": {"metadata.name": name},
                    "metadata": [{"subject": 0, "key": key, "value": value} for key, value in values.items()]}

        mic = node(10, removal.FRAME_MIC, "Audio/Source")
        speaker = node(11, "speaker", "Audio/Sink")
        filtered = [node(12, "dsp_source", "Audio/Source",
                         **{"steamos.mic_filter": True, "filter.smart": True})]
        defaults = metadata("default", **{"default.audio.source": {"name": removal.FRAME_MIC},
                                          "default.audio.sink": {"name": "speaker"}})
        filters = metadata("filters")
        settings = metadata("sm-settings", **dict.fromkeys(removal.SETTINGS, True))
        client = {"type": "PipeWire:Interface:Client",
                  "info": {"props": {removal.TRACKER_READY: True, "application.process.id": 123}}}
        graph = [mic, speaker, *filtered, defaults, filters, settings, client]

        self.assertFalse(removal.tracker_start_ready(graph, "123"))
        observed = {"subject": 12, "key": "filter.smart.disabled", "value": True}
        filters["metadata"] = [{**observed, "subject": 999}]
        self.assertFalse(removal.tracker_start_ready(graph, "123"))
        filters["metadata"] = [{**observed, "value": "unexpected"}]
        self.assertFalse(removal.tracker_start_ready(graph, "123"))
        filters["metadata"] = [observed]
        self.assertFalse(removal.tracker_start_ready(graph, "999"))
        self.assertFalse(removal.tracker_start_ready([obj for obj in graph if obj is not speaker], "123"))
        self.assertTrue(removal.tracker_start_ready(graph, "123"))

    def test_runtime_crash_keeps_override_but_failed_startup_restores_native_tracker(self):
        guard = Path(removal.__file__).parent / "contrib/wireplumber" / Path(removal.TRACKER_GUARD).name
        runtime = self.home / "wireplumber-runtime"
        runtime.mkdir()
        helper = self.write(self.home / "startup-check.py", "import os\nraise SystemExit(int(os.environ['CHECK_RESULT']))\n")
        commands = {key: shlex.split(value.split(":", 1)[1]) for line in guard.read_text().splitlines()
                    if line.startswith("Exec") for key, value in (line.split("=", 1),)}
        tools = {f"/usr/bin/{name}": shutil.which(name) for name in ("bash", "rm", "touch", "grep")}
        tools["/usr/bin/python3"] = sys.executable

        def hook(phase, invocation, service_result="success", check_result=0):
            argv = [item.replace("@FRAGMENT@", str(self.dropin))
                    .replace("%t/frame-mic-tuner-wireplumber", str(runtime))
                    .replace("%h/.local/bin/frame-mic-tuner-uninstall", str(helper))
                    for item in commands[phase]]
            argv[0] = tools[argv[0]]
            for original, local in tools.items():
                argv[2] = argv[2].replace(original, shlex.quote(local))
            env = {**os.environ, "INVOCATION_ID": invocation, "SERVICE_RESULT": service_result,
                   "CHECK_RESULT": str(check_result)}
            return subprocess.run(argv, env=env, capture_output=True, text=True).returncode

        self.assertEqual(hook("ExecStartPre", "first"), 0)
        self.assertEqual(hook("ExecStartPost", "first"), 0)
        self.assertEqual(hook("ExecStopPost", "first", "oom-kill"), 0)
        self.assertTrue(self.dropin.exists())

        self.assertEqual(hook("ExecStartPre", "second"), 0)
        self.assertEqual(hook("ExecStartPost", "second", check_result=1), 1)
        self.assertEqual(hook("ExecStopPost", "older", "signal"), 0)
        self.assertTrue(self.dropin.exists())
        self.assertEqual(hook("ExecStopPost", "second", "exit-code"), 0)
        self.assertFalse(self.dropin.exists())

        self.write(self.dropin, "another application's policy\n")
        self.assertEqual(hook("ExecStartPre", "third"), 0)
        self.assertEqual(hook("ExecStartPost", "third", check_result=1), 0)
        self.assertFalse((runtime / "third").exists())

    def test_override_is_enabled_only_after_all_startup_guard_hooks_are_loaded(self):
        source = Path(removal.__file__).parent / "contrib/wireplumber"
        native_tracker = self.write(self.home / "valve.lua", "Valve tracker\n")
        post_hooks = ("ExecStartPost={ argv[]=frame-mic-guard }\n"
                      "ExecStopPost={ argv[]=frame-mic-guard }\n")
        guard_hooks = "ExecStartPre={ argv[]=frame-mic-guard }\n" + post_hooks

        with patch.object(removal, "VALVE_TRACKER", native_tracker):
            with patch.object(removal, "systemctl", return_value=SimpleNamespace(stdout=post_hooks)):
                removal.configure_tracker(source, self.paths)
            self.assertFalse(self.dropin.exists())

            with patch.object(removal, "systemctl", return_value=SimpleNamespace(stdout=guard_hooks)):
                removal.configure_tracker(source, self.paths)
            self.assertIn(removal.TRACKER_FEATURE, self.dropin.read_text(encoding="utf-8"))

            with patch.object(removal, "wait_for_graph", side_effect=removal.UninstallError("Incompatible")):
                removal.configure_tracker(source, self.paths)
            self.assertFalse(self.dropin.exists())

    def test_failed_audio_reload_preserves_recovery_and_retries(self):
        def fails_first(*args, **kwargs):
            if args == ("restart", removal.PIPEWIRE):
                raise removal.UninstallError("service failed")
            return self.fake_systemctl(*args, **kwargs)

        with patch.object(removal, "systemctl", fails_first):
            with self.assertRaisesRegex(removal.UninstallError, "service failed"):
                self.run_uninstall()
        for path in (self.script, self.installed, self.state_path):
            self.assertTrue(path.is_file())
        self.assertIn(("start", removal.WIREPLUMBER), self.system_calls)
        self.assertFalse(removal.read_state(self.state_path)["audio_reloaded"])
        self.run_uninstall()
        self.assertFalse(self.installed.exists())

    def test_failure_to_stop_service_leaves_application_intact(self):
        def fail_stop(unit):
            if unit == removal.FILTER:
                raise removal.UninstallError("filter is still running")

        with patch.object(removal, "stop_unit", fail_stop):
            with self.assertRaisesRegex(removal.UninstallError, "filter is still running"):
                self.run_uninstall()
        self.assertTrue(self.script.is_file())
        self.assertTrue(self.binary.is_file())
        self.assertTrue(self.dropin.is_file())

    def test_offline_microphone_restores_only_exact_saved_mute(self):
        state = removal.make_state(False)
        key = "alsa_card.usb-mic:input:analog-input"
        state["mutes"] = {"mic-route": {"name": "usb-mic", "file": "default-routes", "key": key,
                                        "before": False, "applied": True}}
        removal.write_state(self.state_path, state)
        other_route = "alsa_card.usb-mic:input:other"
        output_route = "alsa_card.usb-mic:output:headphones"
        routes = self.write(self.paths["wp_state"] / "default-routes",
                            f'[default-routes]\n{key}={{"mute":true,"volume":0.4}}\n'
                            f'{other_route}={{"mute":true}}\n{output_route}={{"mute":true}}\n')
        with patch.object(removal, "graph", return_value=[]), patch.object(removal, "run") as run:
            self.run_uninstall()
        run.assert_not_called()
        self.assertEqual(routes.read_text(),
                         f'[default-routes]\n{key}={{"mute":false,"volume":0.4}}\n'
                         f'{other_route}={{"mute":true}}\n{output_route}={{"mute":true}}\n')
        for path in (self.installed, self.state_path, self.binary, self.cache):
            self.assertFalse(path.exists(), str(path))
        self.assertEqual(self.system_calls.count(("restart", removal.PIPEWIRE)), 1)

    def test_offline_unmatched_microphone_does_not_block_uninstall(self):
        state = removal.make_state(False)
        state["mutes"] = {"unknown": {"name": "usb-mic", "file": None, "key": None,
                                      "before": False, "applied": True}}
        removal.write_state(self.state_path, state)
        with patch.object(removal, "graph", return_value=[]), patch.object(removal, "log") as log:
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
        state = removal.make_state(False)
        state["defaults"] = {"sink": "speakers", "source": None}
        state["default_history"] = {str(audio_state): {"sink": ["default.configured.audio.sink=speakers"]}}
        removal.write_state(self.state_path, state)
        with patch.object(removal, "run") as run:
            self.run_uninstall()
        self.assertEqual(originals, [file.read_bytes() for file in (audio_state, new_audio_state)])
        run.assert_not_called()

    def test_release_cleanup_only_removes_packaged_files(self):
        release = self.home / "extracted"
        owned = ["install.sh", "uninstall.py", removal.APP, "contrib/icons/frame-mic-tuner-48.png"]
        for name in owned:
            self.write(release / name, "owned\n")
        self.write(release / removal.RELEASE_MANIFEST, "\n".join(owned) + "\n")
        extra = self.write(release / "contrib/icons/personal.txt", "keep me\n")
        self.assertEqual(removal.remove_release(release), release / "uninstall.py")
        self.assertTrue(extra.is_file())
        self.assertTrue((release / "uninstall.py").is_file())
        self.assertFalse((release / "install.sh").exists())

    def test_mute_record_identifies_route_before_mutation(self):
        config = removal.make_state(False)
        removal.write_state(self.state_path, config)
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
            records = removal.read_state(self.state_path)["mutes"]
            self.assertEqual(records, {"default-routes:alsa_card.usb-mic:input:mic-input": {
                "name": "usb-mic", "file": "default-routes", "key": "alsa_card.usb-mic:input:mic-input",
                "before": False, "applied": True}})
            self.assertEqual(args, ("wpctl", "set-mute", "27", "1"))

        with patch.object(removal, "graph", return_value=objects), \
                patch.object(removal, "mute_value", return_value=False), patch.object(removal, "run", set_mute):
            removal.change_mute(self.state_path, True)

    def test_native_stream_state_cleanup_preserves_other_properties(self):
        state = removal.make_state(False)
        identity = "stream-props:Audio/Source:node.name:virtual-mic"
        state["mutes"][identity] = {"name": "virtual-mic", "file": "stream-props",
                                    "key": "Audio/Source:node.name:virtual-mic", "before": True, "applied": False}
        payload = json.dumps({"mute": False, "volume": 0.8})
        stream = self.write(self.paths["wp_state"] / "stream-properties",
                            "[stream-properties]\n"
                            "Output/Audio:application.name:Frame Mic Tuner={}\n"
                            f"Audio/Source:node.name:virtual-mic={payload}\n"
                            "Audio/Source:node.name:another-mic={\"mute\":true}\n")
        self.assertEqual(removal.clean_wp_state({self.paths["wp_state"]}, state, self.paths["wp_state"]), [identity])
        self.assertEqual(stream.read_text(),
                         "[stream-properties]\n"
                         "Audio/Source:node.name:virtual-mic={\"mute\": true, \"volume\": 0.8}\n"
                         "Audio/Source:node.name:another-mic={\"mute\":true}\n")

    def test_running_pulse_bridge_restarts_with_native_stack(self):
        self.pulse_active = True
        self.run_uninstall()
        self.assertLess(self.system_calls.index(("stop", removal.PIPEWIRE_PULSE)),
                        self.system_calls.index(("restart", removal.PIPEWIRE)))
        self.assertLess(self.system_calls.index(("start", removal.WIREPLUMBER)),
                        self.system_calls.index(("restart", removal.PIPEWIRE_PULSE)))

    def test_connected_microphone_restores_previous_mute_only_for_that_node(self):
        state = removal.make_state(False)
        state["mutes"]["source"] = {"name": "usb-mic", "file": None, "key": None,
                                    "before": True, "applied": False}
        nodes = [
            {"id": 11, "info": {"props": {"node.name": "other-mic", "media.class": "Audio/Source"}}},
            {"id": 27, "info": {"props": {"node.name": "usb-mic", "media.class": "Audio/Source"}}},
        ]
        with patch.object(removal, "graph", return_value=nodes), \
                patch.object(removal, "mute_value", side_effect=[False, True]), \
                patch.object(removal, "wait_for_graph", side_effect=lambda predicate, *_args, **_kwargs: predicate(nodes)), \
                patch.object(removal, "run") as run:
            removal.restore_audio(state)
        run.assert_called_once_with("wpctl", "set-mute", "27", "1")

    def test_install_wrapper_preserves_autostart_option(self):
        installer = self.home / "install.sh"
        with patch.object(sys, "platform", "linux"), patch.object(sys, "argv", [
                "uninstall.py", "--install", str(installer), "--", "--autostart"]), \
                patch.object(removal.Path, "home", return_value=self.home), \
                patch.object(removal, "prepare_install"), patch.object(removal.subprocess, "run") as run:
            run.return_value.returncode = 0
            self.assertEqual(removal.main(), 0)
            self.assertEqual(run.call_args.args[0], [str(installer), "--audio-backup-ready", "--autostart"])

    def test_native_audio_check_rejects_own_settings_and_filters(self):
        objects = [
            {"props": {"metadata.name": "default"}, "metadata": [
                {"subject": 0, "key": "default.audio.sink", "value": {"name": "speakers"}},
                {"subject": 0, "key": "default.audio.source", "value": '{"name": "microphone"}'},
            ]},
            {"props": {"metadata.name": "sm-settings"}, "metadata": []},
            {"props": {"metadata.name": "persistent-sm-settings"}, "metadata": []},
        ]
        self.assertTrue(removal.native_audio(objects))
        objects[-1]["metadata"].append({"subject": 0, "key": "frame-mic.echo-cancel", "value": True})
        self.assertFalse(removal.native_audio(objects))
        objects[-1]["metadata"].clear()
        objects.append({"info": {"props": {"node.name": "frame_mic_denoise_source"}}})
        self.assertFalse(removal.native_audio(objects))


if __name__ == "__main__":
    unittest.main()
