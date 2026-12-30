#!/usr/bin/env python3
"""Host-mode smoke tests for the GEC6818 smart-home panel.

Usage:
    python3 tools/smoke_test.py ./smarthome_host
    python3 tools/smoke_test.py ./smarthome_host.arm --qemu /path/to/qemu-arm
    # blue-board fallback build: --raw-w 800 --raw-h 480

The tests replay taps and a slider drag through the real touch.c parser
(using the evdev format) and inspect the STATE JSON printed by SH_HOST_TEST.
The host binary exits on EOF, so each gesture prefix is replayed in a fresh
process; the state after every gesture is therefore checked deterministically.
No framebuffer, touch device or board is required.
"""
import argparse
import json
import os
import struct
import subprocess
import sys
import tempfile

RAW_W = 1024
RAW_H = 600

ARGS = None
EV_SIZE = 24


def ev(t, c, v):
    if EV_SIZE == 16:
        return struct.pack("=llHHi", 0, 0, t, c, v)
    return struct.pack("=qqHHi", 0, 0, t, c, v)


def gesture(sx, sy, ex=None, ey=None):
    """Tap (sx,sy) or drag (sx,sy)->(ex,ey). Screen pixels, 800x480."""
    if ex is None:
        ex, ey = sx, sy
    rx1 = int(round(sx * RAW_W / 800))
    ry1 = int(round(sy * RAW_H / 480))
    rx2 = int(round(ex * RAW_W / 800))
    ry2 = int(round(ey * RAW_H / 480))
    return (ev(3, 0, rx1) + ev(3, 1, ry1) + ev(1, 330, 1) +
            ev(0, 0, 0) + ev(3, 0, rx2) + ev(3, 1, ry2) + ev(0, 0, 0) +
            ev(1, 330, 0) + ev(0, 0, 0))


def tap(x, y):
    return gesture(x, y)


def drag(x1, y1, x2, y2):
    return gesture(x1, y1, x2, y2)


def run(events, fake_time="09:41:00", extra_env=None):
    with tempfile.TemporaryDirectory(prefix="sh_smoke_") as tmp:
        ev_path = os.path.join(tmp, "events.bin")
        with open(ev_path, "wb") as fp:
            fp.write(b"".join(events))
        env = os.environ.copy()
        env.update({
            "SH_ANIM": "0",
            "SH_HW": "0",
            "SH_TOUCH_DEV": ev_path,
            "SH_FAKE_TIME": fake_time,
            "SH_FAKE_DATE": "12月17日 周四",
        })
        if extra_env:
            env.update(extra_env)
        cmd = [ARGS.binary]
        if ARGS.qemu:
            cmd = [ARGS.qemu, ARGS.binary]
        proc = subprocess.run(cmd, env=env, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True,
                              encoding="utf-8", errors="replace", timeout=20)
    if proc.returncode != 0:
        raise AssertionError("exit %d\nstdout:\n%s\nstderr:\n%s" %
                             (proc.returncode, proc.stdout, proc.stderr))
    states = []
    for line in proc.stdout.splitlines():
        if line.startswith("STATE "):
            states.append(json.loads(line[6:]))
    if not states:
        raise AssertionError("no STATE output:\n" + proc.stdout + proc.stderr)
    return states, states[-1]


def replay(events):
    """Final state after each gesture prefix, including the empty prefix."""
    return [run(events[:n])[1] for n in range(len(events) + 1)]


def room(state, idx):
    return state["rooms"][idx]


def require(cond, message):
    if not cond:
        raise AssertionError(message)


def ordered(states, predicates, label):
    pos = 0
    for idx, pred in enumerate(predicates):
        while pos < len(states) and not pred(states[pos]):
            pos += 1
        if pos >= len(states):
            raise AssertionError("%s: step %d not reached" % (label, idx + 1))
        pos += 1


def check_initial():
    states, st = run([])
    require(st["page"] == 0 and st["room"] == 0 and st["bell"] == 0,
            "initial page/room/bell")
    require(room(st, 0) == {"light": 1, "ac": 1, "mode": 0, "temp": 26,
                            "fan": 1, "exhaust": 0, "curtain": 50},
            "living room initial state")
    require(room(st, 1) == {"light": 0, "ac": 0, "mode": 0, "temp": 26,
                            "fan": 0, "exhaust": 0, "curtain": 100},
            "bedroom initial state")
    require(room(st, 2)["light"] == 0 and room(st, 2)["exhaust"] == 0,
            "kitchen initial state")
    require(room(st, 3)["light"] == 0 and room(st, 3)["exhaust"] == 0,
            "bathroom initial state")


