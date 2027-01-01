#!/usr/bin/env python3
"""Compare our image processing and overlays (image.c, overlay.c) with the SDK's.

  test_image.py hal.ko sensor.ko ov9732_hw.bin SDK-media.ko OUR-media.ko [seed [steps]]

test_media.py hardly ever gives a setting tables that are there, and its DSP has no
statistics. Here every setting gets its tables, the statistics arrive, and what
decides between the variants in the code is changed on the way: the chip, the
state, the sensor. Also compared: the memory that is written back for the DSP.
"""
import random
import struct
import sys
import test_media
from test_media import Side, scenario, same, ARG
from machine import Machine, virt, DSPMEM

TABLE = 0x60000000
# ioctl: (size of the structure, where in it there are tables)
SETTINGS = {0x00: (54,), 0x02: (4,), 0x03: (24,), 0x04: (20, 8, 12), 0x05: (16,), 0x06: (84,), 0x07: (20,),
            0x08: (20, 4, 8, 12, 16), 0x09: (536,), 0x0A: (36, 16, 20, 28), 0x0B: (28,), 0x0C: (284,),
            0x0D: (28, 8), 0x0E: (572,), 0x0F: (76, 32, 36, 40, 60, 64, 68), 0x10: (12,), 0x11: (20,), 0x12: (28,),
            0x13: (16,), 0x14: (8,), 0x15: (8, 4), 0x16: (28, 4), 0x17: (16,), 0x18: (80,), 0x19: (12,), 0x1A: (20,),
            0x1B: (16,), 0x1C: (20,), 0x1D: (16,), 0x1E: (44, 20), 0x21: (20,), 0x22: (20,), 0x23: (288,),
            0x24: (288,), 0x25: (44,), 0x26: (2700,), 0x27: (2700,), 0x28: (44,), 0x2A: (1088,), 0x2B: (1088,),
            0x29: (4,), 0x2C: (4,)}


