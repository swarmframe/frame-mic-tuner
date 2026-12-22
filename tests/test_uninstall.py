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
        self.paths = removal.locations({}, self.home)
        self.state_path = self.home / ".local/state/frame-mic-tuner/restore.json"
        self.script = self.home / "uninstall.py"
        self.installed = self.home / ".local/bin/frame-mic-tuner-uninstall"
        self.binary = self.home / ".local/bin/frame-mic-tuner"
        self.config = self.paths["config"] / removal.APP / "config.json"
        self.dropin = removal.wp_dropin(self.paths["config"])
        self.denoise = self.paths["data"] / removal.APP / "frame-mic-denoise.conf"
        self.cache = self.paths["cache"] / removal.APP / "update.log"
        for file in (self.script, self.installed, self.binary, self.config, self.denoise, self.cache):
            self.write(file, "application file\n")
        self.write(self.dropin, "custom.frame-mic-tracker\n")
        self.shared = self.paths["cache"] / "frame-apps/apps.json"
        self.write(self.shared, "shared cache\n")
        self.system_calls = []
        for name, fake in (
                ("systemctl", self.fake_systemctl), ("stop_unit", lambda unit: self.system_calls.append(("stop", unit))),
                ("disable_unit", lambda unit: self.system_calls.append(("disable", unit))),
                ("stop_processes", lambda *_: None), ("app_processes", lambda *_: iter(())),
                ("verify_units", lambda: self.system_calls.append(("verify",))),
                ("refresh_desktop", lambda *_: None), ("wait_for_graph", lambda *_: []),
                ("log", lambda *_: None)):
            mock = patch.object(removal, name, fake)
            mock.start()
            self.addCleanup(mock.stop)
        collect = removal.collected_paths

        def isolated_paths(home, roots):
            files, *other = collect(home, roots)
            return {path for path in files if self.home in path.parents}, *other

        mock = patch.object(removal, "collected_paths", isolated_paths)
        mock.start()
        self.addCleanup(mock.stop)

    def write(self, path, text):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def fake_systemctl(self, *args, **kwargs):
        self.system_calls.append(args)
        return SimpleNamespace(stdout="")

    def run_uninstall(self):
        removal.uninstall(self.home, self.state_path, self.paths, self.script)

    def test_legacy_cleanup_preserves_unrelated_audio_and_shared_cache(self):
        settings = self.write(self.paths["wp_state"] / "sm-settings",
                              "[sm-settings]\nframe-mic.echo-cancel=true\nbluetooth.autoswitch=true\n")
        streams = self.write(self.paths["wp_state"] / "stream-props",
                             "[stream-props]\nAudio/Sink:application.name:Frame Mic Tuner={}\n"
                             "Audio/Sink:application.name:game={}\n")

        self.run_uninstall()

        self.assertEqual(settings.read_text(), "[sm-settings]\nbluetooth.autoswitch=true\n")
        self.assertEqual(streams.read_text(), "[stream-props]\nAudio/Sink:application.name:game={}\n")
        self.assertTrue(self.shared.is_file())
        for path in (self.script, self.installed, self.binary, self.config, self.dropin, self.denoise, self.cache,
                     self.state_path):
            self.assertFalse(path.exists(), str(path))
        self.assertLess(self.system_calls.index(("stop", removal.UPDATE)),
                        self.system_calls.index(("restart", removal.PIPEWIRE)))
        self.assertIn(("verify",), self.system_calls)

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

    def test_disconnected_muted_microphone_keeps_only_recovery_files(self):
        state = removal.make_state(False)
        state["mutes"] = {"usb-mic": True}
        removal.write_state(self.state_path, state)
        with patch.object(removal, "graph", return_value=[]):
            with self.assertRaisesRegex(removal.UninstallError, "Reconnect.*usb-mic"):
                self.run_uninstall()
        self.assertTrue(self.installed.is_file())
        self.assertTrue(removal.read_state(self.state_path)["audio_reloaded"])
        self.assertFalse(self.binary.exists())
        self.assertFalse(self.cache.exists())

        microphone = {"id": 7, "info": {"props": {"node.name": "usb-mic", "media.class": "Audio/Source"}}}
        with patch.object(removal, "graph", return_value=[microphone]), \
                patch.object(removal, "mute_value", return_value=True):
            self.run_uninstall()
        self.assertFalse(self.installed.exists())
        self.assertEqual(self.system_calls.count(("restart", removal.PIPEWIRE)), 1)

    def test_restore_default_history_leaves_other_preferences(self):
        audio_state = self.write(self.paths["wp_state"] / "default-nodes",
                                 "[default-nodes]\ndefault.configured.audio.sink=usb\n"
                                 "default.configured.audio.source=mic\n"
                                 "default.configured.video.source=camera\n")
        backup = {"sink": ["default.configured.audio.sink=speakers",
                           "default.configured.audio.sink.0=older-speakers"]}
        removal.restore_default_history(audio_state, backup, {"sink": "speakers"})
        self.assertNotIn("=usb", audio_state.read_text())
        self.assertIn("default.configured.audio.sink.0=older-speakers", audio_state.read_text())
        self.assertIn("default.configured.audio.source=mic", audio_state.read_text())
        self.assertIn("default.configured.video.source=camera", audio_state.read_text())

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

    def test_audio_preference_record_precedes_mutation(self):
        config = removal.make_state(False)
        config["baseline"] = {"sink": "original-speakers"}
        removal.write_state(self.state_path, config)
        objects = [
            {"props": {"metadata.name": "default"}, "metadata": [
                {"subject": 0, "key": removal.DEFAULT_KEYS["sink"], "value": {"name": "other-speakers"}}]},
            {"id": 27, "info": {"props": {"node.name": "headphones", "media.class": "Audio/Sink"}}},
        ]

        def set_default(*args, **kwargs):
            self.assertEqual(removal.read_state(self.state_path)["defaults"], {"sink": "original-speakers"})
            self.assertEqual(args, ("wpctl", "set-default", "27"))

        with patch.object(removal, "graph", return_value=objects), patch.object(removal, "run", set_default):
            removal.change_audio(self.state_path, "default", ("sink", "headphones"))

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
