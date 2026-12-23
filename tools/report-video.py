"""Summarize one continuous playback in a client's runtime.log (RM_VIDEO_RENDER_LOG=1)."""
import argparse
import math
import re
import statistics
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FIELDS = re.compile(r"(\w+)=(-?\d+)(?=\s|$)")


def latest_log():
    dirs = [ROOT, ROOT / "build/release/Release"]
    logs = (path for base in dirs for path in base.glob("tmp/runtime_*/runtime.log"))
    return max(logs, key=lambda p: p.stat().st_mtime, default=None)


def summarize(path):
    times, latency = [], []
    skipped = resets = drops = queue_drops = 0
    first = last = None
    with path.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "[VideoPerf]" in line:
                sample = dict(FIELDS.findall(line))
                skipped += int(sample.get("skipped", 0))
                resets += int(sample.get("resets", 0))
                queue_drops = max(queue_drops, int(sample.get("queue_drops", 0)))
            elif " INFO RM26_VIDEO_FRAME_TIMING " in line and "stage=render " in line:
                frame = dict(FIELDS.findall(line))
                if "mono_ms" not in frame or "frame_id" not in frame:
                    continue
                times.append(int(frame["mono_ms"]))
                if first is None:
                    first = frame["frame_id"]
                last = frame["frame_id"]
                drops = int(frame.get("dropped_frames", 0))
                delay = int(frame.get("first_packet_to_render_ms", -1))
                if delay >= 0:
                    latency.append(delay)
    if len(times) < 2 or times[-1] <= times[0]:
        raise SystemExit("Need two or more render samples. Enable RM_VIDEO_RENDER_LOG=1 before launch.")
    gaps = [b - a for a, b in zip(times, times[1:])]
    seconds = (times[-1] - times[0]) / 1000
    print(f"Log: {path}")
    print(f"Frames: {len(times)} (first ID {first}, last ID {last}), span={seconds:.3f}s, "
          f"paint_fps={len(gaps)/seconds:.2f}")
    print(f"ui_drops={drops} skipped={skipped} queue_drops={queue_drops} resets={resets}")
    print(f"Gap: >40ms={sum(g > 40 for g in gaps)} >80ms={sum(g > 80 for g in gaps)} "
          f"max={max(gaps)}ms")
    if latency:
        p95 = sorted(latency)[math.ceil(.95 * len(latency)) - 1]
        print(f"First packet to render: mean={statistics.mean(latency):.2f}ms p95={p95}ms")
    print("One run per log. Includes pauses. Render submission is not monitor refresh.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, nargs="?", help="default: latest client runtime.log")
    path = parser.parse_args().log or latest_log()
    if not path or not path.is_file():
        parser.error("No runtime.log found. Pass its full path.")
    summarize(path)
