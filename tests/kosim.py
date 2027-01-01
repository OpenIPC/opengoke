"""Run functions of an ARM kernel module under Unicorn, without a kernel.

The module is relocated into memory and every symbol it imports becomes a
Python callable. Two builds with the same exports (the vendor's and ours) can
then be driven with the same calls, and everything they do to the outside
compared: calls into the kernel with their arguments, and memory.
"""
import struct
from elftools.elf.elffile import ELFFile
from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE, UC_PROT_ALL
from unicorn import arm_const as A

BASE, STUB, STACK, RET = 0x10000000, 0x0F000000, 0x0E000000, 0x0F0FFFF0
HEAP = 0x80100000            # linear map: physical is this + 0x40200000
PPM = 0xC0000000             # get_ppm_virt() of this model; physical 0xC0000000
REGS = (A.UC_ARM_REG_R0, A.UC_ARM_REG_R1, A.UC_ARM_REG_R2, A.UC_ARM_REG_R3)


class Bug(Exception):
    """The module executed BUG()."""


class Blocked(Exception):
    """The module went to sleep until something wakes it."""


class Later:
    """What an import does that runs the module again: a function for after
    it has stopped, which gives the value the import returns."""
    def __init__(self, f): self.f = f


class Module:
    """One module, or several that link against the ones before them. In
    "media.ko+vi.o" the functions of vi.o replace those of media.ko."""
    def __init__(self, path, imports=None):
        self.uc = uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
        uc.reg_write(A.UC_ARM_REG_CPSR, 0x13)          # SVC, interrupts on
        uc.mem_map(BASE, 0x200000, UC_PROT_ALL)
        uc.mem_map(STUB, 0x100000, UC_PROT_ALL)
        uc.mem_map(STACK, 0x10000, UC_PROT_ALL)
        uc.mem_map(PPM, 0x200000, UC_PROT_ALL)
        uc.mem_map(HEAP, 0x1000000, UC_PROT_ALL)
        self.heap, self.log, self.imports = HEAP, [], {} if imports is None else imports
        self.stubs, self.sym = {}, {}
        self.at, self.later, self.inits = BASE, None, []
        for p in [path] if isinstance(path, str) else path:
            whole, *parts = p.split('+')
            self._load(whole)
            theirs = {n: self.local[n] for n in self.functions}
            for part in parts: self._swap(part, theirs)
        self.hook = uc.hook_add(UC_HOOK_CODE, self._stub, begin=STUB, end=STUB + 0xFFFFF)
        self.quiet = False
        self.litter = None      # bytes to leave on the free stack whenever an import is called

    # memory
    def r(self, a, n): return bytes(self.uc.mem_read(a, n))
    def w(self, a, b): self.uc.mem_write(a, bytes(b))
    def r32(self, a): return struct.unpack('<I', self.r(a, 4))[0]
    def w32(self, a, v): self.w(a, struct.pack('<I', v & 0xFFFFFFFF))
    def cstr(self, a):
        s = b''
        while (c := self.r(a + len(s), 1)) != b'\0': s += c
        return s.decode('latin1')
    def alloc(self, n, align=256):
        self.heap = (self.heap + align - 1) & -align
        a = self.heap
        self.heap += n
        return a

    def _load(self, path):
        e = ELFFile(open(path, 'rb'))
        at, self.sec, self.local = self.at, {}, {}
        for i, s in enumerate(e.iter_sections()):
            if s['sh_flags'] & 2 and s['sh_size']:
                al = max(s['sh_addralign'], 16)
                at = (at + al - 1) & -al
                self.sec[i] = at
                self.local['section:' + s.name] = at
                if s['sh_type'] != 'SHT_NOBITS':
                    self.w(at, s.data())
                at += s['sh_size']
        self.at = at
        st = e.get_section_by_name('.symtab')
        addr = []
        self.functions = {s.name for s in st.iter_symbols()
                          if s['st_info']['type'] == 'STT_FUNC' and s['st_shndx'] != 'SHN_UNDEF'}
        for s in st.iter_symbols():
            if s['st_shndx'] == 'SHN_UNDEF':
                a = (self.sym.get(s.name) or self._import(s.name)) if s.name else 0
            elif isinstance(s['st_shndx'], int) and s['st_shndx'] in self.sec:
                a = self.sec[s['st_shndx']] + s['st_value']
                if s.name and not s.name.startswith('$'): self.local[s.name] = a
            else:
                a = s['st_value'] if s['st_shndx'] == 'SHN_ABS' else 0
            addr.append(a)
        self.sym.update(self.local)
        self.inits.append(self.local.get('init_module'))
        for s in e.iter_sections():
            if s['sh_type'] != 'SHT_REL' or s['sh_info'] not in self.sec: continue
            for rel in s.iter_relocations():
                p, t, S = self.sec[s['sh_info']] + rel['r_offset'], rel['r_info_type'], addr[rel['r_info_sym']]
                v = self.r32(p)
                if t == 2: v += S                                      # ABS32
                elif t == 3: v += S - p                                # REL32
                elif t in (1, 28, 29):                                 # PC24, CALL, JUMP24
                    o = (v & 0xFFFFFF) << 2
                    o -= (o & 0x2000000) << 1
                    v = v & 0xFF000000 | (o + S - p) >> 2 & 0xFFFFFF
                elif t in (43, 44):                                    # MOVW, MOVT
                    o = (v >> 4 & 0xF000) | v & 0xFFF
                    o = (o ^ 0x8000) - 0x8000 + S
                    o = o >> 16 if t == 44 else o
                    v = v & 0xFFF0F000 | (o & 0xF000) << 4 | o & 0xFFF
                elif t == 42: v = v & 0x80000000 | (v + S - p) & 0x7FFFFFFF   # PREL31
                elif t != 40: raise NotImplementedError('relocation %d' % t)   # V4BX
                self.w32(p, v)

    def _swap(self, path, theirs):
        """Let an object file's functions take the place of the module's."""
        self._load(path)
        self.inits.pop()
        for n in self.functions & theirs.keys():
            self.w32(theirs[n], 0xEA000000 | (self.local[n] - theirs[n] - 8 >> 2) & 0xFFFFFF)   # b

    def _import(self, name):
        for a, n in self.stubs.items():
            if n == name: return a
        a = STUB + 0x100 * (len(self.stubs) + 1)   # room behind it for data symbols
        self.stubs[a] = name
        self.w32(a, 0xE12FFF1E)                    # bx lr
        self.sym.setdefault(name, a)
        return a

    def _stub(self, uc, pc, size, _):
        name = self.stubs.get(pc)
        if not name: return
        if self.litter: uc.mem_write(uc.reg_read(A.UC_ARM_REG_SP) - len(self.litter), self.litter)
        args = [uc.reg_read(x) for x in REGS]
        f = self.imports.get(name) or BUILTIN.get(name)
        if f is None: raise KeyError('no model of %s' % name)
        args = args[:f.__code__.co_argcount - 1 - hasattr(f, '__self__')]
        v = f(self, *args)
        if isinstance(v, Later):
            self.later = v.f
            uc.emu_stop()
            return
        if isinstance(v, tuple): v, rec = v
        else: rec = (name, *args)
        if rec and not self.quiet: self.log.append(rec)
        uc.reg_write(REGS[0], (v or 0) & 0xFFFFFFFF)

    def arg(self, n):
        """Argument n of the import being called, from 4 on."""
        return self.r32(self.uc.reg_read(A.UC_ARM_REG_SP) + 4 * (n - 4))

    def call(self, name, *args, limit=20000000):
        uc = self.uc
        uc.reg_write(A.UC_ARM_REG_SP, STACK + 0xE000)
        uc.reg_write(A.UC_ARM_REG_LR, RET)
        return self._run(name, args, limit)

    def interrupt(self, name, *args, limit=20000000):
        """Call on top of what is running, from a Later."""
        uc = self.uc
        was = uc.context_save()
        uc.reg_write(A.UC_ARM_REG_SP, uc.reg_read(A.UC_ARM_REG_SP) - 64 & ~7)
        uc.reg_write(A.UC_ARM_REG_LR, RET)
        v = self._run(name, args, limit)
        uc.context_restore(was)
        return v

    def _run(self, name, args, limit):
        uc = self.uc
        for r, v in zip(REGS, args): uc.reg_write(r, v & 0xFFFFFFFF)
        pc = name if isinstance(name, int) else self.sym[name]
        while True:
            try:
                uc.emu_start(pc, RET, count=limit)
            except UcError as x:
                pc = uc.reg_read(A.UC_ARM_REG_PC)
                if self.r32(pc) & 0xFFF000F0 == 0xE7F000F0: raise Bug(hex(pc)) from None
                raise RuntimeError('%s: %s at %#x (+%#x)' % (name, x, pc, pc - BASE)) from None
            if not self.later: break
            f, self.later = self.later, None
            pc = uc.reg_read(A.UC_ARM_REG_LR)
            uc.reg_write(REGS[0], (f() or 0) & 0xFFFFFFFF)
        if uc.reg_read(A.UC_ARM_REG_PC) != RET: raise RuntimeError('%s does not return' % name)
        return uc.reg_read(REGS[0])


