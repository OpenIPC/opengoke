"""The camera around media.ko, for kosim.py: as much of the kernel, the DSP and
an OV9732 as it takes for the modules to come up and stream.

The DSP is the protocol and no more, as in a message a frame, an acknowledged
command block, and a descriptor with a made-up picture for each running stream.
What the modules do is in `seen`: register writes, and every command the DSP
got. Time stands still except in tick(), which is one frame.
"""
import math
import os
import struct
from kosim import Module, Later, Blocked, STACK, PPM, REGS

AHB, APB, BSB, DSPMEM = 0xF2000000, 0xF3000000, 0xF5000000, 0xF6000000
BSB_PHYS, BSB_SIZE, DSP_PHYS, DSP_SIZE = 0xC2600000, 0x200000, 0xC2800000, 0x17F0000
LINEAR, HDR, FRAME = 0x40200000, PPM + 0x1000, 40000000
EFAULT = 14
MODULES = ('hal', 'media', 'sensor')
u32 = lambda b, o=0: struct.unpack_from('<I', b, o)[0]


class Fault(RuntimeError):
    """The module had the CPU do something at an address without memory."""


def virt(a):
    """Where the modules see a DSP or physical address."""
    a |= 0xC0000000
    for phys, v, size in ((PPM, PPM, 0x200000), (BSB_PHYS, BSB, BSB_SIZE), (DSP_PHYS, DSPMEM, DSP_SIZE)):
        if phys <= a < phys + size: return a - phys + v
    return a - LINEAR


def phys(a):
    for p, v, size in ((PPM, PPM, 0x200000), (BSB_PHYS, BSB, BSB_SIZE), (DSP_PHYS, DSPMEM, DSP_SIZE)):
        if v <= a < v + size: return a - v + p
    return (a + LINEAR) & 0xFFFFFFFF


class OV9732:
    addr = 0x36

    def __init__(self):
        self.regs, self.at = {0x300A: 0x97, 0x300B: 0x32, 0x380C: 6, 0x380D: 0x72, 0x380E: 2, 0x380F: 0xEE}, 0

    def write(self, b):
        if len(b) < 2: return           # sensor.ko before it has its tables
        self.at = b[0] << 8 | b[1]
        for i, v in enumerate(b[2:]): self.regs[self.at + i] = v

    def read(self, n):
        return bytes(self.regs.get(self.at + i, 0) for i in range(n))


