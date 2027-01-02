#!/usr/bin/env python3
"""Compare our media.ko with the SDK's, from outside.

  test_media.py hal.ko sensor.ko ov9732_hw.bin SDK-media.ko OUR-media.ko [seed [rounds]]

Each runs under Unicorn with the same hal.ko and the SDK's sensor.ko in a model
of the camera (machine.py). A round is the streamer's start (streamer.txt), up to
somewhere, and then calls with changed arguments. After every call these have to
agree: what it returned and wrote to the user, the registers and the sensor's
written, the commands the DSP got and the data it starts from. Where the SDK's
crashes, ours may do as it likes. What ours leaves out, and what it refuses on
purpose, is in docs/media.md.

Not compared: the SDK's threads, the /proc files, and what it says in its log.

The SDK's runs twice, with different bytes on the free part of its stack, and
what that changes in what it gives is not compared.

CHIP=GK7101 in the environment makes the camera one with that chip.

With only one media.ko: the scenario alone, and how much of the module it reached.
"""
import os
import random
import struct
import sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../tools'))
from unicorn import UC_HOOK_CODE
from kosim import Bug, Blocked, Later, HEAP, PPM, REGS
from machine import BSB_PHYS, BSB_SIZE, CHIPS, Machine, virt

HERE = os.path.dirname(os.path.abspath(__file__))
ioctl_map = __import__('ioctl-map')
MOTION = 0x8004610B
SKIP = ('VO_', 'VDEC_', 'CAP_CAPTURE_', 'REGION_PM_')     # ours has none of them, but for MOTION
# the SDK's gives the DSP the user's pointer to a table; picks an overlay for the video output
DIFFERENT = (0x40047015, 0xC0046F02)
# what neither libadi nor libimage has a function for; docs/media.md says what it is
LEFT_OUT = (0x654B, 0x40046501, 0x40046516, 0x40047607, 0x400476A1, 0x400476A5, 0x80046D01, 0x40016546, 0x40046500, 0x40046534, 0x40046536, 0x4004654A, 0x4004654C, 0x4004655A, 0x4004655C, 0x4004656F,
            0x400465D3, 0x40046514, 0x40046515, 0x40046516, 0x80046514, 0x8004650E, 0x8004650F, 0x80046547, 0x8004655B,
            0xC0046501, 0x40047647, 0x40047661, 0x40047665, 0x40047671, 0x40047675, 0x80047603, 0x80047650, 0x80047653,
            0x80047672, 0x80047676, 0x800476A3, 0x80046D20, 0x6D28)
OVERLAYS = 0x74744000, 0x74844000       # where the recorded streamer had them
ARG = 0x7E000000
TICKS = {0xC0046540: 4, 0x80046537: 12}     # ioctl: the word of its structure that is one


def scenario(hw):
    calls = []
    for l in open(os.path.join(HERE, 'streamer.txt')):
        if l[0] == '#': continue
        cmd, a = l.split()
        calls.append((int(cmd, 16), int(a[1:], 16) if a[0] == '=' else
                      hw if a == 'sensor' else b'' if a == '-' else bytes.fromhex(a)))
    return calls


# image processing: where a structure has the addresses of tables
TABLES = {0x04: (8, 12), 0x08: (4, 8, 12, 16), 0x0A: (16, 20, 28), 0x0D: (8,), 0x0F: (32, 36, 40, 60, 64, 68), 0x15: (4,), 0x16: (4,), 0x1E: (20,)}


