"""Summarize one continuous playback in a client's runtime.log (RM_VIDEO_RENDER_LOG=1)."""
import argparse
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
    modern = unmatched = 0
    windows = []
    skipped = resets = drops = queue_drops = 0
    first = last = None
    with path.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "[VideoStats]" in line:
                window = dict(re.findall(r"(\w+)=(\S+)", line))
                windows.append(window)
                unmatched += int(window.get("unmatched", 0))
            elif "[VideoPerf]" in line:
                sample = dict(FIELDS.findall(line))
                skipped += int(sample.get("skipped", 0))
                resets += int(sample.get("resets", 0))
                queue_drops = max(queue_drops, int(sample.get("queue_drops", 0)))
            elif (" INFO RM26_VIDEO_FRAME_TIMING " in line or
                  ("QINFO " in line and "RM26_VIDEO_FRAME_TIMING " in line)) and "stage=render " in line:
                frame = dict(FIELDS.findall(line))
                if "mono_ms" not in frame or "frame_id" not in frame:
                    continue
                is_new = int(frame.get("event_version", 2)) >= 3
                modern += int(is_new)
                times.append(int(frame["render_done_mono_us"]) if is_new else int(frame["mono_ms"]) * 1000)
                if first is None:
                    first = frame["frame_id"]
                last = frame["frame_id"]
                drops = int(frame.get("dropped_frames", 0))
                delay = (int(frame.get("first_packet_to_render_us", -1)) if is_new
                         else int(frame.get("first_packet_to_render_ms", -1)) * 1000)
                if delay >= 0:
                    latency.append(delay)
    if windows:
        full = [w for w in windows if w.get("partial") == "0"]
        passed = sum(w.get("latency") == "PASS" for w in full)
        failed = sum(w.get("latency") == "FAIL" for w in full)
        print(f"Full windows: {len(full)} passed={passed} failed={failed} "
              f"unverified={len(full)-passed-failed} partial={len(windows)-len(full)}")
        if not full or passed != len(full):
            print("WARNING: No complete windows or some windows did not pass. Check [VideoStats].")
    if len(times) < 2 or times[-1] <= times[0]:
        raise SystemExit("Need two or more render samples. Enable RM_VIDEO_RENDER_LOG=1 before launch.")
    gaps = [(b - a) / 1000 for a, b in zip(times, times[1:])]
    seconds = (times[-1] - times[0]) / 1_000_000
    print(f"Log: {path}")
    print(f"Frames: {len(times)} (first ID {first}, last ID {last}), span={seconds:.3f}s, "
          f"paint_fps={len(gaps)/seconds:.2f}")
    if windows:
        drops, skipped, queue_drops = (
            sum(int(w.get(k, 0)) for w in windows) for k in ("ui_drops", "skipped", "queue_drops")
        )
    print(f"ui_drops={drops} skipped={skipped} queue_drops={queue_drops} resets={resets}")
    print(f"Gap: >40ms={sum(g > 40 for g in gaps)} >80ms={sum(g > 80 for g in gaps)} "
          f"max={max(gaps)}ms")
    print(f"Valid timing samples: {len(latency)}/{len(times)} unmatched_decoded={unmatched}")
    if latency:
        n = len(latency)
        p95 = sorted(latency)[(95 * n + 99) // 100 - 1]
        ok = sum(latency) <= 40000 * n and p95 <= 40000
        verdict = "PASS" if ok else "FAIL"
        if modern != len(times):
            verdict = "LEGACY"
        elif (n != len(times) or unmatched or not windows or
              sum(int(w.get("presented", 0)) for w in windows) != n or
              sum(int(w.get("samples", 0)) for w in windows) != n):
            verdict = "INCOMPLETE"
        elif not full:
            verdict = "PARTIAL"
        print(f"Full run, first packet to render: mean={statistics.mean(latency)/1000:.3f}ms "
              f"p95={p95/1000:.3f}ms max={max(latency)/1000:.3f}ms "
              f">40ms={sum(t > 40000 for t in latency)} latency={verdict}")
    else:
        print("latency=NO_DATA")
    print("One run per log. Includes pauses. Render submission is not monitor refresh.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, nargs="?", help="default: latest client runtime.log")
    path = parser.parse_args().log or latest_log()
    if not path or not path.is_file():
        parser.error("No runtime.log found. Pass its full path.")
    summarize(path)
