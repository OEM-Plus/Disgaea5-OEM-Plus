"""Finds direct references to code or data in a PE (x64) image: `call/jmp rel32` to a function, and
rip-relative operands (mov/lea/cmp/test ... [rip+X]) that point at an address.

Usage: py tools/exe/xrefs.py <exe> <rva> [<rva> ...]      (rva as hex, e.g. 24a250)
Rip-relative matches are found by decoding nothing: every 4-byte window whose value + its end address hits the
target is reported with the bytes before it, so expect a few false positives for data targets.
"""
from __future__ import annotations

import pathlib
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from import_xrefs import Pe  # noqa: E402


def main() -> int:
    pe = Pe(pathlib.Path(sys.argv[1]).read_bytes())
    targets = [int(a, 16) for a in sys.argv[2:]]
    for name, va, vsize, raw, rsize, chars in pe.sections:
        if not chars & 0x20000000:
            continue
        code = pe.data[raw:raw + min(vsize, rsize)]
        n = len(code) - 4
        # Vectorised enough for 12 MB: walk once, compare each displacement against all targets.
        for pos in range(1, n):
            disp = struct.unpack_from("<i", code, pos)[0]
            for t in targets:
                # call/jmp rel32: opcode byte right before, instruction ends at pos+4
                if va + pos + 4 + disp == t:
                    op = code[pos - 1]
                    kind = {0xE8: "call", 0xE9: "jmp"}.get(op)
                    if kind:
                        print(f"exe+{va + pos - 1:#x} {kind} -> {t:#x}")
                    else:
                        before = code[max(0, pos - 3):pos].hex(" ")
                        print(f"exe+{va + pos:#x} rip-rel? [{before}] -> {t:#x} (insn end +4; imm may follow)")
                # rip-relative with a 1-byte immediate after the displacement (test/cmp byte [rip+X], imm8)
                elif va + pos + 5 + disp == t and code[pos - 2] in (0xF6, 0x80, 0xC6, 0x83):
                    print(f"exe+{va + pos - 2:#x} rip-rel+imm8 [{code[pos - 3:pos].hex(' ')}] -> {t:#x}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
