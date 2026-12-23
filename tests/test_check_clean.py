import contextlib
import io
import json
from pathlib import Path
from subprocess import CompletedProcess
import tempfile
import unittest
from unittest.mock import patch

import install_shared as shared
from scripts import check_clean, check_frame_clean, logs


def metadata(name, values):
    return {"props": {"metadata.name": name}, "metadata": [
        {"subject": 0, "key": key, "value": value} for key, value in values.items()
    ]}


def node(name, kind, **props):
    return {"info": {"props": {"node.name": name, "media.class": kind, **props}}}


class CleanupCheckTests(unittest.TestCase):
    def test_missing_cache_is_written_and_reused_even_when_residue_is_found(self):
        with tempfile.TemporaryDirectory() as work:
            saved = Path(work) / "temp/steam-frame-ip"
            with (patch.object(logs, "SAVED_IP", saved), patch("sys.argv", ["check_clean.py"]),
                  patch("builtins.input", side_effect=["192.0.2.10"]) as prompt,
                  patch.object(check_clean.subprocess, "run", return_value=CompletedProcess([], 11)) as ssh):
                self.assertEqual(check_clean.main(), 1)
                self.assertEqual(saved.read_text(), "192.0.2.10\n")
                self.assertEqual(check_clean.main(), 1)
                prompt.assert_called_once()
                for call in ssh.call_args_list:
                    self.assertEqual(call.args[0], logs.headset_ssh("192.0.2.10"))
                    compile(call.kwargs["input"], "<ssh>", "exec")

    def test_inventory_catches_broken_launcher_and_historical_custom_config(self):
        with tempfile.TemporaryDirectory() as work:
            home = Path(work)
            record = home / ".local/state" / shared.APP / "restore.json"
            launcher = home / ".local/bin" / shared.APP
            launcher.parent.mkdir(parents=True)
            launcher.symlink_to(home / "removed-release" / shared.APP)
            custom = home / "custom-settings.json"
            custom.touch()
            audit = check_frame_clean.Audit()
            check_frame_clean.known_paths(audit, home, [shared.locations({}, home)], record,
                                          [{"extra_configs": [str(custom)], "releases": [], "builds": []}])
        self.assertEqual(audit.residues, {f"Path {launcher}", f"Path {custom}"})

    def test_native_audio_accepts_empty_steam_settings_and_detects_manager_metadata(self):
        client = [
            node(shared.FRAME_MIC, "Audio/Source"), node("speakers", "Audio/Sink"),
            metadata("default", {"default.audio.source": {"name": shared.FRAME_MIC},
                                 "default.audio.sink": {"name": "speakers"}}),
            metadata("sm-settings", {}), metadata("steamos-filters", {}),
        ]
        manager = [*client, metadata("filters", {}), *(
            node(name, "Audio/Source", **{"steamos.mic_filter": True, "filter.smart": True})
            for name in ("eq_source", "echo_cancel_source", "echo_cancel_sink", "ns_source")
        )]
        with (patch.object(check_frame_clean, "STOCK_TRACKER", Path(__file__)),
              patch.object(shared, "graph", return_value=client),
              patch.object(check_frame_clean, "manager_graph", return_value=manager) as dump,
              contextlib.redirect_stdout(io.StringIO())):
            audit = check_frame_clean.Audit()
            check_frame_clean.inspect_audio(audit)
            self.assertEqual(audit.finish(), 0)

            manager.append(metadata("filters", {"filter.smart.after": ["frame-mic-tuner-denoise"]}))
            audit = check_frame_clean.Audit()
            check_frame_clean.inspect_audio(audit)
            self.assertEqual(audit.finish(), 1)
            self.assertTrue(any("filter.smart.after" in item for item in audit.residues))

            dump.side_effect = shared.OperationError("manager socket unavailable")
            audit = check_frame_clean.Audit()
            check_frame_clean.inspect_audio(audit)
            self.assertEqual(audit.finish(), 2)

    def test_saved_audio_preferences_are_compared_to_recorded_values(self):
        audit = check_frame_clean.Audit()
        key = "alsa_card:input:mic"
        change = {"name": "mic", "file": "default-routes", "key": key, "before": False, "applied": True}
        baseline = {"vad": [23.0, 500.0], "mutes": {"route": change}}
        saved = {("default-routes", key): [(Path("default-routes"), json.dumps({"mute": True}))]}
        with patch.object(shared, "vad_params", return_value=(5, [21.0, 500.0])):
            check_frame_clean.check_preferences(audit, [], baseline, saved)
        self.assertTrue(any("VAD differs" in item for item in audit.residues))
        self.assertTrue(any("Mute differs" in item for item in audit.residues))
