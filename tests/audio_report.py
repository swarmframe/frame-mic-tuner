"""Turn completed audio-lab matrix runs into one CSV row per verified recording."""

import csv
import itertools
from pathlib import Path
import re
import sys


def report(log, destination):
    rows = re.findall(r"^PASS host=(\w+) mode=([\w-]+) ec=([01]) agc=([01]) (echo|gain) "
                      r"clip=(\d+) frames=(\d+) zeros=(\d+) peak=([-\d.]+)$", log, re.M)
    hosts = {host for suite, host in (("live", "live"), ("compat", "independent"))
             if f"SUITE {suite}\n" in log}
    if not hosts:
        return
    expected = set(itertools.product(hosts, ("off", "steamos-rnn", "fft-legacy", "fft-v2", "xiphrnn", "fft-v3"),
                                     "01", "01", ("echo", "gain")))
    if len(rows) != len(expected) or {row[:5] for row in rows} != expected:
        raise ValueError(f"Incomplete directional matrix: {len(rows)} rows, expected {len(expected)}")
    with destination.open("w", encoding="utf-8-sig", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["宿主", "降噪模式", "EC 设置", "AGC 设置", "切换项", "录音号", "采样数", "起始零采样数",
                         "峰值 dBFS", "录音 EC", "录音 AGC", "结果"])
        for row in rows:
            # Every PASS includes VoiceClip verification against these two values.
            writer.writerow([*row, row[2], row[3] if row[2] == "1" else "0", "PASS"])
    print(f"{len(rows)} verified recordings: {destination}")


if __name__ == "__main__":
    report(Path(sys.argv[1]).read_text(), Path(sys.argv[2]))
