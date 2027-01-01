#!/usr/bin/env python3
"""Print the DSP firmware's DES key, for hal.ko's fw_key=.

  fw-key.py media.ko [gk_fw.bin]

The key is the vendor's and not part of OpenGoke. It is two literals in the
SDK's media.ko, which the function calling gk_crypto_loadkey() puts next to
each other on its stack. They are found as the one pair of neighbouring words
behind that call that decrypts the firmware: with gk_fw.bin given it is
checked, without it the first pair is taken.
"""
import struct
import sys
import zlib
from elftools.elf.elffile import ELFFile
from Crypto.Cipher import DES


def main(ko, fw=None):
    elf = ELFFile(open(ko, 'rb'))
    text = elf.get_section_by_name('.text')
    symbols = elf.get_section_by_name('.symtab')
    relocations = list(elf.get_section_by_name('.rel.text').iter_relocations())
    relocated = {r['r_offset'] for r in relocations}
    calls = [r['r_offset'] for r in relocations
             if symbols.get_symbol(r['r_info_sym']).name == 'gk_crypto_loadkey']
    if len(calls) != 1:
        sys.exit('%s: %d calls of gk_crypto_loadkey, not 1' % (ko, len(calls)))
    code = text.data()
    literals = []
    for at in range(calls[0] - 64, calls[0], 4):
        op = struct.unpack_from('<I', code, at)[0]
        if op & 0xFFFF0000 == 0xE59F0000:               # ldr rX, [pc, #n]
            word = at + 8 + (op & 0xFFF)
            if word not in relocated:
                literals.append(code[word:word + 4])
    keys = [a + b for a, b in zip(literals, literals[1:])]
    if fw:
        data = open(fw, 'rb').read(16 + 32 + 4096)[16 + 32:]
        keys = [k for k in keys if inflates(DES.new(k, DES.MODE_ECB).decrypt(data))]
    if not keys:
        sys.exit('%s: no key found' % ko)
    print(keys[0].hex())


def inflates(data):
    try:
        return len(zlib.decompressobj().decompress(data)) > 1000
    except zlib.error:
        return False


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    main(*sys.argv[1:])
