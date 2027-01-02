#!/usr/bin/env python3
"""Compare our hal.ko with the SDK's, from outside.

  test_hal.py SDK-hal.ko OUR-hal.ko [seed [steps]]

Both run under Unicorn (kosim.py) and get the same calls, the same register
reads and the same words from the DSP. After every call these have to agree:
the register accesses in order, what the DSP would read from memory, the
value returned, and whether the call went to sleep or hit a BUG().
"""
import random
import struct
import sys
from kosim import BUILTIN, Module, Bug, Blocked, PPM, STACK

AHB, APB, BSB = 0xF2000000, 0xF3000000, 0xF5000000
LINEAR = 0x40200000
HDR = PPM + 0x1000
VALUE = {'HAL_DSP_IsCmdqFull', 'HAL_DSP_IsEncToDec', 'HAL_DSP_Init', 'HAL_DSP_Boot',
         'HAL_DSP_Suspend', 'HAL_DSP_SystemEvent', 'HAL_DSP_GetChipId', 'HAL_DSP_GetFwSize',
         'HAL_DSP_GetFwStart', 'HAL_DSP_GetInitDataVirt'}
# numbers and sizes media.ko passes; the SDK's module prints an error for the rest
NUMBERS = [g << 16 | n for g in range(12) for n in range(64)]


class Side:
    def __init__(self, path):
        self.regs, self.timer = {}, False
        const = {'get_ppm_virt': PPM, 'get_ppm_phys': PPM, 'get_apb_virt': APB,
                 'get_ahb_virt': AHB, 'get_bsbmem_virt': BSB, 'get_dspmem_phys': 0xC2A00000,
                 'get_dspmem_size': 0x1500000}
        imports = {k: self.constant(v) for k, v in const.items()}
        for name in ('gk_dsp_readl', 'gk_ddr_readl', 'gk_gpio_get'):
            imports[name] = self.reader(name)
        for name in ('gk_dsp_writel', 'gk_efuse_writel', 'gk_gpio_set_out'):
            imports[name] = lambda m, a, v: 0
        imports.update({
            '__const_udelay': lambda m, n: 0,
            'printk': lambda m, f: (0, None),
            'schedule_timeout': BUILTIN['schedule'],        # the SDK's waits without an end
            'gk_cache_clean_range': lambda m, a, n: (0, None),
            'gk_cache_inv_range': lambda m, a, n: (0, None),
            'gk_phys_to_virt': lambda m, a: (a - LINEAR, None),
            'highres_timer_init': self.timer_init,
            'highres_timer_start': self.timer_start,
            'highres_timer_cancel': lambda m, t: (0, None),
        })
        self.m = Module(path, imports)
        self.m.uc.mem_map(BSB, 0x1000)

    @staticmethod
    def constant(v):
        return lambda m: (v, None)

    def reader(self, name):
        def read(m, a):
            v = self.regs.get(a, 0)
            if isinstance(v, list): v = v.pop(0) if len(v) > 1 else v[0]
            return v, (name, a, v)
        return read

    def timer_init(self, m, t):
        self.timer_at = t
        return 0, None

    def timer_start(self, m, t, _, lo, hi):
        self.timer = True
        return 0, ('timer', hi << 32 | lo)

    def ptr(self, off):
        v = self.m.r32(HDR + off)
        return v and (v | 0xC0000000) - LINEAR

    def call(self, name, *args):
        m = self.m
        m.log.clear()
        try:
            if name == 'timer':
                self.timer = False
                # struct hrtimer: node (rb_node, expires), softexpires, function
                fn = next(m.r32(self.timer_at + o) for o in range(16, 64, 4)
                          if 0x10000000 <= m.r32(self.timer_at + o) < 0x10200000)
                m.call(fn, self.timer_at)
                ret = None
            else:
                ret = m.call(name, *args)
                if name == 'HAL_DSP2_Irq': ret = ret and ret - self.ptr(12)
                elif name not in VALUE: ret = None
                elif name == 'HAL_DSP_IsCmdqFull' or name == 'HAL_DSP_IsEncToDec': ret = ret & 0xFF
        except Bug: ret = 'BUG'
        except Blocked: ret = 'sleeps'
        return ret, list(m.log), self.outside()

    def outside(self):
        """What the DSP can see, with pointers replaced by whether they are set."""
        m = self.m
        h = bytearray(m.r(HDR, 128))
        seen = []
        for off, size in ((4, 3976), (12, 4096), (36, 3976), (52, 32), (64, 32)):
            p = self.ptr(off)
            h[off:off + 4] = b'\1\0\0\0' if p else bytes(4)
            if p:
                b = bytearray(m.r(p, size))
                if off in (4, 36):
                    for i in range(31):        # the SDK's leaves a byte of stack in 0x100d
                        if b[8 + i * 128:][:4] == b'\x0d\x10\0\0': b[8 + i * 128 + 7] = 0
                seen.append(bytes(b))
        return bytes(h), seen, m.r(BSB, 16)


