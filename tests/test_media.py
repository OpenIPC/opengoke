#!/usr/bin/env python3
"""Compare our media.ko with the SDK's, from outside.

  test_media.py hal.ko sensor.ko ov9732_hw.bin SDK-media.ko OUR-media.ko [seed [rounds]]

Each runs under Unicorn with the same hal.ko and the SDK's sensor.ko in a model
of the camera (machine.py). A round is the streamer's start (streamer.txt), up to
somewhere, and then calls with changed arguments. After every call these have to
agree: what it returned and wrote to the user, the registers and the sensor's
written, the commands the DSP got and the data it starts from. Where the SDK's crashes, ours may do as it
likes. The video output and the decoder are left out: no camera here has them.

Not compared: the module's threads, suspend and resume, its /proc files, and what
it says in its log.

The SDK's runs twice, with different bytes on the free part of its stack, and what that changes
in what it gives is not compared. OUR-media.ko can be SDK-media.ko+PART.o, with
the functions of PART.o in the place of the SDK's.

With only one media.ko: the scenario alone, and how much of the module it reached.
"""
import os
import random
import struct
import sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../tools'))
from kosim import Bug, Blocked, HEAP, PPM
from machine import Machine, virt

HERE = os.path.dirname(os.path.abspath(__file__))
ioctl_map = __import__('ioctl-map')
SKIP = ('VO_', 'VDEC_')
# the SDK's gives the DSP the user's pointer to a table; picks an overlay for the video output
DIFFERENT = (0x40047015, 0xC0046F02)
OVERLAYS = 0x74744000, 0x74844000       # where the recorded streamer had them
ARG = 0x7E000000


def scenario(hw):
    calls = []
    for l in open(os.path.join(HERE, 'streamer.txt')):
        if l[0] == '#': continue
        cmd, a = l.split()
        calls.append((int(cmd, 16), int(a[1:], 16) if a[0] == '=' else
                      hw if a == 'sensor' else b'' if a == '-' else bytes.fromhex(a)))
    return calls


class Side:
    def __init__(self, hal, sensor, media, litter=0):
        self.k = k = Machine([hal, media, sensor])
        k.m.litter = bytes([litter]) * 1024
        self.prepare(k)
        k.start()
        k.open()
        k.m.call('HAL_DSP_SetFwLoaded')

    def prepare(self, k): pass

    def pointers(self, b):
        """Where a module put things is its own business; what is there is not.
        For each word: its bytes, and what is there if it can be an address."""
        out = []
        for i in range(0, len(b) & ~3, 4):
            v = struct.unpack_from('<I', b, i)[0]
            a = virt(v) if v & 0x3FFFFFFF > 0x200000 else 0
            out.append(('word', list(b[i:i + 4]), self.k.m.r(a, 32) if HEAP <= a < self.k.m.heap else None))
        return out + list(b[len(b) & ~3:])

    def did(self):
        out = []
        for x in self.k.seen:
            if x[0] == 'command': x = x[0], self.pointers(x[1])
            elif x[0] == 'mmap' and HEAP <= virt(x[1]) < self.k.m.heap: x = x[0], self.k.m.r(virt(x[1]), 32), x[2]
            out.append(x)
        return out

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
                arg = b''.join(struct.pack('<I', v - OVERLAYS[0] + k.maps[-1][0] if OVERLAYS[0] <= v < OVERLAYS[1] else v)
                               for v, in struct.iter_unpack('<I', arg[:len(arg) & ~3]))
            k.m.w(a, arg)
        try: r = k.ioctl(cmd, a, frames)
        except Blocked: r = 'sleeps'
        except (Bug, RuntimeError, ZeroDivisionError) as x: r = 'crashes: %s' % x
        wrote = [(d, self.pointers(k.m.r(d, n))) for w, d, n in k.copies if w == 'to']
        return r, wrote, self.data(), self.did()

    def frames(self, n):
        k = self.k
        k.seen.clear()
        k.left = n
        try:
            for _ in range(n): k.tick()
        except (Bug, RuntimeError, ZeroDivisionError) as x: return 'crashes: %s' % x, [], [], []
        return 0, [], self.data(), self.did()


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


def compare(a, a2, b, what):
    for x, x2, y, part in zip(a, a2, b, ('the result', 'what the user got', 'the DSP\'s data',
                                         'registers, sensor or DSP commands')):
        if same(x, x2, y): continue
        print('DIFFERS in %s: %s' % (part, what))
        if isinstance(x, list):
            i = next((i for i, z in enumerate(zip(x, x2, y)) if not same(*z)), min(len(x), len(y)))
            x, y = (('%d of them, number %d' % (len(z), i), z[i:i + 1]) for z in (x, y))
        print(' SDK  %.700s\n ours %.700s' % (x, y))
        sys.exit(1)


def main(hal, sensor, hw, theirs, ours=None, seed=1, rounds=12):
    calls = scenario(open(hw, 'rb').read())
    if not ours: return alone(hal, sensor, theirs, calls)
    rng = random.Random(int(seed))
    known = [c for c, (f, _) in ioctl_map.accepted(theirs).items() if not f.startswith(SKIP) and c not in DIFFERENT]
    total, crashed, used = 0, 0, set()
    for n in range(int(rounds)):
        sides = [Side(hal, sensor, x, l) for x, l in ((theirs, 0), (theirs, 0xA5), (ours, 0x5A))]
        for i, (cmd, arg) in enumerate(calls[:len(calls) if n % 3 == 0 else rng.randrange(20, len(calls))]):
            compare(*(s.ioctl(cmd, arg) for s in sides), 'start, call %d, %08x' % (i, cmd))
            total += 1
        for i in range(60):
            if rng.random() < .15:
                what, n_ = 'frames', rng.randint(1, 4)
                a, a2, b = (s.frames(n_) for s in sides)
            else:
                if rng.random() < .75:
                    cmd, arg = rng.choice(calls)
                    if len(arg) > 4096 if isinstance(arg, bytes) else False: continue
                    arg = change(rng, arg) if isinstance(arg, bytes) else rng.choice((arg, rng.randrange(16), rng.getrandbits(32) & 0x3FFFFFFF))
                else:
                    cmd = rng.choice(known)
                    arg = struct.pack('<32I', *(rng.choice((0, 1, 2, rng.randrange(1024))) for _ in range(32)))
                what = 'round %d, call %d, %08x %s' % (n, i, cmd, arg.hex() if isinstance(arg, bytes) else arg)
                a, a2, b = (s.ioctl(cmd, arg) for s in sides)
                used.add(cmd)
            if str(a[0]).startswith('crashes') or str(a2[0]).startswith('crashes'):
                crashed += 1
                break
            compare(a, a2, b, what)
            total += 1
            if a[0] == 'sleeps': break
    print('same in %d calls, %d of %d ioctls; %d rounds ended in a crash of the SDK\'s' %
          (total, len(used), len(known), crashed))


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