class Direct(Side):
    def __init__(self, calls, *args):
        self.ranges = set()
        self.cleaned, self.ever, self.raw, self.room, self.starting = set(), set(), False, 0, False
        super().__init__(*args)
        for cmd, arg in calls: self.ioctl(cmd, arg)
        m = self.k.m
        # what is changed on the way: where it is, and its size
        if 'media' in m.sym:
            media = m.sym['media']              # struct media, media.h
            self.at = {'state': (media + 12, 4), 'slices': (media + 17, 1), 'info': media + 20}
        else:
            vi = m.r32(m.r32(m.r32(self.k.file + 104) + 152) + 8)
            self.at = {'state': (vi, 4), 'slices': (vi + 24, 4), 'info': m.r32(vi + 12)}
        info = self.at['info']
        self.at.update({'histogram': (info + 12 + 284, 1), 'format': (info + 20, 1)})
        self.frame = None
        # something to tell the places in it apart by
        m.w(self.mapped, random.Random(0).randbytes(self.k.maps[-1][1] - self.k.maps[-1][0]))
        self.k.tick = self.tick

    def pointers(self, b):
        """The statistics are random: what looks like an address in them is none."""
        return list(b) if self.raw else super().pointers(b)

    def prepare(self, k):
        fault = k.k_gk_cache_clean_range
        def clean(m, a, n):
            r = fault(m, a, n)
            if a >= 0x80000000 and (n - 8) % 128:       # those are hal.ko's commands
                self.cleaned.add((n, m.r(a, n)))
                self.ever.add((n, m.r(a, n)))
            if 0x40000000 <= a < 0x80000000: self.ranges.add(('clean', a, n))
            return r
        def invalidate(m, a, n):
            self.ranges.add(('invalidate', m.r(a, 32), n))
            return 0, None
        k.m.imports['gk_cache_clean_range'] = clean
        k.m.imports['gk_cache_inv_range'] = lambda m, a, n: invalidate(m, a, n) if self.raw else (0, None)
        # the model frees nothing; one place for what ours allocates when it is needed
        small, self.big = k.k_kmem_cache_alloc, 0
        def kmalloc(m, n, flags):
            if n != 1 << 20 or not self.room or self.starting: return small(m, n, flags)
            self.big = self.big or m.alloc(n)
            if flags & 0x8000: m.w(self.big, bytes(n))
            return self.big, None
        k.m.imports['kmem_cache_alloc'] = kmalloc
        remap = k.k_remap_pfn_range
        def mapped(m, vma, a, pfn, size):
            self.mapped = virt(pfn << 12)       # the last one is the overlays'
            return remap(m, vma, a, pfn, size)
        k.m.imports['remap_pfn_range'] = mapped
        self.scratch = k.m.alloc(64)

    def tick(self):
        """One frame, of which only the statistics matter."""
        k, m = self.k, self.k.m
        k.left -= 1
        if k.left < 0: raise test_media.Blocked
        if not self.frame: return
        rgb, cfa, histogram, count = self.frame
        m.interrupt('ISP_RGB_PtrSet', rgb and self.ring[0] + rgb - 1)
        m.interrupt('ISP_CFA_PtrSet', cfa and self.ring[1] + cfa - 1)
        m.interrupt('ISP_HISTOGRAM_PtrSet', histogram, count)
        m.interrupt('ISP_STATISTIC_Ready')

    def do(self, what, *a):
        k, m = self.k, self.k.m
        self.cleaned.clear()
        self.ranges.clear()
        if what == 'ioctl':
            cmd, arg, tables = a
            for i, t in enumerate(tables):
                k.user(TABLE + i * 0x100000, len(t))
                m.w(TABLE + i * 0x100000, t)
            if cmd == 0x40046F00: k.user(k.maps[-1][0], 64)
            self.raw = cmd == 0x80047001
            out = self.ioctl(cmd, arg, 12)
            self.raw = False
            # the DSP takes a command with its next frame
            k.seen.clear()
            k.left = 5
            Machine.tick(k)
            commands = [x[1] for x in k.seen if x[0] == 'command']
            for c in commands:          # where the rings for the statistics are
                if c[:4] == b'\x04\x20\0\0': self.ring = struct.unpack_from('<4I', c, 8)[::2]
            commands = [self.pointers(c) for c in commands]
            for c in commands:          # of a ring's end only its distance counts
                if c[0][1] == [4, 32, 0, 0]:
                    for i in 3, 5: c[i] = int.from_bytes(c[i][1], 'little') - int.from_bytes(c[i - 1][1], 'little')
            return out[0], out[1], commands
        if what == 'poke':
            (at, size), value = self.at[a[0]], a[1]
            m.w(at, value.to_bytes(size, 'little'))
        elif what == 'chip':
            m.w32(m.sym['SYS_Get_ChipID'], 0xE3A00000 | a[0])           # mov r0, #chip
            m.w32(m.sym['SYS_Get_ChipID'] + 4, 0xE12FFF1E)              # bx lr
            m.uc.ctl_remove_cache(m.sym['SYS_Get_ChipID'], m.sym['SYS_Get_ChipID'] + 8)
            m.call('ISP_Exit')
            # always the same piece of the heap, which the model does not free
            if not self.room: self.room = m.alloc(0x400000, 4096)
            m.w(self.room, k.m.litter[:1] * 0x400000)
            was, m.heap = m.heap, self.room
            self.starting = True
            r = m.call('ISP_Init')
            self.starting = False
            m.heap = was
            m.call('gk_get_idx_tabs_mem', self.scratch)
            was = m.r(m.r32(self.scratch + 8), 65536)
            m.w(m.r32(self.scratch + 8), random.Random(1).randbytes(65536))
            return r, [was], []
        elif what == 'size': m.call('ISP_MainBufferSet', *a)
        elif what == 'statistics':
            seed, self.frame = a
            rng = random.Random(seed)
            m.w(virt(self.ring[0]), rng.randbytes(8192))
            cfa = bytearray(rng.randbytes(4 * 12416))
            for i in range(4): cfa[i * 12416 + 54] = rng.choice((i & 1, i & 1, i & 1, 1, 2))
            m.w(virt(self.ring[1]), cfa)
            m.w(DSPMEM + 0x1000, rng.randbytes(1540 * 64))
        elif what == 'motion':
            mem = self.scratch
            m.call('gk_get_idx_tabs_mem', mem)
            p = struct.unpack('<5I', m.r(mem, 20))
            return (p[1] - p[0], p[3] - p[2], p[0] - p[2] & 0xFFFFFFFF, p[4], m.r(p[2], 64)), [], []
        return 0, [], []