def log_device(ours):
    """/dev/gk_log of ours alone: the SDK's copies the ring in a thread."""
    s = Side(ours)
    m, ring, n = s.m, PPM + 0x2000, 0x10000 // 32
    m.imports['schedule_timeout'] = lambda m, t: (0, None)
    m.w32(STACK + 0xC000 + 8, 0xBF000000)      # thread_info.addr_limit
    task = m.alloc(4096)
    m.w32(STACK + 0xC000 + 12, task)           # and .task
    m.w32(task + 4, STACK + 0xC000)            # task_struct.stack: back to it
    m.uc.mem_map(0x10000, 0x10000)
    read = lambda size: m.r(0x10000, m.call('log_read', 0, 0x10000, size, 0))
    assert m.call('HAL_DSP_Init') == 0
    assert read(4096) == b''
    rec = lambda seq: struct.pack('<8I', seq, *[seq * 7] * 7)
    m.w(ring, b''.join(map(rec, range(1, n + 1))))
    assert read(100) == b''.join(map(rec, (1, 2, 3)))
    got = b''
    while b := read(4096): got += b
    assert got == b''.join(map(rec, range(4, n + 1)))
    m.w(ring, rec(n + 1))                       # the ring goes round
    assert read(4096) == rec(n + 1)
    assert read(4096) == b''
    assert m.call('log_read', 0, 0x10000, 31, 0) == 2**32 - 22
    print('/dev/gk_log reads the ring in order, once')


def booted(ours):
    s = Side(ours)
    m = s.m
    m.alloc(0x1000)
    assert m.call('HAL_DSP_Init') == 0
    for name in ('HAL_DSP_StartDefaultCmd', 'HAL_DSP_EndDefaultCmd'): m.call(name)
    s.regs = {APB + 0x164000: [0xFFFFFFFF, 2]}   # U-Boot's splash firmware stops
    assert m.call('HAL_DSP_Boot', 0) == 0
    return s, m, m.alloc(512)


def timer_once(ours):
    """Ours alone: interrupts that come faster than the timer runs out do not hold commands back."""
    s, m, src = booted(ours)
    m.call('HAL_DSP_Write', 0x20009, src)
    m.w(s.ptr(52), struct.pack('<8I', 0, 0, 0, 0, 0, 0, 0, 0))
    starts = []
    for _ in range(3):
        starts.append(any(x[0] == 'timer' for x in s.call('HAL_DSP2_Irq')[1]))
        m.w32(s.timer_at + 40, 1)               # struct hrtimer.state: enqueued
    assert starts == [True, False, False], starts
    assert m.r(s.ptr(4), 8) == bytes(8)
    s.call('timer')
    assert struct.unpack('<3I', m.r(s.ptr(4), 12)) == (1, 1, 0x1008), m.r(s.ptr(4), 12).hex()
    print('the timer for the commands is set once, and then the DSP has them')


def stalled(ours):
    """Ours alone: a DSP that takes no commands holds nobody up, and can be booted again."""
    s, m, src = booted(ours)
    waits = []
    m.imports['schedule_timeout'] = lambda m, t: (waits.append(t) or 0, None)
    for _ in range(100): assert s.call('HAL_DSP_Write', 0x20009, src)[0] is None
    for name in ('HAL_DSP_StartCmdblk', 'HAL_DSP_EndCmdblk', 'HAL_DSP_WaitCmdqEmpty'): assert s.call(name)[0] is None
    assert len(waits) == 1, waits
    log = s.call('HAL_DSP_Stop')[1]
    assert ('gk_dsp_writel', APB + 0x160000) in [x[:2] for x in log], log
    for off in (4, 12, 52, 64): assert not any(m.r(s.ptr(off), 32))
    assert m.call('HAL_DSP_Boot', 0) == 0
    s.call('HAL_DSP_Write', 0x20009, src)
    s.call('HAL_DSP2_Irq')
    s.call('timer')
    assert m.r32(s.ptr(4)) == m.r32(s.ptr(4) + 4) == 1
    print('a DSP that takes no commands holds nobody up, and boots again')