def _memcpy(m, d, s, n): m.w(d, m.r(s, n)) if n else None; return d, None
def _memzero(m, d, n): m.w(d, bytes(n)) if n else None; return d, None
def _memset(m, d, c, n): m.w(d, bytes([c & 255]) * n) if n else None; return d, None
def _alloc(m, cache, flags): return m.alloc(0x1000), None
def _sleep(m): raise Blocked
def _none(m): return 0, None
def _kmalloc(m, n, flags): return m.alloc(n), None
def _udiv(m, a, b): return a // b, None


BUILTIN = {
    'memcpy': _memcpy, '__memzero': _memzero, 'memset': _memset,
    '__copy_from_user': lambda m, d, s, n: (0, _memcpy(m, d, s, n)[1]),
    '__copy_to_user': lambda m, d, s, n: (0, _memcpy(m, d, s, n)[1]),
    'kmem_cache_alloc': _alloc, '__kmalloc': _kmalloc, 'kfree': lambda m, p: (0, None),
    '__aeabi_uidiv': _udiv, 'wait_for_completion': _sleep, 'schedule': _sleep,
    **dict.fromkeys(('__init_waitqueue_head', 'kernel_thread', 'complete', '__wake_up',
                     'prepare_to_wait', 'finish_wait', 'add_preempt_count',
                     'sub_preempt_count', 'preempt_schedule', 'mutex_lock', 'mutex_unlock',
                     'cdev_init', 'cdev_add', 'cdev_del', 'msleep'), _none),
}
