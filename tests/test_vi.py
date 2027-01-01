#!/usr/bin/env python3
"""Compare our video input (vi.c) with the SDK's, function by function.

  test_vi.py hal.ko sensor.ko SDK-media.ko OUR-media.ko [seed [steps]]

test_media.py goes through /dev/gk_video and one sensor, which always wants the same
of the input. Here sensor.ko's side of the interface is called directly, with random
arguments, and a made-up sensor tells what reaches it. OUR-media.ko can be
SDK-media.ko+vi.o.
"""
import random
import struct
import sys
from test_media import Side, same

OPS = {84: 'reset', 88: 'init_hw', 92: 'set_hw', 96: 'get_info', 100: 'get_video_info', 104: 'get_capability',
       108: 'check_mode', 112: 'set_channel', 116: 'get_shutter_info', 120: 'get_vblank', 124: 'get_temperature',
       128: 'get_sensor', 132: 'set_fps', 136: 'latch', 140: 'set_agc', 144: 'set_shutter', 148: 'set_mode',
       152: 'set_still', 160: 'set_low_light', 164: 'set_slow_shutter', 168: 'set_mirror', 188: 'dump',
       204: 'detect', 208: 'get_dgain_type', 212: 'get_name'}
VALUES = ('set_channel', 'set_fps', 'set_agc', 'set_shutter', 'set_mode', 'set_low_light', 'set_slow_shutter')
ADAPTER = {0x1100: 0, 0x1202: 4, 0x1203: 8, 0x130D: 84, 0x130E: 4, 0x1400: 36, 0x1401: 8, 0x1402: 4, 0x1403: 4,
           0x1405: 8, 0x1406: 4, 0x140E: 4}
SOURCE = (0x2001, 0x2003, 0x2004, 0x2005, 0x2006, 0x2100, 0x2101, 0x2102, 0x2103, 0x2105, 0x2106, 0x2107, 0x2108,
          0x2109, 0x2200, 0x2201, 0x2202, 0x2203, 0x2204, 0x2205, 0x2206, 0x2207, 0x2208, 0x2218, 0x221A, 0x221B,
          0x221C, 0x221D, 0x2223, 0x2225, 0x2226)
EVENTS = [b | n for b in (0x80000000, 0x40000000, 0x20000000) for n in range(1, 9)]