class Dsp:
    """gk-dsp of the QEMU model, without pictures."""
    def __init__(self, machine):
        self.k, self.on, self.silent = machine, False, False
        self.seq = self.messages = self.slots = self.at = 0
        self.streams, self.frame, self.session = {}, {}, {}
        self.limit = 0              # what it complains about
        self.idle = False           # told to do nothing, until there is video again

    def block(self, a, first=False):
        m = self.k.m
        seq, n = struct.unpack('<2I', m.r(a, 8))
        if not first and seq == self.seq: return
        self.seq = seq if not first else self.seq
        for i in range(min(n, 31)):
            c = m.r(a + 8 + i * 128, 128)
            self.k.seen.append(('command', c))
            code = u32(c)
            stream, code = code >> 30, code & 0x3FFFFFFF
            if code in (0x1008, 0x3001): self.idle = code == 0x1008
            if code == 0x1008:          # its next picture is the first again
                self.slots = self.at = 0
                self.session.clear()
            if code in (0x3004, 0x4006):
                self.streams[stream] = jpeg = code == 0x4006
                self.frame[stream] = 0
                self.session[stream, jpeg] = self.session.get((stream, jpeg), -1) + 1
            elif code == 0x3007 and stream in self.streams:
                self.describe(stream, 0xFFFFFFFF, 0xFFFFFF, 0, 0xFFFFFFFF)
                del self.streams[stream]

    def describe(self, stream, a, size, kind, pts):
        m = self.k.m
        dd = virt(m.r32(HDR))
        ring, n = m.r32(dd + 0x28), m.r32(dd + 0x34) // 32
        if not n: return
        m.w(virt(ring) + self.slots % n * 32, struct.pack('<4I2B14x', self.frame[stream], pts, a, size << 8 | kind,
            stream << 6, self.session[stream, self.streams[stream]] & 15))
        self.slots += 1

    def power(self, on):
        if on and not self.on and self.k.m.r32(HDR + 36): self.block(virt(self.k.m.r32(HDR + 36)), True)
        if not on:
            self.seq = self.messages = self.slots = self.at = 0
            self.idle = False
            for d in (self.streams, self.frame, self.session): d.clear()
        self.on = on

    def tick(self):
        m = self.k.m
        if m.r32(HDR + 4): self.block(virt(m.r32(HDR + 4)))
        dd = virt(m.r32(HDR))
        bsb, size = m.r32(dd + 0x20), m.r32(dd + 0x2C)
        for s, jpeg in sorted(self.streams.items()):
            if not size: break
            n = 256 + 64 * s
            m.w(virt(bsb) + self.at, bytes((i + self.slots) & 255 for i in range(n)))
            self.describe(s, bsb + self.at, n, 5 if jpeg else 1, self.frame[s] * 3600)
            self.frame[s] += 1
            self.at = (self.at + n) % (size - 1024)
        q = m.r32(HDR + 12)
        self.messages += 1
        msg = bytearray(256)
        for o, v in ((4, self.messages), (0x18, bsb + self.at), (0x48, not self.idle), (0x60, self.slots),
                     (0x80, self.limit), (0x74, 6 if self.idle else bool(self.streams)), (0x78, bool(self.streams))):
            struct.pack_into('<I', msg, o, v)
        for s in self.streams: msg[0x98 + 2 * s] = 1
        struct.pack_into('<6I', msg, 0xB8, 0x1001, 480, 0x2003, 0x3005, 7, 0x5A03)        # what moves
        m.w(virt(q) + (self.messages - 1) % 16 * 256, msg)
        info = m.r32(HDR + 52)
        if info:
            m.w32(virt(info) + 12, self.seq); m.w32(virt(info), 0); m.w32(virt(info) + 4, 1)


CHIPS = {'GK7101': 0x31303130, 'GK7102C-A': 0x31303243}


