#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check paired per-hop timing from fft-v3-benchmark. Python 3, standard library only."""

import csv
import math
import random
from statistics import median
import sys

SCENES = ("fan", "mouth_fan", "voice_pops", "voice_purifier", "whisper_fan", "white_noise")
ROTOR_SCENES = ("rotor_fixed", "rotor_drift")
VERSIONS = ("v3", "v2", "candidate")
LIMITS = {"mean_us": 3, "p99_us": 5, "worst_us": 10, "ms_per_audio_second": 3}
ROUNDS = 15


def read_runs(file, scenes=SCENES):
    rows = {}
    for row in csv.DictReader(file):
        scene, run, version = row["scene"], int(row["run"]), row["version"]
        key = scene, run, version
        if (scene not in scenes or run not in range(ROUNDS) or version not in VERSIONS
                or key in rows or int(row["hop"]) != 512):
            raise ValueError(f"Invalid or duplicate measurement {key}")
        times = {metric: float(row[metric]) for metric in LIMITS}
        if not all(math.isfinite(x) and x > 0 for x in times.values()):
            raise ValueError(f"Invalid time for {key}")
        rows[key] = times
    if len(rows) != len(scenes) * len(VERSIONS) * ROUNDS:
        raise ValueError("Incomplete timing run")
    return rows


def summarize(rows, output, scenes=SCENES):
    rng = random.Random(94177)
    # Resample matched rounds within each scene. Do not pair individual hops
    # from different runs or treat the six scenarios as interchangeable.
    draws = [rng.choices(range(ROUNDS), k=ROUNDS) for _ in range(10000)]
    writer = csv.writer(output)
    writer.writerow(["scene", "metric", *VERSIONS, "change_pct", "lower95", "upper95", "limit_pct", "pass"])
    passed = True
    for scene in scenes:
        for metric, limit in LIMITS.items():
            original, frozen, candidate = [
                [rows[scene, i, version][metric] for i in range(ROUNDS)] for version in VERSIONS
            ]
            changes = [100 * (new - old) / old for old, new in zip(original, candidate)]
            estimates = sorted(median(changes[i] for i in draw) for draw in draws)
            low, high = estimates[249], estimates[9750]
            passed &= high <= limit
            writer.writerow([scene, metric, median(original), median(frozen), median(candidate),
                             round(median(changes), 4), round(low, 4), round(high, 4), limit, high <= limit])
    return passed


if __name__ == "__main__":
    try:
        if sys.argv[1:] not in ([], ["--rotor"]):
            raise ValueError("Usage: fft_v3_timing.py [--rotor] < timing.csv")
        scenes = ROTOR_SCENES if sys.argv[1:] else SCENES
        sys.exit(0 if summarize(read_runs(sys.stdin, scenes), sys.stdout, scenes) else 1)
    except (KeyError, ValueError, TypeError, csv.Error) as error:
        print(error, file=sys.stderr)
        sys.exit(2)