def main(theirs, ours, seed=1, steps=6000):
    sides = [Side(theirs), Side(ours)]
    for s in sides:
        s.src = s.m.alloc(512)
        s.m.alloc(0x1000)
    rng = random.Random(seed)
    counts = {}

    def both(name, *args, may=(), why=''):
        a, b = (s.call(name, *(s.src if x == 'src' else x for x in args)) for s in sides)
        what = '%s%r %s' % (name, args, why)
        for x, y, part in zip(a, b, ('result', 'registers', 'memory')):
            if x != y:
                print('DIFFERS in %s: %s' % (part, what))
                if part == 'memory':
                    for i, (p, q) in enumerate(zip([a[2][0], *a[2][1], a[2][2]], [b[2][0], *b[2][1], b[2][2]])):
                        d = [j for j in range(len(p)) if p[j] != q[j]]
                        if d: print(' area %d at %s: %s / %s' % (i, d[:8], p[d[0] & ~7:][:16].hex(), q[d[0] & ~7:][:16].hex()))
                elif part == 'registers':
                    i = next((i for i, (p, q) in enumerate(zip(x, y)) if p != q), min(len(x), len(y)))
                    print(' at %d of %d/%d: SDK %r\n ours %r' % (i, len(x), len(y), x[i:i + 4], y[i:i + 4]))
                else: print(' SDK  %r\n ours %r' % (x, y))
                sys.exit(1)
        if a[0] in ('BUG', 'sleeps') and a[0] not in may:
            sys.exit('%s: %s in both, the test is wrong' % (what, a[0]))
        counts[name] = counts.get(name, 0) + 1
        return a[0]

    def data(b):
        for s in sides: s.m.w(s.src, b)

    def dsp(status=None, mode=None, seq=0):
        for s in sides:
            if status is not None:
                s.m.w(s.ptr(52), struct.pack('<8I', status[0], status[1], 0, status[2], 0, 0, 0, 0))
            if mode is not None: s.m.w32(s.ptr(12), mode)

    def regs(d):
        for s in sides: s.regs = {k: list(v) if isinstance(v, list) else v for k, v in d.items()}

    # the chips
    gk7 = 0x474B37
    for word in (b'0101', b'S101', b'S201', b'C201', b'9999'):
        for second in (gk7, 0):
            for ddr in (0x100340, 1):
                for gpio in (0, 1):
                    regs({APB + 0x160188: int.from_bytes(word, 'little'), APB + 0x16018C: second,
                          AHB + 0x2004: ddr, 39: 1, 40: gpio})
                    both('HAL_DSP_GetChipId', why='%s %#x ddr %#x' % (word, second, ddr))
    regs({})
    for name in ('HAL_DSP_GetFwSize', 'HAL_DSP_GetFwStart', 'HAL_DSP_GetInitDataVirt'): both(name)
    a, b = ([s.m.r(s.m.call('HAL_Get_FwInfo'), 76)] for s in sides)
    assert a == b, (a, b)
    both('HAL_DSP_SetFwLoaded')
    for s in sides: s.m.w(PPM + 0x20020, bytes.fromhex('0a1b2c3d4e5f6071'))
    a, b = (s.m.r(s.m.call('HAL_DSP_GetFwVersion'), 12) for s in sides)
    assert a == b, (a, b)

    both('HAL_DSP_Init')
    both('HAL_DSP_SetDebugLevel', 0x12345678)

    def writes(names, n):
        for _ in range(n):
            if rng.random() < .7:
                num = rng.choice(NUMBERS)
                data(rng.randbytes(160))
                both('HAL_DSP_Write', num, 'src', may=('sleeps', ))
            else:
                size = 4 * rng.randint(1, 32)
                data(rng.randbytes(160))
                both(rng.choice(names), 'src', size, may=('sleeps',))

    isp = sorted(n for n in sides[0].m.sym if n.startswith('HAL_ISP_'))
    assert len(isp) == 32 and all(n in sides[1].m.sym for n in isp)

    # every command once with each bit set, into the block of defaults
    for num in NUMBERS:
        for d in [bytes(160), b'\xff' * 160] + [rng.randbytes(160) for _ in range(6)]:
            both('HAL_DSP_StartDefaultCmd')
            data(d)
            both('HAL_DSP_Write', num, 'src', why=d.hex()[:16])
            both('HAL_DSP_EndDefaultCmd')
    for n in isp:
        both('HAL_DSP_StartDefaultCmd'); data(rng.randbytes(160)); both(n, 'src', 64); both('HAL_DSP_EndDefaultCmd')

    # a boot that takes over from the splash logo, and its ways to fail
    for state in ([0], [0xFFFFFFFF, 7], [0, 0xFFFFFFFF, 0, 2]):
        for s in sides: s.m.w32(s.m.sym['gk_boot_splash_logo'], 1)
        regs({APB + 0x164000: state})
        both('HAL_DSP_Suspend')
        regs({APB + 0x164000: state})
        both('HAL_DSP_Boot', 0)
        a, b = (s.m.r32(s.m.sym['gk_boot_splash_logo']) for s in sides)
        assert a == b
    regs({})
    both('HAL_DSP_Suspend')
    both('HAL_DSP_StartDefaultCmd'); writes(isp, 10); both('HAL_DSP_EndDefaultCmd')
    both('HAL_DSP_Boot', 0)

    # the queue against a DSP that is random but mostly does its job
    mode, state = 0, 'on'
    for step in range(steps):
        x = rng.random()
        if state == 'on' and x < .02:
            both('HAL_DSP_StartCmdblk'); state = 'block'; left = rng.randint(0, 14)
        elif state == 'block' and x < .5:
            # no more than the SDK's own limits; past those both BUG()
            if left: writes(isp, 1); left -= 1
            elif both('HAL_DSP_EndCmdblk', may=('sleeps',)) != 'sleeps': state = 'on'
        elif state == 'on' and x < .30: writes(isp, rng.randint(1, 4))
        elif state == 'on' and x < .36: both('HAL_DSP_DecodeBitsUpdate', *(rng.getrandbits(32) for _ in range(3))) \
            if not both('HAL_DSP_IsCmdqFull', 1) else None
        elif x < .40: both('HAL_DSP_IsCmdqFull', rng.randint(0, 40))
        elif x < .41: both('HAL_DSP_SetDebugLevel', rng.getrandbits(32), may=('sleeps',))
        elif x < .42: both('HAL_DSP_WaitCmdqEmpty', may=('sleeps',))
        elif x < .44 and state == 'on':
            if both('HAL_DSP_StartChangeMode', rng.randint(0, 1), may=('sleeps',)) != 'sleeps': state = 'change'
        elif x < .50 and state == 'change': both('HAL_DSP_EndChangeMode'); state = 'on'
        elif x < .51: both('HAL_DSP_SetTemporalFilter', rng.getrandbits(32))
        elif x < .52:
            regs({APB + 0x110000: rng.getrandbits(32), APB + 0x110068: rng.getrandbits(32)})
            both('HAL_DSP_AdapterMipiReset'); both('HAL_DSP_AdapterReset')
            both('HAL_DSP_AdapterMipiPhyEnable', rng.randint(0, 7)); both('HAL_DSP_Reset')
        elif x < .525 and state == 'on':
            both('HAL_DSP_SystemEvent', 0x80000002)
            if rng.random() < .5: both('HAL_DSP_SystemEvent', 0x40000002)
            else:
                # the counters in the messages, with the drop somewhere
                drop = rng.randint(0, 16)
                for s in sides:
                    s.m.w(s.ptr(36) + 8 + 31 * 128 - 8, bytes(8))
                    for i in range(16): s.m.w32(s.ptr(12) + i * 256 + 4, 100 + i - (16 if i >= drop else 0))
                both('HAL_DSP_SystemEvent', 0x40000003)
            both('HAL_DSP_SystemEvent', 5)
        elif sides[0].timer and x < .8:
            both('timer')
        else:
            r = rng.random()
            seq = sides[0].m.r32(sides[0].ptr(4))
            want = sides[0].m.r32(sides[0].ptr(12))
            if want == 3 and r < .7: mode = rng.randint(0, 1)
            elif r < .03: mode = rng.choice((0, 1, 2))
            else: mode = None
            dsp(status=(rng.choice((0, 1, 2)), rng.choice((0, 1)),
                        seq if rng.random() < .85 else rng.randint(0, 3)), mode=mode)
            both('HAL_DSP2_Irq')
            both('HAL_DSP_IsEncToDec')
        assert sides[0].timer == sides[1].timer
    print('same in %d calls: %s' % (sum(counts.values()),
          ', '.join('%s %d' % (k.replace('HAL_DSP_', ''), v) for k, v in sorted(counts.items()) if 'ISP' not in k)))


if __name__ == '__main__':
    log_device(sys.argv[2])
    timer_once(sys.argv[2])
    stalled(sys.argv[2])
    main(*sys.argv[1:3], *map(int, sys.argv[3:]))
