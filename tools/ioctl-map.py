#!/usr/bin/env python3
"""List the ioctls media.ko accepts:  tools/ioctl-map.py media.ko

Every number is given to the handler of its group under Unicorn. One that
returns having called, read and written nothing that a number known to be
wrong does not was refused.
"""
import os
import sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '../tests'))
from unicorn import UcError, UC_HOOK_CODE, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn import arm_const as A
from kosim import Module, BASE, STUB, STACK, RET, REGS

GROUPS = {'v': 'SYS_Ioctl', 's': 'VI_SOURCE_Ioctl', 'i': 'VI_ADAPTER_Ioctl',
          'e': 'VENC_ENCODE_Ioctl', 'd': 'VDEC_Ioctl', 'p': 'ISP_Ioctl',
          'o': 'REGION_OVERLAY_Ioctl', 'P': 'REGION_PM_Ioctl', 'a': 'CAP_CAPTURE_Ioctl',
          'm': 'media_drv_ioctl', '$': 'VO_SOURCE_Ioctl', '#': 'VO_SINK_Ioctl'}


def accepted(path):
    m = Module(path)
    uc = m.uc
    text = m.sym['section:.text']
    end = text + next(sizes(path))
    seen, usual = [None], set()

    def note(where, what):
        if where not in usual and seen[0] is None:
            seen[0] = where, what
            uc.emu_stop()

    def data(uc, kind, a, size, v, _):
        if not (text <= a < end or STACK <= a < STACK + 0x10000):
            note(uc.reg_read(A.UC_ARM_REG_PC), 'touches data')

    def code(uc, pc, size, _):
        note(uc.reg_read(A.UC_ARM_REG_LR), m.stubs.get(pc, '?'))

    uc.hook_del(m.hook)
    uc.hook_add(UC_HOOK_CODE, code, begin=STUB, end=STUB + 0xEFFFF)
    uc.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, data)
    ctx = m.alloc(0x1000)
    m.w32(ctx + 152, ctx + 0x400)      # the reader's source, adapter, ...
    m.w32(ctx + 104, ctx)              # file->private_data

    def run(f, cmd):
        seen[0] = None
        uc.reg_write(A.UC_ARM_REG_SP, STACK + 0xE000)
        uc.reg_write(A.UC_ARM_REG_LR, RET)
        for r, v in zip(REGS, (ctx, cmd, ctx + 0x800, 0)):
            uc.reg_write(r, v)
        try:
            uc.emu_start(m.sym[f], RET, count=5000)
        except UcError as x:
            seen[0] = seen[0] or (uc.reg_read(A.UC_ARM_REG_PC), str(x))
        return seen[0] or (None, 'returns %#x' % uc.reg_read(REGS[0]))

    out = {}
    for t, f in GROUPS.items():
        usual.clear()
        for wrong in (0x12340000, 0x56780000, 0x9ABC0000, 0xDEF00000):
            while (no := run(f, wrong | ord(t) << 8 | 0xFE))[0]:
                usual.add(no[0])
        for nr in range(256):
            for top in (0x0000, 0x4001, 0x4004, 0x8004, 0xC004):
                cmd = top << 16 | ord(t) << 8 | nr
                hit = run(f, cmd)
                if hit != no:
                    out[cmd] = f, hit[1]
    return out


def sizes(path):
    from elftools.elf.elffile import ELFFile
    yield ELFFile(open(path, 'rb')).get_section_by_name('.text')['sh_size']


if __name__ == '__main__':
    for cmd, (f, why) in accepted(sys.argv[1]).items():
        print('%08x %-22s %s' % (cmd, f, why))
