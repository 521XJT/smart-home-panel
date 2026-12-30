#!/usr/bin/env python3
"""Generate an evdev input_event sequence for the smart-home host build.

Usage:
    python3 make_events.py OUT.bin "x,y;x,y;x1,y1,x2,y2"

Coordinates are 800x480 screen pixels.  A point makes a tap; four numbers
make a drag from (x1,y1) to (x2,y2).  The generated input is compatible with
Linux evdev input_event (struct input_event, 24 bytes on 64-bit hosts).
"""
import struct
import sys

RAW_W = 1024
RAW_H = 600


def ev(t, c, v):
    return struct.pack("qqHHi", 0, 0, t, c, v)


def gesture(sx, sy, ex=None, ey=None):
    if ex is None:
        ex, ey = sx, sy
    rx1 = int(round(sx * RAW_W / 800))
    ry1 = int(round(sy * RAW_H / 480))
    rx2 = int(round(ex * RAW_W / 800))
    ry2 = int(round(ey * RAW_H / 480))
    return (ev(3, 0, rx1) + ev(3, 1, ry1) + ev(1, 330, 1) +
            ev(0, 0, 0) + ev(3, 0, rx2) + ev(3, 1, ry2) + ev(0, 0, 0) +
            ev(1, 330, 0) + ev(0, 0, 0))


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        return 1
    out = sys.argv[1]
    data = b""
    for part in sys.argv[2].split(";"):
        nums = [int(float(v)) for v in part.split(",")]
        data += gesture(nums[0], nums[1],
                        nums[2] if len(nums) > 2 else None,
                        nums[3] if len(nums) > 3 else None)
    with open(out, "wb") as fp:
        fp.write(data)
    print(out, len(data))
    return 0


if __name__ == "__main__":
    sys.exit(main())
