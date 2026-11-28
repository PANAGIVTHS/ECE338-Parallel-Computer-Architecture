#!/usr/bin/env python3
"""Add a data file to an ELF32 executable as an extra loadable segment.

  elf_with_data.py <in.elf> <data.bin> <address> <out.elf>

Used to load weights.bin into DDR over JTAG together with the A9 monitor: the
board's "program PS" step downloads one ELF, so the weights ride along as a
PT_LOAD segment (and an allocated section, .llm_weights) at <address>. The
original segments and sections are untouched; the program header table, the
section header table and the section name table move to the end of the file.
"""
import struct
import sys
from pathlib import Path


def main():
    src, data_path, address, out = sys.argv[1], sys.argv[2], int(sys.argv[3], 0), sys.argv[4]
    elf = bytearray(Path(src).read_bytes())
    data = Path(data_path).read_bytes()
    assert elf[:4] == b"\x7fELF" and elf[4] == 1 and elf[5] == 1, "a little-endian ELF32 file"
    (phoff, shoff) = struct.unpack_from("<II", elf, 28)
    (phentsize, phnum, shentsize, shnum, shstrndx) = struct.unpack_from("<HHHHH", elf, 42)
    phdrs = [bytes(elf[phoff + i * phentsize:phoff + (i + 1) * phentsize]) for i in range(phnum)]
    shdrs = [bytearray(elf[shoff + i * shentsize:shoff + (i + 1) * shentsize]) for i in range(shnum)]
    str_off, str_size = struct.unpack_from("<II", shdrs[shstrndx], 16)
    names = bytes(elf[str_off:str_off + str_size])

    def pad(align):
        while len(elf) % align:
            elf.append(0)

    pad(0x1000)
    data_off = len(elf)
    elf += data
    pad(4)
    name_off = len(names)
    names += b".llm_weights\0"
    new_str = len(elf)
    elf += names
    struct.pack_into("<II", shdrs[shstrndx], 16, new_str, len(names))
    pad(4)
    new_ph = len(elf)
    for p in phdrs:
        elf += p
    elf += struct.pack("<8I", 1, data_off, address, address, len(data), len(data), 6, 0x1000)  # PT_LOAD, RW
    pad(4)
    new_sh = len(elf)
    for s in shdrs:
        elf += s
    elf += struct.pack("<10I", name_off, 1, 3, address, data_off, len(data), 0, 0, 4, 0)  # PROGBITS, WA
    struct.pack_into("<II", elf, 28, new_ph, new_sh)
    struct.pack_into("<H", elf, 44, phnum + 1)
    struct.pack_into("<H", elf, 48, shnum + 1)
    Path(out).write_bytes(bytes(elf))
    print(f"{out}: {src} + {len(data):,} bytes of {data_path} at 0x{address:08x}")


if __name__ == "__main__":
    main()
