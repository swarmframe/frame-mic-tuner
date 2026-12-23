import contextlib
import io
import json
from pathlib import Path
import shlex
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


def audit_response(**fields):
    report = {"findings": [], "residue": False, "unknown": False, "blocked": [], **fields}
    return CompletedProcess([], 0, stdout=json.dumps(report).encode())


class CleanupCheckTests(unittest.TestCase):
    def test_missing_cache_is_written_and_reused_even_when_residue_is_found(self):
        with tempfile.TemporaryDirectory() as work:
            saved = Path(work) / "temp/steam-frame-ip"
            with (patch.object(logs, "SAVED_IP", saved), patch("sys.argv", ["check_clean.py"]),
                  patch("builtins.input", side_effect=["192.0.2.10"]) as prompt,
                  contextlib.redirect_stdout(io.StringIO()) as output,
                  patch.object(check_clean.subprocess, "run", return_value=audit_response(residue=True)) as ssh):
                self.assertEqual(check_clean.main(), 1)
                self.assertEqual(saved.read_text(), "192.0.2.10\n")
                self.assertEqual(check_clean.main(), 1)
                prompt.assert_called_once()
                self.assertIn("Check completed. Uninstall remnants", output.getvalue())
                for call in ssh.call_args_list:
                    self.assertEqual(call.args[0], logs.headset_ssh("192.0.2.10"))
                    compile(call.kwargs["input"], "<ssh>", "exec")

    def test_permission_failure_is_rechecked_and_sudo_rejection_is_not_clean(self):
        path = "/run/user/1000/systemd/inaccessible/dir"
        response = audit_response(blocked=[["related", path, None]])
        with tempfile.TemporaryDirectory() as work:
            saved = Path(work) / "steam-frame-ip"
            saved.write_text("192.0.2.10\n")
            with (patch.object(logs, "SAVED_IP", saved), patch("sys.argv", ["check_clean.py"]),
                  patch.object(check_clean.sys.stdin, "isatty", return_value=True),
                  patch.object(check_clean.subprocess, "run") as ssh):
                for remote_status, expected in ((10, 0), (11, 1), (12, 2), (13, 1), (1, 2)):
                    with self.subTest(remote_status=remote_status), contextlib.redirect_stdout(io.StringIO()) as output:
                        ssh.reset_mock()
                        ssh.side_effect = [response, CompletedProcess([], remote_status)]
                        self.assertEqual(check_clean.main(), expected)
                        argv = ssh.call_args.args[0]
                        self.assertEqual(argv[1], "-tt")
                        sudo = shlex.split(argv[-1])
                        self.assertEqual(sudo[:6], ["sudo", "--", "/usr/bin/python3", "-I", "-B", "-c"])
                        compile(sudo[-1], "<sudo ssh>", "exec")
                        if remote_status in (1, 12, 13):
                            self.assertIn("Some checks remain unverified", output.getvalue())
                            self.assertNotIn("Check completed.", output.getvalue())
                        if remote_status == 1:
                            self.assertIn(f"[UNVERIFIED] Protected path {path}", output.getvalue())

    def test_privileged_pass_walks_denied_directory_and_finds_residue(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            residual = root / "frame-mic-tuner-uninstall"
            residual.touch()

            def denied(top, *, onerror):
                onerror(PermissionError(13, "Permission denied", top))
                yield from ()

            audit = check_frame_clean.Audit()
            with patch.object(check_frame_clean.os, "walk", side_effect=denied):
                check_frame_clean.related_tree(audit, root, float("inf"))
            self.assertEqual(list(audit.blocked), [("related", str(root), None)])
            with patch.object(check_frame_clean.os, "geteuid", return_value=0):
                privileged = check_frame_clean.privileged_audit(list(audit.blocked))
            self.assertEqual(privileged.residues, {f"Path {residual}"})
            self.assertFalse(privileged.unknown)

    def test_privileged_denial_remains_unverified(self):
        audit = check_frame_clean.Audit()
        path = Path("/access/blocked")
        with patch.object(check_frame_clean.os, "geteuid", return_value=0):
            audit.filesystem_error("related", path, PermissionError(13, "Permission denied", path))
        self.assertTrue(audit.unknown)
        self.assertFalse(audit.blocked)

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

    def test_audio_audit_flags_a_failed_pulse_socket_required_by_the_running_daemon(self):
        removal = check_frame_clean.uninstall
        inactive = {"LoadState": "not-found", "ActiveState": "inactive", "MainPID": "0", "ControlPID": "0"}
        active = {"LoadState": "loaded", "ActiveState": "active", "MainPID": "123"}
        socket = {"LoadState": "loaded", "ActiveState": "failed"}
        fields = {
            removal.PIPEWIRE: active, shared.WIREPLUMBER: active,
            removal.PIPEWIRE_PULSE: {**active, "Requires": removal.PIPEWIRE_PULSE_SOCKET},
            removal.PIPEWIRE_PULSE_SOCKET: socket,
        }
        with (patch.object(removal, "unit_status", return_value=inactive),
              patch.object(check_frame_clean, "unit_properties", side_effect=lambda unit: fields.get(unit, inactive)),
              patch.object(Path, "read_text", return_value="")):
            audit = check_frame_clean.Audit()
            check_frame_clean.inspect_units(audit)
            self.assertTrue(any("pipewire-pulse.socket has failed" in item for item in audit.unknown))
            self.assertTrue(any("required by running PulseAudio" in item for item in audit.unknown))

            socket["ActiveState"] = "active"
            audit = check_frame_clean.Audit()
            check_frame_clean.inspect_units(audit)
            self.assertFalse(audit.residues or audit.unknown)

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
              patch.object(check_frame_clean, "manager_graph", return_value=manager) as dump):
            audit = check_frame_clean.Audit()
            check_frame_clean.inspect_audio(audit)
            self.assertFalse(audit.residues or audit.unknown)

            manager.append(metadata("filters", {"filter.smart.after": ["frame-mic-tuner-denoise"]}))
            audit = check_frame_clean.Audit()
            check_frame_clean.inspect_audio(audit)
            self.assertTrue(any("filter.smart.after" in item for item in audit.residues))

            dump.side_effect = shared.OperationError("manager socket unavailable")
            audit = check_frame_clean.Audit()
            check_frame_clean.inspect_audio(audit)
            self.assertTrue(audit.unknown)
            self.assertFalse(audit.residues)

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
