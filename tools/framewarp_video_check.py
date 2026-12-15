# SPDX-License-Identifier: MIT
"""1.13.0 (Frame Warp): how a recording moves from one frame to the next (needs opencv-python and numpy).

    python tools/framewarp_video_check.py <video.mp4> [--from N] [--to N]

The middle of the picture (where the HUD rarely is) is matched from each frame to the next by phase correlation:
its sideways and up-down shift in pixels (at 1280x720). It reports:
- steps back: in a steady turn, a frame that moves the other way (frames warped and not by turns, or turned to an
  earlier moment);
- each stretch of a steady turn, its shifts, so a pattern with a real frame's period shows (e.g. 24 24 37).
A recording takes two or three of every present at 60 fps: a 2-2-3 pattern is its sampling, not a judder."""
import sys

import cv2
import numpy as np


def main(argv):
    path = argv[0]
    first = int(argv[argv.index("--from") + 1]) if "--from" in argv else 0
    last = int(argv[argv.index("--to") + 1]) if "--to" in argv else 1 << 30
    cap = cv2.VideoCapture(path)
    print("%d frames at %.2f fps" % (cap.get(cv2.CAP_PROP_FRAME_COUNT), cap.get(cv2.CAP_PROP_FPS)))
    cap.set(cv2.CAP_PROP_POS_FRAMES, first)
    window = cv2.createHanningWindow((640, 200), cv2.CV_32F)
    previous, shifts = None, []
    index = first
    while index <= last:
        ok, image = cap.read()
        if not ok:
            break
        grey = cv2.resize(cv2.cvtColor(image, cv2.COLOR_BGR2GRAY), (1280, 720))[120:320, 320:960].astype(np.float32)
        shifts.append((0.0, 0.0) if previous is None else cv2.phaseCorrelate(previous, grey, window)[0])
        previous = grey
        index += 1
    dx = np.array([s[0] for s in shifts])
    back = [first + i for i in range(2, len(dx) - 1)
            if abs(dx[i - 1]) > 3 and abs(dx[i + 1]) > 3 and np.sign(dx[i]) != np.sign(dx[i - 1])
            and np.sign(dx[i + 1]) == np.sign(dx[i - 1])]
    print("steps back in a turn: %d at frames %s" % (len(back), back[:40]))
    for start in range(0, len(dx) - 24, 24):
        part = dx[start:start + 24]
        if (np.abs(part) > 3).mean() > 0.7:
            print("%6d %s" % (first + start, " ".join("%+.0f" % v for v in part)))
    return 0


if __name__ == "__main__":
    if not sys.argv[1:]:
        print(__doc__)
        sys.exit(2)
    sys.exit(main(sys.argv[1:]))
