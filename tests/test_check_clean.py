import contextlib
import gzip
import hashlib
import io
import json
from pathlib import Path
import shlex
from subprocess import CompletedProcess
import tempfile
import unittest
from unittest.mock import patch

import install_shared as shared
from scripts import check_clean, check_frame_clean, check_frame_services, logs


def metadata(name, values):
    return {"props": {"metadata.name": name}, "metadata": [
        {"subject": 0, "key": key, "value": value} for key, value in values.items()
    ]}


def node(name, kind, **props):
    return {"info": {"props": {"node.name": name, "media.class": kind, **props}}}


def audit_response(**fields):
    report = {"findings": [], "residue": False, "unhealthy": False, "unknown": False, "blocked": [], **fields}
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

    def test_downloaded_archive_and_source_checkout_are_residue(self):
        with tempfile.TemporaryDirectory() as work:
            home = Path(work)
            archive = home / "frame-mic-tuner-0.5.2.tar.gz"
            archive.touch()
            renamed_checkout = home / "project"
            renamed_checkout.mkdir()
            (renamed_checkout / "CMakeLists.txt").write_text("project(frame-mic-tuner LANGUAGES CXX)\n")
            (renamed_checkout / "install.sh").touch()
            audit = check_frame_clean.Audit()
            check_frame_clean.related_tree(audit, home, float("inf"))
        self.assertEqual(audit.residues, {f"Path {archive}", f"Source checkout {renamed_checkout}"})

    def test_audio_audit_flags_failed_socket_without_activating_an_idle_daemon(self):
        removal = check_frame_clean.uninstall
        active = {"LoadState": "loaded", "ActiveState": "active", "SubState": "running", "MainPID": "123"}
        idle = {"LoadState": "loaded", "ActiveState": "inactive", "SubState": "dead"}
        socket = {"LoadState": "loaded", "ActiveState": "active", "SubState": "listening",
                  "Listen": "/run/user/1000/pulse/native (Stream)"}
        fields = {
            removal.PIPEWIRE: active, shared.WIREPLUMBER: active,
            check_frame_services.PIPEWIRE_SOCKET: socket, removal.PIPEWIRE_PULSE: idle,
            removal.PIPEWIRE_PULSE_SOCKET: {**socket, "ActiveState": "failed"},
        }
        audit = check_frame_clean.Audit()
        check_frame_services.inspect_audio_units(audit, fields, {})
        self.assertTrue(any("pipewire-pulse.socket has failed" in item for item in audit.health))
        fields[removal.PIPEWIRE_PULSE_SOCKET] = socket
        with patch.object(shared, "run") as command:
            audit = check_frame_clean.Audit()
            check_frame_services.inspect_audio_units(audit, fields, {})
            check_frame_services.inspect_pulse(audit, fields)
            self.assertFalse(audit.health or audit.unknown)
            command.assert_not_called()
            check_frame_services.inspect_audio_units(audit, fields, {removal.PIPEWIRE_PULSE: {"ActiveState": "active"}})
            self.assertTrue(any("differs from the saved service state" in item for item in audit.health))

    def test_systemd_inventory_checks_dormant_units_failures_and_pending_stops(self):
        replies = [
            "frame-mic-tuner.service disabled disabled\nother.service enabled enabled\n",
            "other.service loaded failed failed Other service\n"
            "frame-mic-tuner-denoise.service not-found inactive dead Frame Mic Tuner\n",
            "123 pipewire.service stop waiting\n",
        ]
        results = [CompletedProcess([], 0, stdout=reply) for reply in replies]
        with patch.object(shared, "run", side_effect=results) as command:
            audit = check_frame_clean.Audit()
            check_frame_services.inspect_manager(audit, "system", check_frame_clean.APP_MARKER)
        self.assertEqual(audit.residues, {"Installed system unit frame-mic-tuner.service (disabled)"})
        self.assertEqual(audit.health, {"Failed system unit other.service"})
        self.assertEqual(audit.unknown, {"A system stop job for pipewire.service is still pending"})
        self.assertTrue(all(call.args[1] == "--system" for call in command.call_args_list))

    def test_running_audio_sockets_are_ready_and_pulse_endpoint_is_probed(self):
        services = check_frame_services
        active = {"LoadState": "loaded", "ActiveState": "active", "SubState": "running", "MainPID": "123"}
        fields = dict.fromkeys(services.AUDIO_UNITS, active)
        fields[services.PIPEWIRE_SOCKET] = {**active, "Listen": "/run/user/1000/pipewire-0 (Stream)"}
        fields[services.uninstall.PIPEWIRE_PULSE_SOCKET] = {**active, "Listen": "/run/user/1000/pulse/native (Stream)"}
        response = CompletedProcess([], 0, stdout=("Server Name: PulseAudio (on PipeWire 1.6.8)\n"
                                                   "Default Sink: speakers\nDefault Source: mic\n"))
        audit = check_frame_clean.Audit()
        with (patch.object(shared, "run", return_value=response) as command,
              patch.object(services.uninstall, "unit_status", return_value=active)):
            services.inspect_audio_units(audit, fields, {})
            services.inspect_pulse(audit, fields)
            command.assert_called_once_with("pactl", "--server=unix:/run/user/1000/pulse/native", "info")
        self.assertFalse(audit.health or audit.unknown)

        audit = check_frame_clean.Audit()
        stopped = {**active, "ActiveState": "inactive", "MainPID": "0"}
        with (patch.object(shared, "run") as command,
              patch.object(services.uninstall, "unit_status", side_effect=[active, stopped])):
            services.inspect_pulse(audit, fields)
            command.assert_not_called()
        self.assertTrue(any("Skipped PulseAudio probe" in item for item in audit.unknown))

        fields[services.uninstall.PIPEWIRE_PULSE_SOCKET] = active
        audit = check_frame_clean.Audit()
        with patch.object(shared, "run") as command:
            services.inspect_audio_units(audit, fields, {})
            services.inspect_pulse(audit, fields)
            command.assert_not_called()
        self.assertTrue(any("no usable native socket" in item for item in audit.health))

    def test_journal_checks_the_last_stop_and_requires_history_when_unavailable(self):
        services = check_frame_services
        entry = {"USER_UNIT": services.PIPEWIRE_SOCKET, "JOB_RESULT": "done"}
        stop = {**entry, "MESSAGE_ID": services.STOPPED}
        start = {**entry, "MESSAGE_ID": services.STARTED}
        audit = check_frame_clean.Audit()
        services.inspect_recovery_events(audit, [stop, start], {}, {})
        self.assertFalse(audit.unknown)
        self.assertTrue(any("successful start" in item for item in audit.notes))
        audit = check_frame_clean.Audit()
        services.inspect_recovery_events(audit, [stop, start, stop], {}, {})
        self.assertTrue(any("without a later successful start" in item for item in audit.unknown))
        services.inspect_recovery_journal(audit, "", {}, {})
        self.assertTrue(any("requires the start time" in item for item in audit.unknown))

    def test_package_verification_detects_changed_native_file(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work).resolve()
            native = root / "pipewire.service"
            native.write_bytes(b"stock unit")
            manifest = root / "local/test-package-1/mtree"
            manifest.parent.mkdir(parents=True)
            manifest.write_bytes(gzip.compress(
                f"./{native.as_posix().lstrip('/')} type=file sha256digest={hashlib.sha256(native.read_bytes()).hexdigest()}\n".encode()))
            replies = [CompletedProcess([], 0, stdout=text) for text in (str(root), "test-package", "test-package 1")]
            with patch.object(shared, "run", side_effect=replies):
                audit = check_frame_clean.Audit()
                check_frame_services.verify_vendor_files(audit, {native})
                self.assertFalse(audit.health or audit.unknown)
            native.write_bytes(b"altered unit")
            with patch.object(shared, "run", side_effect=replies):
                audit = check_frame_clean.Audit()
                check_frame_services.verify_vendor_files(audit, {native})
                self.assertTrue(any("differs from its installed SteamOS package" in item for item in audit.health))

    def test_baseline_bundle_passes_saved_service_and_configured_route_data(self):
        with tempfile.TemporaryDirectory() as work:
            bundle = Path(work)
            paths = ("app/restore.json", "system/user-unit-properties.txt", "audio/pw-dump.json")
            state_path, units_path, audio_path = (bundle / name for name in paths)
            for path in (state_path, units_path, audio_path):
                path.parent.mkdir()
            state_path.write_text('{"version":1,"vad":[23,500]}')
            units_path.write_text("Id=pipewire.socket\nLoadState=loaded\nActiveState=active\n")
            audio_path.write_text(json.dumps([metadata("default", {"default.configured.audio.sink": {"name": "speakers"}})]))
            (bundle / "manifest.json").write_text(json.dumps({
                "collected_at": "2026-12-23T20:04:08.873588+00:00",
                "commands": {name: {"exit": 0} for name in paths[1:]},
            }))
            baseline = check_clean.read_baseline(state_path)
        self.assertEqual(baseline["state"]["vad"], [23, 500])
        self.assertEqual(baseline["units"]["pipewire.socket"]["ActiveState"], "active")
        self.assertEqual(baseline["defaults"], {"default.configured.audio.sink": {"name": "speakers"}})
        self.assertEqual(baseline["since"], "2026-12-23 20:04:08 UTC")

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
              patch.object(check_frame_clean.uninstall, "unit_status",
                           return_value={"LoadState": "loaded", "ActiveState": "active", "MainPID": "123"}),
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

    def test_live_graph_probes_skip_a_stopped_service(self):
        active = {"LoadState": "loaded", "ActiveState": "active", "MainPID": "123"}
        inactive = {"LoadState": "loaded", "ActiveState": "inactive", "MainPID": "0"}
        module = check_frame_clean
        with (patch.object(module, "STOCK_TRACKER", Path(__file__)),
              patch.object(module.uninstall, "unit_status", side_effect=[active, active, inactive]),
              patch.object(shared, "graph", return_value=[]) as graph,
              patch.object(module, "manager_graph") as manager):
            audit = module.Audit()
            self.assertIsNone(module.inspect_audio(audit))
            graph.assert_called_once()
            manager.assert_not_called()
            self.assertTrue(any("Skipped PipeWire manager graph check" in item for item in audit.unknown))
        with (patch.object(module, "STOCK_TRACKER", Path(__file__)),
              patch.object(module.uninstall, "unit_status", return_value=inactive),
              patch.object(shared, "graph") as graph):
            audit = module.Audit()
            self.assertIsNone(module.inspect_audio(audit))
            graph.assert_not_called()
            self.assertTrue(any("Skipped live audio graph check" in item for item in audit.unknown))

    def test_audio_stability_detects_a_changed_systemd_invocation(self):
        audit = check_frame_clean.Audit()
        before = {"ActiveState": "active", "MainPID": "123", "InvocationID": "first"}
        with patch.object(check_frame_clean, "unit_properties", return_value={**before, "InvocationID": "second"}):
            check_frame_clean.confirm_audio_stability(audit, {"pipewire.service": before})
        self.assertTrue(any("changed state or restarted" in item for item in audit.unknown))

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