def check_room_light_and_back():
    seq = [tap(150, 170), tap(400, 130), tap(400, 130), tap(40, 30)]
    states = replay(seq)
    ordered(states, [
        lambda s: s["page"] == 1 and s["room"] == 0,
        lambda s: s["page"] == 1 and room(s, 0)["light"] == 0,
        lambda s: s["page"] == 1 and room(s, 0)["light"] == 1,
        lambda s: s["page"] == 0,
    ], "room/light")
    require(states[-1]["page"] == 0 and room(states[-1], 0)["light"] == 1,
            "final page/light after back")


def check_ac_controls():
    seq = [
        tap(150, 170), tap(200, 300),   # living -> AC page
        tap(296, 328),                  # 26 -> 27
        tap(592, 236), tap(708, 324),   # heat, high fan
        tap(592, 140),                  # power off
        tap(296, 328), tap(708, 236), tap(476, 324),  # all rejected
        tap(592, 140),                  # power on
        tap(708, 236), tap(476, 324),   # fan mode, low fan
        tap(296, 328),                  # fan mode rejects temperature
        tap(592, 236), tap(708, 324),   # heat, high fan
        tap(104, 328), tap(296, 328), tap(296, 328),  # 28 -> 27 -> 28
        tap(40, 30), tap(40, 30),       # back to home
    ]
    states = replay(seq)
    ordered(states, [
        lambda s: s["page"] == 2 and room(s, 0)["ac"] == 1 and
        room(s, 0)["temp"] == 27,
        lambda s: s["page"] == 2 and room(s, 0)["mode"] == 1 and
        room(s, 0)["fan"] == 2,
        lambda s: s["page"] == 2 and room(s, 0)["ac"] == 0,
        lambda s: s["page"] == 2 and "请先开启空调" in s["toast"] and
        room(s, 0)["temp"] == 27,
        lambda s: s["page"] == 2 and room(s, 0)["ac"] == 1,
        lambda s: s["page"] == 2 and room(s, 0)["mode"] == 2,
        lambda s: s["page"] == 2 and "送风模式" in s["toast"] and
        room(s, 0)["temp"] == 27,
        lambda s: s["page"] == 2 and room(s, 0)["temp"] == 28,
        lambda s: s["page"] == 0,
    ], "AC controls")
    st = states[-1]
    require(st["page"] == 0, "AC final page")
    require(room(st, 0)["ac"] == 1 and room(st, 0)["mode"] == 1 and
            room(st, 0)["temp"] == 28 and room(st, 0)["fan"] == 2,
            "AC final state")


def check_curtain_controls():
    seq = [
        tap(150, 170), tap(600, 300),   # living -> curtain page
        tap(416, 320),                  # full open 0
        tap(552, 320),                  # half 50
        tap(688, 320),                  # full closed 100
        tap(552, 320),                  # half 50
        drag(452, 232, 652, 232),       # 25% -> 75%
        tap(40, 30), tap(40, 30),       # back to home
    ]
    states = replay(seq)
    ordered(states, [
        lambda s: s["page"] == 3 and s["room"] == 0 and
        room(s, 0)["curtain"] == 0,
        lambda s: s["page"] == 3 and room(s, 0)["curtain"] == 50,
        lambda s: s["page"] == 3 and room(s, 0)["curtain"] == 100,
        lambda s: s["page"] == 3 and "窗帘关闭程度 75%" in s["toast"] and
        room(s, 0)["curtain"] == 75,
        lambda s: s["page"] == 0,
    ], "curtain controls")
    st = states[-1]
    require(st["page"] == 0 and room(st, 0)["curtain"] == 75,
            "curtain final state")
    require(room(st, 1)["curtain"] == 100, "bedroom curtain untouched")


def check_scenes():
    seq = [tap(676, 389), tap(676, 433)]
    states = replay(seq)
    ordered(states, [
        lambda s: s["page"] == 0 and "离家模式" in s["toast"] and
        room(s, 0)["light"] == 0 and room(s, 0)["ac"] == 0 and
        room(s, 0)["exhaust"] == 0 and room(s, 0)["curtain"] == 100 and
        room(s, 1)["light"] == 0 and room(s, 1)["ac"] == 0 and
        room(s, 1)["curtain"] == 100,
        lambda s: s["page"] == 0 and "睡眠模式" in s["toast"] and
        room(s, 0)["light"] == 0 and room(s, 0)["ac"] == 0 and
        room(s, 0)["curtain"] == 100 and room(s, 1)["light"] == 0 and
        room(s, 1)["ac"] == 1 and room(s, 1)["mode"] == 0 and
        room(s, 1)["temp"] == 26 and room(s, 1)["fan"] == 0,
    ], "scenes")
    st = states[-1]
    require(st["page"] == 0 and "回家模式" not in st["toast"],
            "home mode should be removed")
    # The first scene button is now 离家模式, not 回家模式.
    states, st = run([tap(676, 389)], fake_time="09:41:00")
    require("离家模式" in st["toast"] and room(st, 0)["ac"] == 0,
            "first scene should be leave mode")
    # The removed home-mode schedule must not reappear at night.
    states, st = run([tap(676, 389)], fake_time="20:00:00")
    require("回家模式" not in st["toast"] and room(st, 0)["light"] == 0 and
            room(st, 0)["curtain"] == 100, "leave mode at night")