def refused(cmd, arg):
    """What the SDK's takes without a look at it, and ours does not."""
    if cmd == 0x7680 and Machine.chip == CHIPS['GK7101']: return True            # a reset that its DSP does not survive
    if not isinstance(arg, bytes): return False
    word = lambda i: struct.unpack_from('<I', arg.ljust(80, b'\0'), 4 * i)[0]
    if cmd == 0x40047683: return any(word(i) > 2 for i in range(4))             # types
    if cmd == 0x40046921: return word(0) >> 31                                  # the sensor's number
    if cmd == 0x40046528: return word(1) & 0xFF > 2 or word(1) >> 8 & 0xFF > 3   # type and channel
    if cmd == 0x4004768C: return word(10) & 0xFF > 7 or word(10) >> 8 & 0xFF > 7 # grids
    if cmd == 0x4004653A: return not word(2) or word(1) == 256                  # it starts with a GOP of -1 then; 256 is 0 for the DSP
    if cmd == 0x40046548: return word(0) not in (1, 2, 4)                        # says so before or after -EAGAIN; 8: reads too far
    half = lambda o: (word(o // 4) >> o % 4 * 8 & 0xFFFF == 0) != (word((o + 2) // 4) >> (o + 2) % 4 * 8 & 0xFFFF == 0)
    if cmd in (0x40047685, 0x40047691): return half(4)       # a width without a height
    if cmd == 0x40047673: return any(map(half, (0, 4, 8, 12)))
    if cmd >> 8 & 255 == 0x70 and cmd >> 30 == 1:                               # a table in the kernel's memory
        return any(word(i // 4) >> 31 for i in TABLES.get(cmd & 255, ()))
    if cmd == 0x40047687: return any(map(half, (6, 16, 26)))
    if cmd == 0x40046F00:                                                       # a picture in the kernel's memory
        return any(word(2 + 6 * i) & 0xFFFF and word(7 + 6 * i) >> 31 for i in range(3))
    return False


class Side:
    def __init__(self, hal, sensor, media, litter=0):
        self.overlay, self.rated, self.all_rates = OVERLAYS[0], True, False
        self.k = k = Machine([hal, media, sensor])
        k.m.litter = bytes([litter]) * 1024
        self.prepare(k)
        self.source = 0
        k.m.uc.hook_add(UC_HOOK_CODE, self.added, begin=k.m.sym['VI_CORE_Add_Source'], end=k.m.sym['VI_CORE_Add_Source'])
        k.start()
        k.open()
        k.m.call('HAL_DSP_SetFwLoaded')

    def prepare(self, k): pass

    def added(self, uc, at, size, _): self.source = uc.reg_read(REGS[0])

    def tell(self, edits):
        """Have the sensor tell this of itself."""
        m, get = self.k.m, self.source + 104
        sensor = m.r32(get)
        def capability(m, source, p):
            def f():
                r = m.interrupt(sensor, source, p)
                for o, b in edits: m.w(p + o, b)
                return r
            return Later(f)
        m.imports['capability'] = capability
        m.w32(get, m._import('capability'))

    def pointers(self, b):
        """Where a module put things is its own business; what is there is not.
        For each word: its bytes, and what is there if it can be an address, and
        in front of it if that is the last byte of something."""
        out = []
        for i in range(0, len(b) & ~3, 4):
            v = struct.unpack_from('<I', b, i)[0]
            a = virt(v) if v & 0x3FFFFFFF > 0x200000 else 0
            out.append(('word', list(b[i:i + 4]), self.k.m.r(a - 31 if a & 1 else a, 32) if HEAP + 32 <= a < self.k.m.heap - 32 else None))
        return out + list(b[len(b) & ~3:])

    def did(self):
        out = []
        for x in self.k.seen:
            if x[0] == 'command': x = x[0], self.pointers(x[1]), self.tables(x[1])
            elif x[0] == 'mmap' and HEAP <= virt(x[1]) < self.k.m.heap:
                x = x[0], self.k.m.r(virt(x[1]), 32), x[2]
                # ours has the areas of interest in four pieces
                if out and out[-1][:2] == x[:2] and x[2] == 0x20000: x = *x[:2], out.pop()[2] + x[2]
            out.append(x)
        return out

    def tables(self, b):
        """The zoom's command has three, to be compared whole."""
        words = struct.unpack('<32I', b)
        return [self.k.m.r(virt(words[i]), 3072) for i in (2, 3, 19)] if words[0] == 0x2129 else []

    def data(self):
        """What the ARM leaves the DSP at PPM + 0x180000."""
        return self.pointers(self.k.m.r(PPM + 0x180000, 2048))

    def ioctl(self, cmd, arg, frames=30):
        k = self.k
        k.seen.clear(); k.copies.clear()
        a = arg
        if isinstance(arg, bytes):
            a = ARG
            k.user(a, max(len(arg), 4096))
            k.m.w(a, bytes(i * 13 & 255 for i in range(256)) * 16)
            if cmd == 0x40046F00:
                arg = b''.join(struct.pack('<I', v - OVERLAYS[0] + self.overlay if OVERLAYS[0] <= v < OVERLAYS[1] else v)
                               for v, in struct.iter_unpack('<I', arg[:len(arg) & ~3]))
            if cmd == 0x40046538 and not self.all_rates and 0 < struct.unpack_from('<I', arg, 4)[0] < 4:      # see bitrates()
                arg = arg[:4] + bytes(4) + arg[8:]
            k.m.w(a, arg)
        maps = len(k.maps)
        if cmd == 0x40047304: self.rated = False
        try: r = k.ioctl(cmd, a, frames)
        except Blocked: r = 'sleeps'
        except (Bug, RuntimeError, ZeroDivisionError) as x: r = 'crashes: %s' % x
        if cmd == 0x80046D10 and len(k.maps) > maps: self.overlay = k.maps[-1][0]
        wrote = [(d, self.pointers(k.m.r(d, n))) for w, d, n in k.copies if w == 'to']
        # at a rate that is not the sensor's own, the SDK's gets the length of a picture wrong
        if not self.rated and cmd in TICKS and wrote: wrote[0][1][TICKS[cmd]] = 'a time'
        return r, wrote, self.data(), self.did()

    def video(self):
        """Ours: is there a preview, or are there streams? struct media, media.h"""
        return self.k.m.r32(self.k.m.sym['media'] + 12) in (1, 2)

    def event(self, e):
        """One of the board code's: a change of clocks, sleep."""
        k = self.k
        k.seen.clear()
        k.left = 30
        try: r = k.m.call(k.m.r32(k.notifier), k.notifier, e, 0)
        except (Bug, Blocked) as x: r = type(x).__name__
        # ours turns the interrupts off before the sensors and not after, and has not got 24
        return r, [], self.data(), sorted((x for x in self.did() if x[1] != 24), key=str)

    def frames(self, n, limit=0):
        k = self.k
        k.seen.clear()
        k.left = n
        k.dsp.limit = limit
        try:
            for _ in range(n): k.tick()
            k.dsp.limit = 0
        except (Bug, RuntimeError, ZeroDivisionError) as x: return 'crashes: %s' % x, [], [], []
        return 0, [], self.data(), self.did()


# What a changed start can have in the structures: (offset, size, values)
SIZES = (0, 64, 176, 320, 352, 360, 480, 576, 640, 720, 960, 1080, 1088, 1280, 1920, 2048)
BOOL = (0, 1, 1)
PAIRS = [w | h << 16 for w, h in ((0, 0), (320, 180), (320, 240), (480, 272), (640, 360), (640, 352), (704, 576), (1280, 720), (1920, 1080))]
FIELDS = {
    0x40047673: [(i, 2, SIZES) for i in range(0, 16, 2)] + [(i, 1, (0, 1, 2, 3, 4)) for i in (*range(20, 24), *range(36, 40))] +
                [(i, 1, (0, 1, 25, 50, 255)) for i in range(28, 32)] + [(i, 4, SIZES) for i in range(44, 76, 4)] +
                [(i, 1, BOOL) for i in (108, 116, 117, 118, 119, 122, 123, 124, 125, 126, 127, 128)] +
                [(109, 1, (1, 2, 3, 4)), (110, 1, (1, 2, 3, 4)), (121, 1, (0, 1, 2, 3)), (133, 1, BOOL)],
    0x40047683: [(8, 4, (0, 1)), (12, 4, (0, 1)), (4, 4, (0, 1))],
    0x40047687: [(i, 2, SIZES) for i in (0, 2, 6, 8, 10, 12, 16, 18, 20, 22, 26, 28, 30, 32)] +
                [(4, 1, (0, 1, 2)), (14, 1, (0, 1, 2)), (24, 1, (0, 1, 2)), (34, 1, (0, 1, 2)), (36, 1, (0, 1))],
    0x40046528: [(4, 1, (0, 1, 2)), (5, 1, (0, 1, 2, 3)), (6, 1, (0, 1, 2, 3, 4)), (8, 2, SIZES), (10, 2, SIZES), (12, 2, (0, 16, 64)), (14, 2, (0, 8, 16))],
    0x40046533: [(4, 1, (1, 7, 12, 15, 24, 25, 30, 50, 60)), (5, 1, (1, 25, 30, 60, 120))],
    0x4004653F: [(i, 1, (0, 1, 2, 3, 4, 8, 30, 51)) for i in range(4, 16)] + [(i, 4, (64000, 500000, 1600000, 8000000)) for i in (4,)] +
                [(i, 1, (0, 1, 2, 3, 25, 51)) for i in range(52, 168)] + [(59, 1, (0, 1, 2, 3, 4, 5, 6, 7, 16, 20))] * 30 +
                [(44, 1, (1, 2, 4)), (46, 2, (1, 25, 50)), (125, 1, (0, 1))] * 10,
    0x40046538: [(4, 4, (0, 4)), (8, 4, (100000, 1000000, 6000000)), (12, 4, (100000, 1000000)), (16, 4, (2000000, 9000000))],
    0x4004653D: [(4, 1, (1, 2)), (5, 1, (1, 10, 50, 51, 75, 99, 100)), (6, 1, range(8))],
    # calls the streamer's start does not have, or only with zeros: see extra()
    0x40047685: [(0, 4, (1, 2, 4, 8)), (4, 4, PAIRS), (4, 4, PAIRS), (4, 2, SIZES), (6, 2, SIZES), (16, 1, (0, 1, 2))],
    0x40047691: [(0, 4, (2, 4, 8)), (4, 4, PAIRS), (8, 4, PAIRS), (4, 2, SIZES), (6, 2, SIZES), (8, 2, SIZES), (10, 2, SIZES), (12, 2, (0, 2, 32, 101)), (14, 2, (0, 4, 48))],
    0xC0047690: [(0, 4, (1, 2, 3))],
    0x4004768F: [(0, 4, (1, 2, 3)), (4, 4, SIZES), (8, 4, SIZES), (12, 4, (0, 2, 64)), (16, 4, (0, 4, 64))],
    0x4004768C: [(0, 4, (0x10000, 0x14000, 0x20000, 0x38000, 0xC000)), (4, 4, (0x10000, 0x14000, 0x20000, 0x38000, 0xC000)),
                 (8, 4, (0, 0x80000, 0xFFF80000, 0x8000)), (12, 4, (0, 0x40000, 0xFFF00000)), (32, 4, (0, 1, 0x80, 0xFFFF)), (36, 1, range(8)),
                 (37, 1, range(8)), (38, 1, (1, 3, 9, 20, 60, 255)), (38, 1, (1, 3, 9, 20, 60, 255)), (39, 1, (0, 1)), (40, 1, range(6)),
                 (41, 1, range(6)), (42, 1, (1, 3, 9, 20, 60, 255))],
    0x4004653A: [(4, 4, (1, 2, 30, 100, 255)), (8, 4, (0, 1, 2, 5))],
    0x40046544: [(i, 1, (1, 10, 20, 30, 51)) for i in range(4, 10)] + [(i, 1, (1, 4, 10)) for i in (10, 11)] + [(12, 1, range(5)), (13, 1, (0, 1))],
    0x40046548: [(i, 1, (0, 3, 250, 51)) for i in range(4, 16)] + [(16, 1, (0, 1))],
    0x4004654E: [(4, 2, (0, 100, 500)), (6, 2, (0, 7, 500)), (8, 1, (0, 1))],
    0x40046550: [(i, 1, (0, 20, 64, 128)) for i in range(4, 10)] + [(10, 1, (0, 51)), (11, 1, (0, 24)), (12, 1, (0, 12)), (13, 1, (0, 12))],
}
BASE = {0x40046528: struct.pack('<I4B4H', 1, 1, 0, 0, 0, 1280, 720, 0, 0), 0x40047687: bytes.fromhex('0005d0020000800268010005d0020000400168010005d0020000000000000005d00200000000'),
        0x40046533: bytes.fromhex('010000003c3c0000'), 0x4004653D: bytes.fromhex('010000000132000000000000'), 0x40047685: struct.pack('<I8H', 2, 640, 360, 0, 0, 0, 0, 0, 0), 0x40047691: struct.pack('<I8H', 2, 640, 360, 1280, 720, 0, 0, 0, 0),
        0xC0047690: struct.pack('<5I', 1, 0, 0, 0, 0), 0x4004768F: struct.pack('<5I', 1, 1280, 720, 0, 0),
        0x4004768C: struct.pack('<9I8B', 65536, 65536, 0, 0, 0, 0, 0, 0, 0, *bytes(8)),
        0x4004653A: struct.pack('<3I', 1, 50, 1), 0x40046544: struct.pack('<I10B', 1, 10, 50, 20, 50, 20, 50, 1, 4, 2, 0) + bytes(2),
        0x40046548: bytes(20), 0x4004654E: bytes(12), 0x40046550: struct.pack('<I12B', 1, *bytes(12))}


def extra(rng, size):
    """One that the streamer has no use for."""
    if rng.random() < .1: return rng.choice(((0x40046541, rng.randrange(16)), (0x40046542, rng.randrange(16)), (0x80046537, bytes(56)), (0x80046537, bytes(56))))
    cmd = rng.choice(sorted(BASE))
    b = vary(rng, cmd, BASE[cmd]).replace(*size)
    return cmd, struct.pack('<I', rng.choice((1, 2, 4, 8))) + b[4:] if cmd >> 8 & 255 == 0x65 else b


# and the sensor can tell of itself: struct vi_capability
CAPABILITY = [(4, 4, (17066667, 20480000, 20500480, 21354675, 8533333, 10240000, 34133333, 40960000)), (8, 1, (0, 1, 2)), (9, 1, (0, 1, 2, 3)),
              (284, 1, (0, 14, 127)), (285, 1, (0, 1, 2, 3)), (292, 1, (0, 1)), (9, 1, (0, 1, 2, 3))]
SENSORS = (1280, 720), (1920, 1080), (1920, 1088), (1600, 1200), (2048, 1536), (720, 576)


def vary(rng, cmd, b):
    b = bytearray(b)
    for o, size, v in rng.sample(FIELDS[cmd], min(len(FIELDS[cmd]), rng.choice((1, 1, 2, 3)))):
        if o + size <= len(b): b[o:o + size] = rng.choice(v).to_bytes(size, 'little')
    return bytes(b)


def change(rng, b):
    b = bytearray(b)
    for _ in range(rng.choice((1, 1, 1, 2, 4))):
        if len(b) < 4 or rng.random() < .3:
            if b: b[rng.randrange(len(b))] = rng.randrange(256)
        else:
            v = rng.choice((0, 1, 2, 3, 4, 8, 16, 0xFFFFFFFF, rng.randrange(64), rng.randrange(4096), rng.getrandbits(32)))
            struct.pack_into('<I', b, rng.randrange(len(b) // 4) * 4, v)
    return bytes(b)


def same(a, a2, b):
    """Is b what the SDK's gave, where that did not depend on its litter?"""
    if a == b: return True
    word = all(isinstance(x, tuple) and x[:1] == ('word',) for x in (a, a2, b))
    if word and a[2] and b[2]:
        return a[2] == b[2] or a[2] != a2[2] or a[1] == b[1]
    if word: a, a2, b = a[1], a2[1], b[1]
    if all(isinstance(x, (list, tuple)) for x in (a, a2, b)) and len(a) == len(a2) == len(b):
        return all(map(same, a, a2, b))
    return a != a2 and type(a) is type(b) and not isinstance(a, (list, tuple))


def first(x, x2, y):
    """Where they differ, without all that is the same."""
    if all(isinstance(z, (list, tuple)) for z in (x, x2, y)) and len(x) == len(x2) == len(y) and x[:1] != ('word',):
        for i, z in enumerate(zip(x, x2, y)):
            if not same(*z): return '%s[%d]' % (x[0] if isinstance(x[0], str) else '', i) + first(*z)
    return ': %.300s, ours %.300s' % (x, y)


def compare(a, a2, b, what):
    for x, x2, y, part in zip(a, a2, b, ('the result', 'what the user got', 'the DSP\'s data',
                                         'registers, sensor or DSP commands')):
        if same(x, x2, y): continue
        print('DIFFERS in %s: %s' % (part, what))
        if isinstance(x, list) and len(x) != len(y): print(' SDK %d, ours %d' % (len(x), len(y)))
        if part[0] == 'r':
            n = next((i for i, z in enumerate(zip(x, x2, y)) if not same(*z)), min(len(x), len(y)))
            for z in (x, y): print(' number %d:' % n, [(c[0], hex(struct.unpack('<I', bytes(c[1][0][1]))[0])) if c[0] == 'command' else c for c in z[n:n + 3]])
            x, x2, y = x[n:n + 1], x2[n:n + 1], y[n:n + 1]
        print(' ' + first(x, x2, y))
        sys.exit(1)


def main(hal, sensor, hw, theirs, ours=None, seed=1, rounds=12):
    calls = scenario(open(hw, 'rb').read())
    if not ours: return alone(hal, sensor, theirs, calls)
    rng = random.Random(int(seed))
    known = [c for c, (f, _) in ioctl_map.accepted(theirs).items() if c == MOTION or not f.startswith(SKIP) and c not in DIFFERENT + LEFT_OUT]
    total, crashed, used = 0, 0, set()
    for n in range(int(rounds)):
        new = lambda: [Side(hal, sensor, x, l) for x, l in ((theirs, 0), (theirs, 0xA5), (ours, 0x5A))]
        sides = new()
        if n == 0:      # what there is before anything was set
            for cmd in sorted(c for c in known if c >> 31):
                for bit in (1, 2, 4, 8):
                    compare(*(s.ioctl(cmd, struct.pack('<I', bit) + bytes(252)) for s in sides), 'at first, %08x of %d' % (cmd, bit))
                    total += 1
            bitrates(rng, sides)
            settings(rng, new(), calls)
            formats(rng, new(), calls)
            frame_times(new, calls)
            scarce(hal, sensor, ours, calls)
            silent(hal, sensor, ours, calls)
            for theme in THEMES:
                sides = new()
                for cmd, arg in themed(rng, theme, calls):
                    got = [s.ioctl(cmd, arg) for s in sides]
                    if 'crashes' in str(got[0][0]): break
                    compare(*got, 'start with %s, %08x' % (theme, cmd))
                else: compare(*(s.frames(5) for s in sides), 'start with ' + theme)
            sides = new()
        start = calls[:len(calls) if n % 3 == 0 else rng.randrange(20, len(calls))]
        if n % 3 == 1:
            often = rng.choice((.05, .1, .2))
            start = [(c, vary(rng, c, a) if c in FIELDS and isinstance(a, bytes) and rng.random() < often else a) for c, a in calls]
            edits = [(o, rng.choice(v).to_bytes(size, 'little')) for o, size, v in rng.sample(CAPABILITY, rng.choice((0, 1, 1, 2)))]
            w, h = rng.choice(SENSORS)
            start = themed(rng, rng.choice((None, None, 'B pictures', 'turned', 'turned', 'channels', 'channels')), start)
            size = [struct.pack('<2H', *x) for x in ((1280, 720), (w, h & ~7))]
            start = [(c, a.replace(*size) if c in FIELDS and isinstance(a, bytes) else a) for c, a in start]
            edits.append((280, struct.pack('<2H', w, h)))
            for i in range(len(start) - 1, 60, -1):
                if rng.random() < often: start.insert(i, extra(rng, size))
            start.insert(0, (0x80046D29, bytes(8)))
            if edits:
                for s in sides: s.tell(edits)
        for i, (cmd, arg) in enumerate(start):
            if refused(cmd, arg): continue
            a, a2, b = (s.ioctl(cmd, arg) for s in sides)
            if 'crashes' in str(a[0]) + str(a2[0]): break
            compare(a, a2, b, 'start, call %d, %08x %s' % (i, cmd, arg.hex() if isinstance(arg, bytes) else arg) + (' sensor %s' % edits if n % 3 == 1 else ''))
            total += 1
        if 'crashes' in str(a[0]) + str(a2[0]):
            crashed += 1
            continue
        for _ in range(2):      # the second time it has to wait for a picture
            compare(*(s.ioctl(MOTION, bytes(24)) for s in sides), 'round %d, motion' % n)
            total += 1
        slept = False
        for i in range(60):
            if n % 3 == 1 and i > 30: break
            if rng.random() < .15:
                n_, limit = rng.randint(1, 4), rng.choice((0, 0, 0, 0, 0, 2, 3, 5))
                what = '%d frames, limit %d' % (n_, limit)
                a, a2, b = (s.frames(n_, limit) for s in sides)
            elif rng.random() < .02:
                e = rng.choice((0x80000001, 0x40000001, 0x80000002, 0x40000002, 0x80000003, 0x40000003, 0x20000002))
                what, slept = 'event %#x' % e, True
                a, a2, b = (s.event(e) for s in sides)
            else:
                if rng.random() < .05: cmd, arg = MOTION, bytes(24)
                elif rng.random() < .75:
                    cmd, arg = rng.choice(calls) if n % 3 != 1 or rng.random() < .3 else extra(rng, size)
                    if len(arg) > 4096 if isinstance(arg, bytes) else False: continue
                    arg = change(rng, arg) if isinstance(arg, bytes) else rng.choice((arg, rng.randrange(16), rng.getrandbits(32) & 0x3FFFFFFF))
                else:
                    cmd = rng.choice(known)
                    arg = struct.pack('<32I', *(rng.choice((0, 1, 2, rng.randrange(1024))) for _ in range(32)))
                if refused(cmd, arg) or slept and cmd == 0x80046922: continue     # as in test_vi.py
                if cmd == 0x40046F00 and not sides[2].video(): continue           # ours has no place for an overlay then
                what = 'round %d, call %d, %08x %s' % (n, i, cmd, arg.hex() if isinstance(arg, bytes) else arg)
                a, a2, b = (s.ioctl(cmd, arg) for s in sides)
                used.add(cmd)
                if cmd == 0x76A6:       # the SDK's spins, for more pictures than ours sleeps
                    last = max(s.k.dsp.messages for s in sides)
                    for s in sides:
                        if s.k.dsp.messages < last: s.frames(last - s.k.dsp.messages)
            if str(a[0]).startswith('crashes') or str(a2[0]).startswith('crashes'):
                crashed += 1
                break
            compare(a, a2, b, what)
            total += 1
            if a[0] == 'sleeps': break
    print('same in %d calls, %d of %d ioctls; %d rounds ended in a crash of the SDK\'s' %
          (total, len(used), len(known), crashed))


def bitrates(rng, sides):
    """A bit rate and what becomes of it. Ours has a formula for the QP where the SDK's has a table."""
    worst, where = 0, ''
    for w, h in (*SENSORS, (1280, 960), (1024, 768), (960, 540), (640, 480), (640, 360), (352, 288), (352, 240), (320, 240)):
        for rate in (100000, 256000, 400000, 512000, 1000000, 1600000, 3000000, 6000000, 12000000):
            for mode in range(6):
                low, high = rng.sample((128000, 300000, 800000, 2000000, 5000000, 9000000), 2)
                out = []
                for s in sides:
                    s.all_rates = True
                    s.ioctl(0x40046528, struct.pack('<I4B4H', 4, 1, 0, 0, 0, w, h, 0, 0))
                    got = [s.ioctl(0x40046538, struct.pack('<5I', 4, mode, rate, low, high))[0]]
                    for cmd in 0xC0046539, 0xC0046540:
                        s.ioctl(cmd, struct.pack('<I', 4) + bytes(192))
                        got.append(s.k.m.r(ARG, 20 if cmd == 0xC0046539 else 196))
                    out.append((got[0], got[1], got[2][:60], got[2][66:], got[2][60:66]))      # the limits for the QP last
                what = 'bit rate %d, %d..%d of %dx%d, mode %d' % (rate, low, high, w, h, mode)
                if out[0][:4] != out[2][:4]: sys.exit('DIFFERS: %s\n SDK  %s\n ours %s' % (what, out[0], out[2]))
                apart = max(abs(a - b) for a, b in zip(out[0][4], out[2][4]))
                if apart > worst: worst, where = apart, what
    print('QP for a bit rate: at most %d apart, %s' % (worst, where))
    if worst > 4: sys.exit('DIFFERS: too far apart')


class Scarce(Side):
    """No more than 128 KiB in one piece, as on a camera that has run for a while."""
    def prepare(self, k): k.largest = 1 << 17


def scarce(hal, sensor, ours, calls):
    """The start gives the same then, but for the encoder's buffer, half of which has the overlays."""
    plenty, less = Side(hal, sensor, ours), Scarce(hal, sensor, ours)
    for cmd, arg in calls:
        a, b = (s.ioctl(cmd, arg)[0] for s in (plenty, less))
        if a != b: sys.exit('DIFFERS: %08x gives %s, and %s when memory is scarce' % (cmd, a, b))
        b = [x for x in less.k.seen if x[0] == 'mmap']
        if cmd in (0x80046D02, 0x80046D05, 0x80046D06) and any(x[1:] != (BSB_PHYS, BSB_SIZE // 2) for x in b) or \
           cmd == 0x80046D10 and b != [('mmap', BSB_PHYS + BSB_SIZE // 2, BSB_SIZE // 2)]:
            sys.exit('DIFFERS: %08x maps %s when memory is scarce' % (cmd, b))
        for x in less.k.seen:
            if x[0] == 'command' and struct.unpack_from('<I', x[1])[0] == 0x80007:
                for v in struct.unpack_from('<6I', x[1], 12):
                    if v and not BSB_SIZE // 2 <= (v | 0xC0000000) - BSB_PHYS < BSB_SIZE: sys.exit('DIFFERS: an overlay at %#x' % v)


def state(s):
    s.ioctl(0x80047652, bytes(4))
    return s.k.m.r32(ARG)


def silent(hal, sensor, ours, calls):
    """The DSP stops to answer, before the first picture or with the streams running: that is
    an error and not a hang, and then a start goes as the first one did. A GK7101's is not reset for
    that, but told to stop what it does when it answers again."""
    first = next(i for i, c in enumerate(calls) if c[0] == 0x7681)
    fresh = Side(hal, sensor, ours)
    good = [fresh.ioctl(cmd, arg)[0] for cmd, arg in calls]
    assert good[first] == 0 and fresh.k.dsp.streams
    for when in first, len(calls):
        s = Side(hal, sensor, ours)
        for cmd, arg in calls[:when]: s.ioctl(cmd, arg)
        s.k.dsp.silent = True
        if when == first:
            r = s.ioctl(*calls[first])[0]
            if r != -110: sys.exit('DIFFERS: a start without a picture gives %s' % r)
        for _ in range(40): s.ioctl(0x40047002, 1)       # more than the queue has room for
        r = s.ioctl(0x40047654, 0)[0], state(s)
        if r != (0, 0): sys.exit('DIFFERS: with a silent DSP the stop gives %s, and the state %s' % r)
        s.k.dsp.silent = False
        for i, (cmd, arg) in enumerate(calls):
            r = s.ioctl(cmd, arg)[0]
            if r != good[i]: sys.exit('DIFFERS: after a silent DSP call %d, %08x gives %s, not %s' % (i, cmd, r, good[i]))
        if s.k.dsp.streams != fresh.k.dsp.streams: sys.exit('DIFFERS: other streams after a silent DSP')
        if Machine.chip == CHIPS['GK7101'] and s.k.held: sys.exit('DIFFERS: a reset that it does not survive')
    print('a silent DSP gives errors, and the next start is as good as the first')


def frame_times(new, calls):
    """How long a picture is at each rate of the sensor; the SDK's is wrong at 12.5 and 23.976."""
    for t in 4266667, 8533333, 8541875, 10240000, 17066667, 17083750, 20480000, 25600000, 34133333:
        sides = new()
        for s in sides:
            s.tell([(4, struct.pack('<I', t))])
            for cmd, arg in calls:
                s.ioctl(cmd, arg)
                if cmd == 0x7681: break
            s.rated = True      # the streamer asks for the rate the sensor has
        compare(*(s.ioctl(0xC0046540, struct.pack('<I', 1) + bytes(192)) for s in sides), 'frame time %d' % t)


THEMES = 'B pictures', 'turned', 'channels'


def themed(rng, theme, calls):
    """A start with something in it that takes the same in several structures."""
    m, flip, last = rng.choice((2, 2, 4)), rng.randrange(8), rng.choice((0, 1, 1))
    small = [struct.pack('<2H', *rng.choice(((640, 360), (480, 272), (320, 180), (656, 368)))) for _ in range(2)]
    def change(c, a):
        if theme == 'B pictures':
            if c == 0x40047673: return a[:20] + bytes([m, m, m, m]) + a[24:36] + bytes([9] * 4) + a[40:]
            if c == 0x4004653F: return a[:44] + bytes([m, 0, 32, 0, 1, rng.choice((0, 1, 6, 7))]) + a[50:]
        if theme == 'turned':
            if c == 0x40047673: return a[:44] + struct.pack('<8I', *[2048] * 8) + a[76:]
            if c == 0x4004653F: return a[:59] + bytes([a[59] & ~7 | flip]) + a[60:]
        if theme == 'channels':         # all four, and streams from the last two
            if c == 0x40047673: return a[:8] + struct.pack('<4H', 656, 368, *rng.choice(((656, 368), (640, 360)))) + a[16:]
            if c == 0x40047683: return struct.pack('<4I', 1, 1, 1, last)
            if c == 0x40047687: return a[:16] + b''.join(x + struct.pack('<3H', 1280, 720, 0) for x in small) + a[36:]
            if c == 0x40046528 and a[0] > 1:
                i = 2 + rng.choice((0, last))
                return a[:5] + bytes([i]) + a[6:8] + small[i - 2] + bytes(4)
        return a
    return [(c, change(c, a)) for c, a in calls]


def formats(rng, sides, calls):
    """The channels' sizes, set in each of the four ways, while nothing runs, in the
    preview and while there are streams, and then read back."""
    taken = {}
    def some():
        for _ in range(60):
            w, h = rng.choice(((1280, 720), (1280, 704), (1264, 720), (1288, 720), (640, 360), (704, 576), (320, 180), (320, 240), (480, 272), (720, 404), (0, 0)))
            iw, ih = rng.choice(((1280, 720), (1280, 720), (1280, 704), (640, 360), (960, 540), (1282, 720), (62, 20)))
            x, y = rng.choice(((0, 0), (0, 0), (64, 32), (320, 180), (2, 4), (1, 0), (0, 2)))
            i = rng.randrange(4)
            cmd = rng.choice((0x40047685, 0x40047685, 0x40047687, 0x40047691, 0x4004768F))
            arg = (struct.pack('<I6H4B', 1 << i, w, h, iw, ih, x, y, 0, 0, 0, 0) if cmd in (0x40047685, 0x40047691) else
                   struct.pack('<5I', i, iw, ih, x, y) if cmd == 0x4004768F else
                   struct.pack('<3H', *rng.choice(((1280, 720), (1280, 704))), 0) +
                   b''.join(struct.pack('<5H', *rng.choice(((640, 360), (480, 272), (0, 0))), *rng.choice(((1280, 720), (1280, 704), (640, 360))), 0) for _ in range(3)) + bytes(4))
            what = 'format %08x %s' % (cmd, arg.hex())
            got = [s.ioctl(cmd, arg) for s in sides]
            compare(*got, what)
            if not got[0][0]: taken[cmd] = taken.get(cmd, 0) + 1
            compare(*(s.ioctl(0x80047688, bytes(40)) for s in sides), what + ', and back')
            compare(*(s.ioctl(0xC0047690, struct.pack('<I', i) + bytes(16)) for s in sides), what + ', and the window')
            compare(*(s.ioctl(MOTION, bytes(24)) for s in sides), what + ', and motion')
            if rng.random() < .3: compare(*(s.frames(2) for s in sides), what)
    for s in sides: s.ioctl(0x80046D04, bytes(4))
    for cmd, arg in calls:
        if cmd == 0x7681: some()
        for s in sides: s.ioctl(cmd, arg)
        if cmd == 0x7681: some()
        if cmd == 0x40046541:
            some()
            break
    print('formats taken:', ', '.join('%08x %d' % x for x in sorted(taken.items())))


def settings(rng, sides, calls):
    """Settings of streams that run, all of them within their limits: what becomes of each."""
    types = [struct.pack('<4I', 1, a, b, c) for a in (0, 1) for b in (0, 1, 2) for c in (0, 1, 2)]
    def both(cmd, arg, what):
        got = [s.ioctl(cmd, arg) for s in sides]
        compare(*got, '%s, %08x' % (what, cmd))
        return got[0][0]
    for cmd, arg in calls:
        for s in sides: s.ioctl(cmd, arg)
        if cmd == 0x40046541: break
        if cmd == 0x40047683:
            for t in types + [arg]:
                both(cmd, t, 'channel types ' + t.hex())
                both(0x80047684, bytes(16), 'channel types ' + t.hex())
                both(0x80047674, bytes(136), 'channel types ' + t.hex())
    both(0x80046D04, bytes(4), 'the DSP\'s memory')
    low = lambda *limits: bytes(rng.randint(a, b) for a, b in limits)
    qp = lambda: bytes(sorted(rng.randbytes(2), key=lambda x: x % 52))
    for i in range(60):
        nr, a = rng.choice((
            (0x3A, struct.pack('<2I', rng.randint(1, 256), rng.randint(1, 9))),
            (0x44, bytes(x % 52 for x in qp() + qp() + qp()) + low((1, 10), (1, 10), (0, 4), (0, 3)) + bytes(2)),
            (0x4E, struct.pack('<2H4B', rng.randint(0, 500), rng.randint(0, 500), rng.randint(0, 1), 0, 0, 0)),
            (0x50, low(*[(0, 128)] * 6, (0, 51), (0, 24), (0, 6), (0, 6)) + bytes(2)),
            (0x3D, bytes((rng.randint(1, 2), rng.choice((1, 10, 49, 50, 51, 90, 100)), rng.randint(0, 7), 0)) + bytes(4)),
            (0x52, rng.randbytes(4)), (0x56, low((0, 5), (0, 5)) + bytes(2)),
            (0x58, rng.randbytes(48) + low((0, 1)) + bytes(3))))
        bit = struct.pack('<I', rng.choice((1, 2, 4)))
        arg = bit + a
        what = 'setting 400465%02x %s of a stream that runs' % (nr, arg.hex())
        r = both(0x40046500 | nr, arg, what)
        if r: sys.exit('%s: refused, %s' % (what, r))
        both({0x3A: 0x4004653B, 0x56: 0x80046557}.get(nr, 0xC0046501 + nr), bit + bytes(64), what + ', and back')
        compare(*(s.frames(3) for s in sides), what)
        if both(MOTION, bytes(24), what): sys.exit('%s: no motion' % what)


def alone(hal, sensor, media, calls):
    from unicorn import UC_HOOK_BLOCK
    s = Side(hal, sensor, media)
    m, hit = s.k.m, set()
    m.uc.hook_add(UC_HOOK_BLOCK, lambda uc, a, size, _: hit.add(a))
    odd = []
    for cmd, arg in calls:
        r = s.ioctl(cmd, arg)[0]
        if r: odd.append('%08x %s' % (cmd, r))
    print('%d calls, %d blocks of code; not 0: %s' % (len(calls), len(hit), ', '.join(odd) or 'none'))


if __name__ == '__main__':
    main(*sys.argv[1:])
