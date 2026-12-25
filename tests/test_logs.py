import io
import json
import subprocess
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import Mock, patch

from scripts import collect_frame_logs, logs


class DiagnosticBundleTests(unittest.TestCase):
    def test_audio_resources_use_active_unit_paths_and_skip_unrelated_services(self):
        bundle = Mock()
        collect_frame_logs.collect_resources(bundle, (
            b"Id=frame-mic-tuner-denoise.service\nMainPID=1995\nControlGroup=/session.slice/mic.service\n\n"
            b"Id=pipewire.service\nMainPID=0\nControlGroup=\n\n"
            b"Id=wireplumber.service\nMainPID=0\nControlGroup=/../../etc\n\n"
            b"Id=unrelated.service\nMainPID=21\nControlGroup=/other\n"))
        self.assertIn("frame-mic-audio", " ".join(bundle.command.call_args.args[1]))
        paths = {str(call.args[1]) for call in bundle.copy.call_args_list}
        self.assertIn("/proc/1995/oom_score_adj", paths)
        self.assertIn("/sys/fs/cgroup/session.slice/mic.service/memory.events", paths)
        self.assertIn("/sys/fs/cgroup/session.slice/mic.service/cpu.stat", paths)
        self.assertFalse(any("/proc/0/" in p or ".." in p or "/other/" in p or "/proc/21/" in p for p in paths))

    def fetch_bundle(self, directory, events, journal_result, graph=b"[]", graph_result=None, live_seconds=0):
        def write_bundle(argv, *, input, stdout, check):
            self.assertEqual(argv[0], "ssh")
            self.assertTrue(argv[-1].endswith(f"python3 -B - {live_seconds}"))
            self.assertIn(b"diagnostics/events.txt", input)
            with tarfile.open(fileobj=stdout, mode="w|gz") as archive:
                bundle = collect_frame_logs.Bundle(archive)
                bundle.add(logs.EVENTS, events)
                bundle.add("audio/pw-dump.json", graph)
                bundle.add("system/user-unit-properties.txt",
                           b"Id=wireplumber.service\nActiveState=active\nNRestarts=2\n")
                bundle.add("recordings/voice-clip.wav", b"RIFF")
                bundle.report["recordings"] = 1
                if live_seconds:
                    bundle.report["audio_trace"] = {"requested_seconds": live_seconds, "samples_with_capture": 1}
                bundle.report["commands"].update({
                    logs.EVENTS: journal_result,
                    "audio/pw-dump.json": graph_result or {"exit": 0},
                })
                bundle.add("manifest.json", json.dumps(bundle.report).encode())

        with patch.object(logs.subprocess, "run", side_effect=write_bundle):
            return logs.fetch("192.0.2.1", directory, live_seconds)

    def test_recovery_keeps_earlier_warning_and_wav(self):
        events = (
            b"2026-12-24T06:11:27.733313+08:00 frame wireplumber[100]: "
            b"frame-mic-diag level=notice event=route.verified bypass=false\n"
            b"2026-12-23T22:00:00.000000Z frame wireplumber[100]: "
            b"frame-mic-diag level=warning event=route.verified bypass=true reason=link_failed\n"
            b"2026-12-24T05:50:36.715112+08:00 frame wireplumber[100]: "
            b"frame-mic-diag level=warning event=route.verified bypass=true reason=nodes_unavailable\n"
        )
        graph = b'[{"type":"PipeWire:Interface:Client","info":{"props":{"frame-mic.tracker-ready":"true"}}}]'
        with tempfile.TemporaryDirectory() as directory:
            destination, manifest, summary = self.fetch_bundle(Path(directory), events, {"exit": 0}, graph)
            self.assertEqual(manifest["recordings"], 1)
            self.assertEqual((destination / "recordings/voice-clip.wav").read_bytes(), b"RIFF")
            self.assertEqual((destination / logs.EVENTS).read_bytes(), events)
            self.assertEqual(summary["warnings_observed"], 2)
            route = summary["events"]["route.verified"]
            self.assertEqual(route["observed"], 3)
            self.assertIn("reason=link_failed", route["latest_warning"])
            self.assertIn("bypass=false", route["latest"])
            self.assertTrue(summary["live_snapshot"]["tracker_ready_property_observed"])
            self.assertEqual(summary["live_snapshot"]["user_units"]["wireplumber.service"]["NRestarts"], "2")

    def test_live_request_and_summary(self):
        with tempfile.TemporaryDirectory() as directory:
            _, _, summary = self.fetch_bundle(Path(directory), b"", {"exit": 0}, live_seconds=20)
        self.assertEqual(summary["audio_trace"], {"requested_seconds": 20, "samples_with_capture": 1})

    def test_live_trace_keeps_active_capture_identity_and_audio_journal(self):
        def node(node_id, name, media_class, state, **props):
            return {"id": node_id, "type": "PipeWire:Interface:Node", "info": {"state": state, "props": {
                "node.name": name, "media.class": media_class, "object.serial": 100 + node_id, **props}}}

        graph = [
            node(1, "frame_mic_xiphrnn_source", "Audio/Source", "running"),
            node(2, "frame-mic-tuner-record", "Stream/Input/Audio", "running"),
            node(3, "frame_mic_xiphrnn_capture", "Stream/Input/Audio", "running", **{"node.virtual": "true"}),
            node(4, "paused-recorder", "Stream/Input/Audio", "suspended"),
            {"type": "PipeWire:Interface:Link", "info": {"state": "active", "input-node-id": 2, "output-node-id": 1}},
            {"type": "PipeWire:Interface:Link", "info": {"state": "paused", "input-node-id": 4, "output-node-id": 1}},
            {"type": "PipeWire:Interface:Metadata", "props": {"metadata.name": "default"},
             "metadata": [{"key": "default.audio.source", "value": {"name": "frame_mic_xiphrnn_source"}}]},
            {"type": "PipeWire:Interface:Metadata", "props": {"metadata.name": "sm-settings"},
             "metadata": [{"key": "frame-mic.noise-mode", "value": 5}]},
        ]
        archive_data = io.BytesIO()
        with tarfile.open(fileobj=archive_data, mode="w:gz") as archive:
            bundle = collect_frame_logs.Bundle(archive)
            with patch.object(collect_frame_logs, "run_live_profiler", return_value=({"samples": 2}, b"pw-top")), \
                    patch.object(collect_frame_logs.subprocess, "run", side_effect=[
                        subprocess.CompletedProcess(["pw-dump"], 0, json.dumps(graph).encode(), b""),
                        subprocess.CompletedProcess(["journalctl"], 0, b"out of buffers", b""),
                    ]) as run:
                collect_frame_logs.collect_live_audio(bundle, 1)
                journal_args = run.call_args.args[0]
                self.assertIn("wireplumber.service", journal_args)
                self.assertTrue(any(arg.startswith("--since=") for arg in journal_args))
                self.assertTrue(any(arg.startswith("--until=") for arg in journal_args))

        archive_data.seek(0)
        with tarfile.open(fileobj=archive_data, mode="r:gz") as archive:
            timeline = json.load(archive.extractfile("audio/live/timeline.json"))
            self.assertEqual(timeline["samples_with_capture"], 1)
            self.assertEqual(timeline["profile_samples"], 2)
            sample = timeline["samples"][0]
            self.assertEqual(json.load(archive.extractfile(sample["file"])), graph)
            self.assertEqual(archive.extractfile("audio/live/journal.txt").read(), b"out of buffers")
            observed = sample["graph"]
            self.assertEqual(observed["defaults"]["default.audio.source"]["name"], "frame_mic_xiphrnn_source")
            self.assertEqual(observed["settings"], {"frame-mic.noise-mode": 5})
            self.assertEqual(observed["capture_streams"], [
                {"id": 2, "serial": 102, "name": "frame-mic-tuner-record",
                 "inputs": [{"id": 1, "serial": 101, "name": "frame_mic_xiphrnn_source"}]},
            ])

    def test_profiler_adds_timestamps_without_dropping_raw_counters(self):
        header = b"S   ID  QUANT   RATE    WAIT    BUSY   W/Q   B/Q  ERR FORMAT NAME\n"
        sample = b"R   12    480  48000  0.1us   0.1us  0.01  0.01    2 F32P 1 48000 fixture\n"
        with patch.object(collect_frame_logs.subprocess, "Popen") as profiler:
            child = profiler.return_value.__enter__.return_value
            child.stdout = io.BytesIO(header + sample + header + sample)
            child.wait.return_value = 0
            result, output = collect_frame_logs.run_live_profiler(20)
        self.assertEqual(result["samples"], 2)
        self.assertEqual(result["exit"], 0)
        self.assertEqual(output.count(sample), 2)
        self.assertEqual(output.count(b"# "), 2)
        self.assertIn("20s", profiler.call_args.args[0])

    def test_unavailable_journal_and_graph_leave_bundle_collectable(self):
        with tempfile.TemporaryDirectory() as directory:
            destination, manifest, summary = self.fetch_bundle(
                Path(directory), b"", {"exit": 1}, graph_result={"error": "Timed out"})
            self.assertEqual(summary["journal_query"]["exit"], 1)
            self.assertIsNone(summary["live_snapshot"]["tracker_ready_property_observed"])
            self.assertEqual(summary["events_observed"], 0)
            self.assertEqual(manifest["recordings"], 1)
            self.assertTrue((destination / "diagnostics/summary.json").is_file())
