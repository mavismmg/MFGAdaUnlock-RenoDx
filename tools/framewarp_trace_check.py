# SPDX-License-Identifier: MIT
"""1.13.0 (Frame Warp): a summary of [FrameWarp] TraceCsv's MFGUnlock-FrameWarp-trace.csv.

    python tools/framewarp_trace_check.py <trace.csv>

What it says, for the presents in the order they came:
- what happened to them (warped, still, failed, paused) and why the failed failed;
- how far past its camera each was turned (target - drawn), and how much of that the game's own newer cameras
  covered (game_ms) and the mouse the rest (mouse_ms);
- steps back: a warped present turned to an earlier moment than the warped one before (a judder in a turn);
- the turn's change from one warped present to the next (degrees), its median and its 99th percentile."""
import csv
import statistics
import sys
from collections import Counter


def main(path):
    # The last row is cut short when the game quit with it still in the buffer.
    rows = [r for r in csv.DictReader(open(path, encoding="utf-8")) if r.get("why") is not None]
    if not rows:
        print("no rows")
        return 1
    outcomes = Counter(r["outcome"] for r in rows)
    whys = Counter(r["why"] for r in rows if r["outcome"] == "failed")
    print("%d presents: %s" % (len(rows), ", ".join("%s %d" % kv for kv in outcomes.most_common())))
    if whys:
        print("failed because: " + "; ".join("%s %d" % kv for kv in whys.most_common()))
    warped = [r for r in rows if r["outcome"] == "warped"]
    if not warped:
        return 0
    ahead = [(float(r["target_us"]) - float(r["drawn_us"])) / 1000 for r in warped]
    game = [float(r["game_ms"]) for r in warped]
    mouse = [float(r["mouse_ms"]) for r in warped]
    print("turned past its camera: median %.1f ms (game's cameras %.1f ms, mouse %.1f ms)" %
          (statistics.median(ahead), statistics.median(game), statistics.median(mouse)))
    blind = sum(1 for r in warped if float(r["game_ms"]) == 0 and float(r["mouse_ms"]) == 0)
    print("warped with nothing to turn to (neither the game's cameras nor the mouse): %d" % blind)
    back = 0
    jumps = []
    for a, b in zip(warped, warped[1:]):
        if float(b["target_us"]) < float(a["target_us"]) - 100:
            back += 1
        jumps.append(((float(b["heading_deg"]) - float(a["heading_deg"])) ** 2 +
                      (float(b["pitch_deg"]) - float(a["pitch_deg"])) ** 2) ** 0.5)
    print("steps back in time: %d of %d (%.2f%%)" % (back, len(warped) - 1, 100.0 * back / max(1, len(warped) - 1)))
    jumps.sort()
    print("turn change from one warped present to the next: median %.3f deg, 99th percentile %.3f deg" %
          (jumps[len(jumps) // 2], jumps[min(len(jumps) - 1, int(len(jumps) * 0.99))]))
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    sys.exit(main(sys.argv[1]))
