"""Disassembles the function of a PE (x64) image that contains an address.

    py tools/exe/disasm.py <exe> <rva> [--max N] [--calls] [--bytes]

The function's bounds come from the exception directory (.pdata), so they are exact. Call and jump targets
and rip-relative operands are printed as RVAs. --calls prints only the calls (with the instruction before
each); --bytes adds the instruction bytes (for writing a signature); --max limits the instructions printed.
Needs the Python packages pefile and capstone.
"""
import struct
import sys

import capstone
import pefile


def function_of(pe, rva):
    d = pe.OPTIONAL_HEADER.DATA_DIRECTORY[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_EXCEPTION"]]
    data = pe.get_data(d.VirtualAddress, d.Size)
    lo, hi = 0, len(data) // 12 - 1
    while lo <= hi:
        mid = (lo + hi) // 2
        begin, end, _unwind = struct.unpack_from("<III", data, mid * 12)
        if rva < begin:
            hi = mid - 1
        elif rva >= end:
            lo = mid + 1
        else:
            return begin, end
    return None


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 1
    pe = pefile.PE(sys.argv[1], fast_load=True)
    rva = int(sys.argv[2], 16)
    limit = int(sys.argv[sys.argv.index("--max") + 1]) if "--max" in sys.argv else 100000
    only_calls = "--calls" in sys.argv
    with_bytes = "--bytes" in sys.argv
    bounds = function_of(pe, rva)
    if not bounds:
        print(f"no function contains {rva:x}")
        return 1
    begin, end = bounds
    code = pe.get_data(begin, end - begin)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    print(f"function {begin:x}..{end:x} ({end - begin} bytes) contains {rva:x}")
    before = ""
    for n, ins in enumerate(md.disasm(code, begin)):
        if n >= limit:
            print("...")
            break
        text = f"{ins.mnemonic} {ins.op_str}"
        for op in ins.operands:
            if op.type == capstone.x86.X86_OP_MEM and op.mem.base == capstone.x86.X86_REG_RIP:
                text += f"    ; -> {ins.address + ins.size + op.mem.disp:x}"
        mark = " <==" if ins.address <= rva < ins.address + ins.size else ""
        line = f"{ins.address:8x}: " + (f"{ins.bytes.hex():<24} " if with_bytes else "") + text + mark
        if not only_calls:
            print(line)
        elif ins.mnemonic == "call":
            print(before)
            print(line)
        before = line
    return 0


if __name__ == "__main__":
    sys.exit(main())