class Machine:
    chip = CHIPS[os.environ.get('CHIP', 'GK7102C-A')]

    def __init__(self, paths, sensor=None):
        self.seen, self.said, self.unknown = [], [], set()
        self.regs = {APB + 0x160188: self.chip, APB + 0x16018C: 0x474B37, AHB + 0x2004: 0,
                     APB + 0x164000: 2, 39: 1, 40: 1}
        self.now, self.irqs, self.timers, self.tasklets, self.idr = 0, {}, {}, [], {}
        self.threads, self.devs, self.cdevs, self.fops, self.drvdata = [], {}, {}, {}, {}
        self.i2c, self.sensor = [], sensor or OV9732()
        self.mmap, self.maps, self.left = 0x50000000, [], 200
        self.held = 0               # times that the DSP was put in reset
        self.largest = 1 << 22      # what kmalloc finds in one piece
        names = [n[2:] for n in dir(self) if n.startswith('k_')]
        imports = Everything(self, {n: getattr(self, 'k_' + n) for n in names})
        for n, v in {'get_ppm_virt': PPM, 'get_ppm_phys': PPM, 'get_apb_virt': APB, 'get_ahb_virt': AHB,
                     'get_bsbmem_virt': BSB, 'get_bsbmem_phys': BSB_PHYS, 'get_bsbmem_size': BSB_SIZE,
                     'get_dspmem_virt': DSPMEM, 'get_dspmem_phys': DSP_PHYS, 'get_dspmem_size': DSP_SIZE,
                     'get_audio_clk_freq': 12288000, 'get_gk_proc_dir': 0}.items():
            imports[n] = constant(v)
        self.m = m = Module(list(paths), imports)
        self.dsp = Dsp(self)
        # kmalloc's caches: each is its size
        sizes = m.sym.get('malloc_sizes')
        for i, n in enumerate([32, 64, 96, 128, 192] + [256 << k for k in range(14)]):
            if sizes: m.w(sizes + 8 * i, struct.pack('<2I', n, n))
        for n in ('jiffies', 'gk_boot_splash_logo'):        # variables, not functions
            if n in m.sym: m.w32(m.sym[n], 0)
        for a, size in ((BSB, BSB_SIZE), (DSPMEM, 0x1800000)): m.uc.mem_map(a, size)
        m.w32(STACK + 0xC000 + 8, 0xBF000000)           # thread_info.addr_limit
        task = m.alloc(4096)
        m.w32(STACK + 0xC000 + 12, task)
        m.w32(task + 4, STACK + 0xC000)
        self.pages, self.direct, self.copies = set(), set(), []

    # user memory, 0x40000000..0x7FFFFFFF: there as soon as it is used, with a
    # pattern in it that shows what was left unwritten
    def user(self, a, n):
        if not 0x40000000 <= a <= 0x7FFFFFFF - n: return False
        for p in range(a >> 12, (a + n >> 12) + 1):
            if p not in self.pages:
                self.pages.add(p)
                self.m.uc.mem_map(p << 12, 4096)
                self.m.w(p << 12, bytes((p * 7 + i * 13) & 255 for i in range(256)) * 16)
        return True

    def k_memcpy(self, m, d, s, n):
        """The SDK's ISP_Ioctl copies some tables from the user with it."""
        for a in (d, s):
            if 0x40000000 <= a < 0x80000000:
                self.direct.add((a, n))
                self.user(a, n)
        m.w(d, m.r(s, n)) if n else None
        return d, None

    def k___copy_from_user(self, m, d, s, n):
        if not self.user(s, n):
            self.said.append('copy_from_user %#x+%#x' % (s, n))
            return n, None
        self.copies.append(('from', s, n))
        m.w(d, m.r(s, n)) if n else None
        return 0, None

    def k___copy_to_user(self, m, d, s, n):
        if not self.user(d, n):
            self.said.append('copy_to_user %#x+%#x' % (d, n))
            return n, None
        self.copies.append(('to', d, n))
        m.w(d, m.r(s, n)) if n else None
        return 0, None

    # these two have a convention of their own: the value is in r2
    def k___get_user_4(self, m, p):
        if not self.user(p, 4): return -EFAULT, None
        self.copies.append(('from', p, 4))
        m.uc.reg_write(REGS[2], m.r32(p))
        return 0, None
    def put(size):
        def f(self, m, p):
            if not self.user(p, size): return -EFAULT, None
            self.copies.append(('to', p, size))
            m.w(p, struct.pack('<I', m.uc.reg_read(REGS[2]))[:size])
            return 0, None
        return f
    k___put_user_1, k___put_user_4 = put(1), put(4)
    del put

    # memory and strings
    def k_kmem_cache_alloc(self, m, n, flags):
        if n > self.largest: return 0, None
        a = m.alloc(n, 4096) if n >= 4096 else m.alloc(n)
        if flags & 0x8000: m.w(a, bytes(n))                 # __GFP_ZERO
        return a, None
    k___kmalloc = k_kmem_cache_alloc
    def k_vmalloc(self, m, n): return m.alloc(n), None
    def k_dma_alloc_coherent(self, m, dev, n, handle, flags):
        a = m.alloc(n, 4096)
        m.w32(handle, phys(a))
        return a, None
    def k_gk_phys_to_virt(self, m, a): return virt(a), None
    def k_gk_virt_to_phys(self, m, a): return phys(a), None
    def k_gk_cache_clean_range(self, m, a, n):
        # by virtual address: a fault, in the kernel, where there is no page
        if a < 0x80000000 or a + n > 0xFFFFFFFF:
            if not any(lo <= a and a + n <= hi for lo, hi in self.maps): raise Fault('%#x+%#x' % (a, n))
        return 0, None
    def k_strlen(self, m, s): return len(m.cstr(s)), None
    def k_strcmp(self, m, a, b): return (m.cstr(a) > m.cstr(b)) - (m.cstr(a) < m.cstr(b)), None
    def k_memcmp(self, m, a, b, n):
        a, b = m.r(a, n), m.r(b, n)
        return (a > b) - (a < b), None
    def k_gcd(self, m, a, b): return math.gcd(a, b), None
    def k_strlcpy(self, m, d, s, n):
        b = m.cstr(s).encode('latin1')
        m.w(d, b[:n - 1] + b'\0') if n else None
        return len(b), None
    def k___aeabi_idiv(self, m, a, b): return self.div(a, b)[0], None
    def k___aeabi_idivmod(self, m, a, b): return self.two(*self.div(a, b))
    def k___aeabi_uidivmod(self, m, a, b): return self.two(a // b, a % b)
    def div(self, a, b):
        a, b = (x - (x >> 31 << 32) for x in (a, b))
        q = abs(a) // abs(b) * (1 if (a < 0) == (b < 0) else -1)
        return q, a - q * b
    def two(self, q, r):
        from unicorn import arm_const as A
        self.m.uc.reg_write(A.UC_ARM_REG_R1, r & 0xFFFFFFFF)
        return q, None
    def k___do_div64(self, m):
        # r0:r1 by r4: quotient in r2:r3, remainder in r1 (r0 is the low word)
        from unicorn import arm_const as A
        lo, hi, by = (m.uc.reg_read(x) for x in (A.UC_ARM_REG_R0, A.UC_ARM_REG_R1, A.UC_ARM_REG_R4))
        q, r = divmod(hi << 32 | lo, by)
        m.uc.reg_write(A.UC_ARM_REG_R2, q & 0xFFFFFFFF)
        m.uc.reg_write(A.UC_ARM_REG_R3, q >> 32)
        m.uc.reg_write(A.UC_ARM_REG_R1, r)
        return lo, None
    def k_printk(self, m, f):
        self.said.append(m.cstr(f).strip())
        return 0, None

    # registers
    def reader(name):
        def f(self, m, a): return self.regs.get(a, 0), None
        return f
    def writer(name):
        def f(self, m, a, v):
            # a core that was let go reads 0
            self.regs[a] = 0 if a in (APB + 0x150000, APB + 0x160000) and v == 0xF else v
            self.seen.append((name, a, v))
            if a == APB + 0x160000 and v != 0xF: self.held += 1
            if a == APB + 0x160000: self.dsp.power(v == 0xF)
            return 0, None
        return f
    for n in ('dsp', 'ddr', 'vout', 'rct'): locals()['k_gk_%s_readl' % n] = reader(n)
    for n in ('dsp', 'ddr', 'vout', 'rct', 'efuse'): locals()['k_gk_%s_writel' % n] = writer(n)
    k_gk_gpio_get = reader('gpio')
    k_gk_gpio_set_out = writer('gpio')
    del reader, writer, n

    # /proc: the SDK's gives up the interrupts of a file it cannot make
    def k_create_proc_entry(self, m, name, mode, parent): return m.alloc(128), None
    def k_proc_create_data(self, m, name, mode, parent, fops): return m.alloc(128), None
    def k_proc_mkdir(self, m, name, parent): return m.alloc(128), None

    # ids
    def k_idr_pre_get(self, m, i, flags): return 1, None
    def k_idr_get_new_above(self, m, i, p, start, out):
        d = self.idr.setdefault(i, {})
        n = next(x for x in range(start, 1000) if x not in d)
        d[n] = p
        m.w32(out, n)
        return 0, None
    def k_idr_find(self, m, i, n): return self.idr.get(i, {}).get(n, 0), None
    def k_idr_remove(self, m, i, n): self.idr.get(i, {}).pop(n, 0); return 0, None
    def k_dev_set_drvdata(self, m, d, p): self.drvdata[d] = p; return 0, None
    def k_dev_get_drvdata(self, m, d): return self.drvdata.get(d, 0), None

    # waiting
    def wait(self, done, frames=50):
        def f():
            for _ in range(frames):
                if done(): return True
                self.tick()
            return done()
        return f
    def k_complete(self, m, c): m.w32(c, m.r32(c) + 1); return 0, None
    def k_complete_all(self, m, c): m.w32(c, 1 << 30); return 0, None
    def k_completion_done(self, m, c): return m.r32(c) != 0, None
    def k_up(self, m, s): m.w32(s, m.r32(s) + 1); return 0, None
    def take(self, a, late=0):
        f = self.wait(lambda: self.m.r32(a))
        def g():
            if not f():
                if late is None: raise Blocked
                return late
            self.m.w32(a, self.m.r32(a) - 1)
            return 1 if late == 0 else 0
        return Later(g)
    def k_wait_for_completion(self, m, c): return self.take(c, None)
    def k_wait_for_completion_interruptible(self, m, c): return self.take(c, None)
    def k_wait_for_completion_interruptible_timeout(self, m, c, t): return self.take(c)
    def k_down_interruptible(self, m, s): return self.take(s, None)
    def k_down_trylock(self, m, s):
        n = m.r32(s)
        if n: m.w32(s, n - 1)
        return int(not n), None
    def k_schedule(self, m): return Later(lambda: self.tick())
    def k_schedule_timeout(self, m, t):
        if self.dsp.silent: return 0, None
        return Later(lambda: self.tick() or 1)
    def k_msleep(self, m, ms): return Later(lambda: [self.tick() for _ in range(ms // 40)] and 0)
    def k_do_gettimeofday(self, m, p):
        m.w(p, struct.pack('<2I', self.now // 10**9, self.now % 10**9 // 1000)); return 0, None
    def k_get_hwtimer_output_ticks(self, m, p):
        m.w(p, struct.pack('<Q', self.now * 9 // 100000)); return 0, None

    # interrupts, timers, threads
    def k_request_threaded_irq(self, m, irq, handler, thread, flags):
        self.irqs[irq] = handler, m.arg(5)
        return 0, ('irq', irq)
    def k_gk_register_event_notifier(self, m, block): self.notifier = block; return 0, None
    def irq_switch(name):
        def f(self, m, irq): self.seen.append((name, irq)); return 0, None
        return f
    k_disable_irq, k_enable_irq = irq_switch('disable_irq'), irq_switch('enable_irq')
    del irq_switch
    def k_free_irq(self, m, irq, dev): self.irqs.pop(irq, 0); return 0, None
    def k_highres_timer_init(self, m, t, clock, mode): return 0, None
    def k_highres_timer_start(self, m, t, pad, lo, hi):
        self.timers[t] = hi << 32 | lo
        if m.arg(4) & 1: self.timers[t] += self.now
        return 0, None
    def k_highres_timer_cancel(self, m, t): return self.timers.pop(t, 0) != 0, None
    def k_tasklet_init(self, m, t, f, data): m.w(t, struct.pack('<5I', 0, 0, 0, f, data)); return 0, None
    def k___tasklet_schedule(self, m, t): self.tasklets.append(t); return 0, None
    def k_kernel_thread(self, m, f, arg, flags): self.threads.append((f, arg)); return 100, None
    def k_kthread_create_on_node(self, m, f, arg, node): self.threads.append((f, arg)); return m.alloc(64), None

    def tick(self):
        m = self.m
        self.left -= 1
        if self.left < 0: raise Blocked
        self.now += FRAME
        if 'jiffies' in m.sym: m.w32(m.sym['jiffies'], self.now // 10**7)
        for t in [t for t, at in self.timers.items() if at <= self.now]:
            self.timers.pop(t, None)
            # struct hrtimer: rb_node, expires, softexpires, function
            f = next(m.r32(t + o) for o in range(16, 64, 4) if 0x10000000 <= m.r32(t + o) < 0x10200000)
            m.interrupt(f, t)
        if self.dsp.on and not self.dsp.silent:
            self.dsp.tick()
            for irq in (61, 24, 59, 25):
                if irq in self.irqs: m.interrupt(self.irqs[irq][0], irq, self.irqs[irq][1])
        while self.tasklets:
            t = self.tasklets.pop(0)
            m.interrupt(m.r32(t + 12), m.r32(t + 16))
            m.w32(t + 4, 0)

    # I2C
    def k_i2c_register_driver(self, m, owner, drv): self.i2c.append(drv); return 0, None
    def transfer(self, m, adapter, msgs, n):
        for i in range(n):
            addr, flags, size, _, buf = struct.unpack('<4HI', m.r(msgs + 12 * i, 12))
            if addr != self.sensor.addr: return -6, None
            if flags & 1: m.w(buf, self.sensor.read(size))
            else:
                b = m.r(buf, size)
                self.seen.append(('i2c', b))
                self.sensor.write(b)
        return n, None
    k_i2c_transfer = k_i2c_transfer_noevent = transfer

    # the camera's start, and its user
    def region(self, m, dev, n, name):
        for i in range(n): self.devs[dev + i] = m.cstr(name) + '+%d' % i * (i > 0)
        return 0, None
    def k_alloc_chrdev_region(self, m, out, minor, n, name):
        m.w32(out, 0xFA00000 + len(self.devs))
        return self.region(m, m.r32(out), n, name)
    def k_register_chrdev_region(self, m, dev, n, name): return self.region(m, dev, n, name)
    def k_cdev_init(self, m, cdev, fops): self.cdevs[cdev] = fops; return 0, None
    def k_cdev_add(self, m, cdev, dev, n): self.fops[self.devs[dev]] = self.cdevs[cdev]; return 0, None
    def k_do_mmap(self, m, file, addr, size, prot):
        def f():
            a = self.mmap
            self.mmap += size + 0xFFF & ~0xFFF
            self.maps.append((a, self.mmap))
            vma = m.alloc(128)
            m.w(vma, struct.pack('<3I', 0, a, self.mmap))
            r = m.interrupt(self.op('mmap'), self.file, vma)
            return r or a
        return Later(f)
    def k_remap_pfn_range(self, m, vma, a, pfn, size):
        self.seen.append(('mmap', pfn << 12, size))
        return 0, None

    def op(self, name):
        """A member of the file_operations of /dev/gk_video."""
        return self.m.r32(self.fops['gk_video'] + {'ioctl': 32, 'mmap': 40, 'open': 44, 'release': 52}[name])

    def start(self):
        """insmod, in load_goke's order, and the sensor found on the bus."""
        for f in self.m.inits:
            r = self.m.call(f)
            if r: raise RuntimeError('insmod: %d' % (r - (r >> 31 << 32)))
        client = self.m.alloc(512)
        self.m.w(client + 2, struct.pack('<H', self.sensor.addr))
        self.m.w(client + 4, b'sensor\0')
        self.m.w32(client + 24, self.m.alloc(512))
        # struct i2c_driver: class, attach_adapter, detach_adapter, probe; sensor.ko's is the last
        r = self.m.call(self.m.r32(self.i2c[-1] + 12), client, 0)
        if r: raise RuntimeError('sensor probe: %d' % (r - (r >> 31 << 32)))

    def open(self):
        self.left = 200
        self.inode, self.file = self.m.alloc(512), self.m.alloc(256)
        r = self.m.call(self.op('open'), self.inode, self.file)
        assert r == 0, r

    def ioctl(self, cmd, arg, frames=200):
        self.left = frames          # what it may wait
        r = self.m.call(self.op('ioctl'), self.file, cmd, arg)
        return r - (r >> 31 << 32)


def constant(v):
    return lambda m: (v, None)


class Everything(dict):
    """Kernel functions; one without a model does nothing and is noted."""
    def __init__(self, machine, d):
        super().__init__(d)
        self.machine = machine

    def get(self, name, default=None):
        from kosim import BUILTIN
        if name in self: return self[name]
        if name in BUILTIN: return BUILTIN[name]
        def nothing(m): return 0, None
        self.machine.unknown.add(name)
        return nothing