class Direct(Side):
    def __init__(self, *args):
        self.sync, self.woken = [], 0
        super().__init__(*args)
        k, m = self.k, self.k.m
        k.m.imports['__wake_up'] = self.wake
        k.m.imports['sprintf'] = self.sprintf
        self.answer = 0
        for name in (*OPS.values(), 'disable_irq', 'enable_irq', 'sensor_power'):
            k.m.imports[name if name not in OPS.values() else 'fake_' + name] = self.op(name)
        self.src, self.priv, self.buf = m.alloc(256), m.alloc(1024), m.alloc(1024)
        self.added = False

    def prepare(self, k):
        def hinit(m, info): self.sync.append(info); return 0, None
        k.m.imports['gk_sync_proc_hinit'] = hinit

    def wake(self, m, head):
        self.woken = head - 4
        self.k.seen.append(('wake', self.sync.index(self.woken)))
        return 0, None

    def sprintf(self, m, to, form, value):
        assert m.cstr(form) in ('%08x', '%08lx')
        m.w(to, b'%08x\0' % value)
        return 8, None

    def op(self, name):
        ops = name in OPS.values()
        if not ops:
            def f(m, a): self.k.seen.append((name, a)); return 0, None
        elif name in VALUES:
            def f(m, src, v): self.k.seen.append((name, src == self.src, v)); return self.answer, None
        elif name in ('reset', 'init_hw', 'latch', 'dump'):
            def f(m, src): self.k.seen.append((name, src == self.src)); return self.answer, None
        else:
            def f(m, src, p):
                self.k.seen.append((name, src == self.src, p == self.buf, m.r(p, 32) if p else None))
                if p and name.startswith('get') and not self.answer: m.w(p, bytes(range(1, 5)))
                return self.answer, None
        return f

    def do(self, what, *a):
        k, m = self.k, self.k.m
        k.seen.clear()
        k.left = 30
        out = b''
        if what == 'add':
            m.w(self.src, bytes(256))
            m.w(self.priv, a[0])
            m.w32(self.src + 4, a[1])
            m.w32(self.src + 48, self.priv)
            for at, name in OPS.items(): m.w32(self.src + at, m._import('fake_' + name) if a[2] >> at // 4 - 21 & 1 else 0)
            r = m.call('VI_CORE_Add_Source', self.src)
            out = m.r(self.src, 8)
            self.added = r == 0
        elif what == 'del':
            r = m.call('VI_CORE_Del_Source', self.src)
            self.added = False
        elif what in ('adapter', 'source'):
            cmd, arg, self.answer = a[-3:]
            m.w(self.buf, arg.ljust(1024, b'\x3C'))
            r = m.call('VI_CORE_%s_Cmd' % what.title(), *a[:-3], cmd, self.buf)
            out = m.r(self.buf, 512)
        elif what == 'pm':
            r = m.call('VI_CORE_Pm', a[0])
            # ours turns the interrupts off before the sensors and not after, and has not got 24
            k.seen = sorted(x for x in k.seen if x != ('disable_irq', 24) and x != ('enable_irq', 24))
        elif what == 'frames':
            # the interrupts as such: what the DSP does is not of interest here. The SDK's
            # puts the sensor back on its first channel for the latch; ours leaves it there
            if self.added and m.r32(self.src + 80): return 0
            for irq in a[0]: m.call(k.irqs[irq][0], irq, k.irqs[irq][1])
            while k.tasklets:
                t = k.tasklets.pop(0)
                if a[1]: m.w32(self.src + 64, 0)          # somebody has the sensor
                m.call(m.r32(t + 12), m.r32(t + 16))
                if a[1]: m.w32(self.src + 64, 1)
                m.w32(t + 4, 0)
            r = 0
        elif what == 'count':
            m.w32(self.buf, 0x55555555)
            m.call('VI_IRQ_Get_IRQ_Counter', self.buf)
            r = m.r32(self.buf)
        elif what == 'sync':
            # /proc/goke/video_sync: is there something for its readers, and what
            info = self.woken
            if not info: return 0
            f = next(a for a in range(info + 16, info + 80, 4) if 0x10000000 < m.r32(a) < 0x10200000)
            r = m.call(m.r32(f), self.buf, m.r32(f + 4))
            out = m.r(self.buf, 9), m.r(info + 12, 4)
            m.w32(info + 12, 0)
        elif what == 'ioctl':
            return self.ioctl(*a)
        elif what == 'chip':
            r = 0
            m.w32(m.sym['SYS_Get_ChipID'], 0xE3A00000 | a[0])           # mov r0, #chip
            m.w32(m.sym['SYS_Get_ChipID'] + 4, 0xE12FFF1E)              # bx lr
            m.uc.ctl_remove_cache(m.sym['SYS_Get_ChipID'], m.sym['SYS_Get_ChipID'] + 8)
        return r - (r >> 31 << 32), out, list(k.seen)


def main(hal, sensor, theirs, ours, seed=1, steps=1500):
    rng = random.Random(int(seed))
    sides = [Direct(hal, sensor, x, l) for x, l in ((theirs, 0), (theirs, 0xA5), (ours, 0x5A))]
    added, done = False, {}
    small = lambda n: bytes(rng.choice((0, 1, 2, 3, rng.randrange(256))) for _ in range(n))
    for i in range(int(steps)):
        x = rng.random()
        if x < .04:
            step = ('del',) if added else ('add', rng.randbytes(1024), rng.choice((0, 0, 1)),
                                           rng.getrandbits(33) | rng.choice((0, 0xFFFFFFFF, 0xFFFFFFFF)))
        elif x < .055: step = 'ioctl', rng.choice((0x80046920, 0x40046921, 0x80046921, 0x40046923, 0x40046924) +
            (() if 'pm' in done else (0x80046922,))), struct.pack('<I', rng.choice((0, 0, 1, 2)))
        elif x < .07: step = 'chip', rng.randrange(12)
        elif x < .11 and i > int(steps) / 2: step = 'pm', rng.choice(EVENTS + [0, 5])
        elif x < .22: step = 'frames', [rng.choice((24, 59) if 'pm' in done else (24, 59, 61)) for _ in range(rng.randrange(1, 5))], rng.random() < .2 and added
        elif x < .24: step = ('sync',)
        elif x < .27 and 'pm' not in done: step = ('count',)       # after a suspend the SDK's
        # has lost interrupt 61: it puts it back from memory it never wrote
        elif x < .60:
            cmd = rng.choice((*ADAPTER, 0x1500))
            arg = small(ADAPTER.get(cmd, 8))
            if cmd == 0x1405: arg = struct.pack('<2I', rng.choice((0, 0, 0, 1)), rng.choice(
                (24, 25, 27, 30, 36, 37.125, 42, 74.25, 12, rng.uniform(6, 300))).__mul__(10**6).__int__())
            if cmd == 0x1203: arg = struct.pack('<2I', 3, 0)            # all that sensor.ko asks for
            if cmd in (0x1403, 0x140E): arg = struct.pack('<I', rng.choice((0, 1, 2)))
            step = 'adapter', rng.choice((0, 0, 0, 0, 0, 1)), cmd, arg, 0
        else:
            step = ('source', rng.choice((1, 1, 1, 1, 2)), rng.choice((0, 0, 0, 1, 0xFFFFFFFF)),
                    rng.choice((*SOURCE, *SOURCE, 0x2999)), small(32), rng.choice((0, 0, 0, -5, 3)))
        a, a2, b = (s.do(*step) for s in sides)
        if not same(a, a2, b):
            print('DIFFERS: step %d, %.200s\n SDK  %.600s\n ours %.600s' % (i, step, a, b))
            sys.exit(1)
        if step[0] in ('add', 'del') and a[0] == 0: added = step[0] == 'add'
        done[step[0]] = done.get(step[0], 0) + 1
    k = sides[2].k
    k.m.call('VI_Exit')
    left = {24, 59, 61} & k.irqs.keys()
    if left: sys.exit('ours leaves interrupts behind: %s' % left)
    print('same:', ', '.join('%s %d' % x for x in done.items()))


if __name__ == '__main__':
    main(*sys.argv[1:])
