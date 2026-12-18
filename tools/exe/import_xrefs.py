"""Lists the call sites of chosen imports in a PE (x64) image: `call qword ptr [rip+X]` and
`jmp qword ptr [rip+X]` instructions whose target is the import's address-table slot.

Usage: py tools/exe/import_xrefs.py <exe> [name ...]
Defaults to the timing and wait functions (frame limiter search). Offsets are RVAs (exe+0x...).
"""
from __future__ import annotations

import pathlib
import re
import struct
import sys

DEFAULT_NAMES = ["Sleep", "SleepEx", "QueryPerformanceCounter", "QueryPerformanceFrequency", "WaitForSingleObject",
                 "WaitForSingleObjectEx", "WaitForMultipleObjects", "SwitchToThread", "timeGetTime",
                 "timeBeginPeriod", "GetTickCount", "GetTickCount64", "CreateWaitableTimerW", "CreateWaitableTimerExW",
                 "SetWaitableTimer", "NtDelayExecution"]


class Pe:
    def __init__(self, data: bytes):
        self.data = data
        e_lfanew = struct.unpack_from("<I", data, 0x3C)[0]
        assert data[e_lfanew:e_lfanew + 4] == b"PE\0\0"
        coff = e_lfanew + 4
        self.nsections = struct.unpack_from("<H", data, coff + 2)[0]
        opt_size = struct.unpack_from("<H", data, coff + 16)[0]
        opt = coff + 20
        assert struct.unpack_from("<H", data, opt)[0] == 0x20B, "not PE32+"
        self.image_base = struct.unpack_from("<Q", data, opt + 24)[0]
        self.dirs = [struct.unpack_from("<II", data, opt + 112 + 8 * i) for i in range(16)]
        self.sections = []
        sec = opt + opt_size
        for i in range(self.nsections):
            name = data[sec:sec + 8].rstrip(b"\0").decode(errors="replace")
            vsize, va, rsize, raw = struct.unpack_from("<IIII", data, sec + 8)
            chars = struct.unpack_from("<I", data, sec + 36)[0]
            self.sections.append((name, va, vsize, raw, rsize, chars))
            sec += 40

    def off(self, rva: int) -> int:
        for _, va, vsize, raw, rsize, _ in self.sections:
            if va <= rva < va + max(vsize, rsize):
                return raw + rva - va
        raise ValueError(f"rva {rva:#x} not in a section")

    def cstr(self, rva: int) -> str:
        o = self.off(rva)
        return self.data[o:self.data.index(b"\0", o)].decode(errors="replace")

    def imports(self) -> dict[str, list[tuple[str, int]]]:
        """name -> [(dll, iat slot rva)]"""
        result: dict[str, list[tuple[str, int]]] = {}
        rva, _ = self.dirs[1]
        o = self.off(rva)
        while True:
            oft, _, _, name_rva, ft = struct.unpack_from("<IIIII", self.data, o)
            if not name_rva:
                break
            dll = self.cstr(name_rva)
            lookup = oft or ft
            i = 0
            while True:
                entry = struct.unpack_from("<Q", self.data, self.off(lookup) + 8 * i)[0]
                if not entry:
                    break
                if not entry >> 63:
                    fname = self.cstr((entry & 0x7FFFFFFF) + 2)
                    result.setdefault(fname, []).append((dll, ft + 8 * i))
                i += 1
            o += 20
        return result


def main() -> int:
    exe = pathlib.Path(sys.argv[1])
    names = sys.argv[2:] or DEFAULT_NAMES
    pe = Pe(exe.read_bytes())
    imports = pe.imports()
    slots = {}
    for n in names:
        for dll, slot in imports.get(n, []):
            slots[slot] = f"{dll}!{n}"
    if not slots:
        print("none of the names are imported")
        return 1
    for slot, n in sorted(slots.items(), key=lambda kv: kv[1]):
        print(f"import {n}: slot exe+{slot:#x}")

    hits: dict[str, list[tuple[int, str]]] = {}
    for name, va, vsize, raw, rsize, chars in pe.sections:
        if not chars & 0x20000000:  # IMAGE_SCN_MEM_EXECUTE
            continue
        code = pe.data[raw:raw + min(vsize, rsize)]
        for m in re.finditer(rb"\xff[\x15\x25]", code):
            pos = m.start()
            if pos + 6 > len(code):
                continue
            disp = struct.unpack_from("<i", code, pos + 2)[0]
            rva = va + pos
            target = rva + 6 + disp
            if target in slots:
                kind = "call" if code[pos + 1] == 0x15 else "jmp"
                hits.setdefault(slots[target], []).append((rva, kind))
    for n in sorted(hits):
        sites = hits[n]
        print(f"\n{n}: {len(sites)} site(s)")
        for rva, kind in sites:
            print(f"  exe+{rva:#x} {kind} (return address exe+{rva + 6:#x})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