def main(hal, sensor, hw, theirs, ours, seed=1, steps=1500):
    rng = random.Random(int(seed))
    calls = [c for c in scenario(open(hw, 'rb').read()) if c[0] != 0x80047001]
    sides = [Direct(calls, hal, sensor, x, l) for x, l in ((theirs, 0), (theirs, 0xA5), (ours, 0x5A))]
    map_ = sides[0].k.maps[-1][0]
    done, crashed, active = {}, 0, True
    def settle():
        yield 'chip', 7
        yield 'ioctl', 0x40047000, rng.randbytes(54), []
    small = lambda n: bytes(rng.choice((0, 1, 1, 2, rng.randrange(256))) for _ in range(n))
    def poke():
        w = rng.choice(('state', 'slices', 'histogram', 'format', 'size'))
        return [('poke', w, rng.choice({'state': (0, 1, 2, 2, 2, 7, 9), 'slices': (0, 1), 'histogram': (14, 14, 3),
                                        'format': (0, 1, 2)}[w]))] if w != 'size' else \
            [('size', *rng.choice(((2048, 1536), (1280, 720), (2048, 720))))]
    def statistics():
        frame = [rng.choice((0, 1, 2049, 4097, 6145)), rng.choice((0, *(i * 12416 + 1 for i in range(4)))),
                 rng.choice((0, 0x02801000, 0x02801000)), rng.randrange(1, 64)]
        yield 'statistics', rng.random(), frame
        p = [ARG + 0x10000, ARG + 0x10004, ARG + 0x10008, ARG + 0x11000, ARG + 0x12000, ARG + 0x1A000]
        if rng.random() < .1: p[rng.randrange(6)] = 0
        yield 'ioctl', 0x80047001, struct.pack('<6I', *p), []
    def setting():
        nr = rng.choice(list(SETTINGS))
        size, *at = SETTINGS[nr]
        arg, tables = bytearray(small(size)), []
        for i, o in enumerate(at):
            tables.append(rng.randbytes(20000))
            struct.pack_into('<I', arg, o, TABLE + i * 0x100000)
        if nr == 0x0A:
            struct.pack_into('<I', arg, 24, rng.choice((0, 1, 2)))
            for o in at:
                if rng.random() < .25: struct.pack_into('<I', arg, o, 0)
        if nr == 0x16: struct.pack_into('<I', arg, 16, rng.choice((0, 8160, rng.randrange(8161))))
        if nr == 0x1E: struct.pack_into('<I', arg, 24, rng.choice((0, 19999, 0xB6401, rng.randrange(20000))))
        yield 'ioctl', 0x40047000 | nr, bytes(arg), tables
    def other():
        yield rng.choice((('ioctl', 0x8004701F, 0, []), ('ioctl', 0x80047020, rng.choice((0, 1, 3)), []), ('motion',),
                          ('ioctl', 0x80047099, 0, []), ('ioctl', 0xC0046F01, struct.pack('<I', rng.choice((1, 2, 4, 8, 3, 0, 16))) + bytes(76), [])))
    def overlay():
        b = struct.pack('<2I', rng.choice((1, 1, 2, 2, 4, 8, 3, 0, 16)), rng.choice((0, 1, 1, 1, 1)))
        for i in range(3):
            w, h = rng.randrange(1, 40) * 2, rng.randrange(1, 20) * 4
            a = [rng.choice((0, 1, 1)), w, w + rng.choice((0, 0, 2, 7)), h, rng.getrandbits(32), rng.randrange(150) * 2,
                 rng.randrange(40) * 4, rng.randrange(16), map_ + 0x4000 + rng.randrange(0xF0000)]
            if rng.random() < .15:
                j = rng.choice((1, 2, 3, 5, 6, 7, 8))
                a[j] = rng.choice((0, 1, 2, 16, a[j] + 1, a[j] + 2, 640, 1280, 2562, 65535))
            if rng.random() < .1: a[1], a[5] = 640, rng.choice((0, 2, 640, 642)); a[2] = 640
            if rng.random() < .1: a[6] = rng.choice((360, 720)) - h + rng.choice((0, 4))
            b += struct.pack('<4HI2H2I', *a)
        yield 'ioctl', 0x40046F00, b, []
    todo = list(settle())
    for i in range(int(steps)):
        if not todo:
            x = rng.random()
            todo = (list(settle()) if x < .004 else [('chip', rng.choice((2, 3, 4, 5, 8, 9))), ('ioctl', 0x40047000, rng.randbytes(54), [])] if x < .012 else
                    poke() if x < .10 else list(statistics()) if x < .30 else list(overlay()) if x < .50 else
                    list(other()) if x < .56 else list(setting()))
        step = todo.pop(0)
        if step[:2] == ('poke', 'state'): active = step[2] in (1, 2)
        # with no video ours has no place for an overlay
        if step[:2] == ('ioctl', 0x40046F00) and not active: continue
        a, a2, b = (s.do(*step) for s in sides)
        bad = step[0] == 'ioctl' and step[1] == 0x40047015 and a[0] == 0 and ours != theirs
        if str(a[0]).startswith('crashes'):
            crashed += 1
            if ours != theirs and b[0] not in (-22, -14): sys.exit('DIFFERS: the SDK\'s crashes, ours gives %s: step %d, %.300s' % (b[0], i, step))
        elif bad:           # the SDK's leaves the user's pointer in the command
            c = b[2][0]
            if c[1][1] != list(step[2][:4]) or c[2][2] != step[3][0][:32]: sys.exit('ours is wrong: 40047015 %s' % b[2])
        elif a[0] == -515 and isinstance(b[0], int) and b[0] < 0: pass         # there is no such ioctl
        elif not same(a, a2, b):
            where = []
            while isinstance(a, (list, tuple)) and isinstance(b, (list, tuple)) and len(a) == len(b):
                j = next(j for j, x in enumerate(zip(a, a2, b)) if not same(*x))
                where.append(j)
                a, a2, b = a[j], a2[j], b[j]
            print('DIFFERS: step %d, %.300s\n at %s: SDK %.300s\n ours %.300s' % (i, step, where, a, b))
            sys.exit(1)
        vague = {n for n, _ in sides[0].cleaned ^ sides[1].cleaned}        # never written, in the SDK's
        more, less = ({x for x in s if x[0] not in vague} for s in
                      (sides[2].cleaned - sides[0].cleaned, sides[0].cleaned - sides[2].ever))
        if (more or less) and step[0] == 'ioctl' and not str(a[0]).startswith('crashes'):
            sys.exit('DIFFERS: step %d, %.200s: written back for the DSP: only ours %s, only the SDK\'s %s' %
                     (i, step, [(n, b[:16]) for n, b in more], [(n, b[:16]) for n, b in less]))
        if not str(a[0]).startswith('crashes') and not sides[0].ranges <= sides[2].ranges:
            sys.exit('DIFFERS: step %d, %.200s: the cache: SDK %s, ours %s' % (i, step, sides[0].ranges, sides[2].ranges))
        name = step[0] if step[0] != 'ioctl' else '%08x' % step[1]
        ok = a[0] == 0
        done.setdefault(name, [0, 0])[not ok] += 1
    print('same: %s; the SDK\'s crashed %d times' % (', '.join('%s %d/%d' % (n, *v) for n, v in sorted(done.items())), crashed))


if __name__ == '__main__':
    main(*sys.argv[1:])
