import json
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import patch

from scripts import collect_frame_logs, logs


class DiagnosticBundleTests(unittest.TestCase):
    def fetch_bundle(self, directory, events, journal_result, graph=b"[]", graph_result=None):
        def write_bundle(argv, *, input, stdout, check):
            self.assertEqual(argv[0], "ssh")
            self.assertIn(b"diagnostics/events.txt", input)
            with tarfile.open(fileobj=stdout, mode="w|gz") as archive:
                bundle = collect_frame_logs.Bundle(archive)
                bundle.add(logs.EVENTS, events)
                bundle.add("audio/pw-dump.json", graph)
                bundle.add("system/user-unit-properties.txt",
                           b"Id=wireplumber.service\nActiveState=active\nNRestarts=2\n")
                bundle.add("recordings/voice-clip.wav", b"RIFF")
                bundle.report["recordings"] = 1
                bundle.report["commands"].update({
                    logs.EVENTS: journal_result,
                    "audio/pw-dump.json": graph_result or {"exit": 0},
                })
                bundle.add("manifest.json", json.dumps(bundle.report).encode())

        with patch.object(logs.subprocess, "run", side_effect=write_bundle):
            return logs.fetch("192.0.2.1", directory)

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

    def test_unavailable_journal_and_graph_leave_bundle_collectable(self):
        with tempfile.TemporaryDirectory() as directory:
            destination, manifest, summary = self.fetch_bundle(
                Path(directory), b"", {"exit": 1}, graph_result={"error": "Timed out"})
            self.assertEqual(summary["journal_query"]["exit"], 1)
            self.assertIsNone(summary["live_snapshot"]["tracker_ready_property_observed"])
            self.assertEqual(summary["events_observed"], 0)
            self.assertEqual(manifest["recordings"], 1)
            self.assertTrue((destination / "diagnostics/summary.json").is_file())