def check_kitchen_bath_doorbell():
    seq = [
        tap(154, 370), tap(200, 300), tap(40, 30),  # kitchen exhaust
        tap(430, 370), tap(200, 300), tap(40, 30),  # bathroom exhaust
        tap(676, 276),                              # doorbell on
        tap(400, 300),                              # tap closes bell
    ]
    states = replay(seq)
    ordered(states, [
        lambda s: s["page"] == 1 and s["room"] == 2 and
        room(s, 2)["exhaust"] == 1,
        lambda s: s["page"] == 1 and s["room"] == 3 and
        room(s, 3)["exhaust"] == 1,
        lambda s: s["page"] == 0 and s["bell"] == 1,
        lambda s: s["page"] == 0 and s["bell"] == 0,
    ], "kitchen/bath/bell")
    st = states[-1]
    require(st["page"] == 0 and st["bell"] == 0, "bell should be closed")
    require(room(st, 2)["exhaust"] == 1 and room(st, 3)["exhaust"] == 1,
            "exhaust final state")


def check_bedroom_initial_ac_off():
    seq = [
        tap(430, 170), tap(200, 300),   # bedroom -> AC page
        tap(296, 328),                  # rejected: AC is off
        tap(592, 140),                  # power on
        tap(592, 236),                  # heat
        tap(296, 328),                  # 27
        tap(40, 30), tap(40, 30),
    ]
    states = replay(seq)
    ordered(states, [
        lambda s: s["page"] == 2 and s["room"] == 1 and
        room(s, 1)["ac"] == 0,
        lambda s: s["page"] == 2 and "请先开启空调" in s["toast"] and
        room(s, 1)["ac"] == 0,
        lambda s: s["page"] == 2 and room(s, 1)["ac"] == 1 and
        room(s, 1)["mode"] == 1 and room(s, 1)["temp"] == 27,
        lambda s: s["page"] == 0,
    ], "bedroom AC")
    st = states[-1]
    require(room(st, 1)["ac"] == 1 and room(st, 1)["temp"] == 27,
            "bedroom AC final state")


TESTS = [
    check_initial,
    check_room_light_and_back,
    check_ac_controls,
    check_curtain_controls,
    check_scenes,
    check_kitchen_bath_doorbell,
    check_bedroom_initial_ac_off,
]


def detect_event_size(binary):
    """32-bit ARM uses a 16-byte struct input_event; x86-64 uses 24."""
    try:
        with open(binary, "rb") as fp:
            head = fp.read(5)
        if len(head) == 5 and head[:4] == b"\x7fELF":
            return 16 if head[4] == 1 else 24
    except OSError:
        pass
    return 24


def main():
    global ARGS, EV_SIZE, RAW_W, RAW_H
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary",
                        help="path to smarthome_host or an ARM host-test build")
    parser.add_argument("--qemu", help="optional qemu-arm prefix for an ARM binary")
    parser.add_argument("--event-size", type=int, choices=(16, 24),
                        help="override struct input_event size")
    parser.add_argument("--raw-w", type=int, default=1024,
                        help="touch raw X maximum + 1 (default 1024)")
    parser.add_argument("--raw-h", type=int, default=600,
                        help="touch raw Y maximum + 1 (default 600)")
    ARGS = parser.parse_args()
    if ARGS.qemu:
        ARGS.qemu = os.path.abspath(ARGS.qemu)
    RAW_W = ARGS.raw_w
    RAW_H = ARGS.raw_h
    EV_SIZE = ARGS.event_size or detect_event_size(ARGS.binary)
    print("binary=%s event_size=%d" % (ARGS.binary, EV_SIZE))
    failures = 0
    for test in TESTS:
        try:
            test()
            print("PASS", test.__name__)
        except AssertionError as exc:
            failures += 1
            print("FAIL", test.__name__, "-", exc)
    print("%d tests, %d failed" % (len(TESTS), failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
