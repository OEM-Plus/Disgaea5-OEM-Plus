"""Builds a database of the game's shaders from the disassembly dumps (Disgaea5-Reforged\\shaders\\*.asm).

For each shader: stage, constant buffers (name, slot, size, variables with offsets), textures, samplers, UAVs and
signatures. Used by trace.py to name constant buffer contents and shader inputs.

Usage:
  py tools/trace/shaderdb.py [shader-dir]                 # writes shaderdb.json next to the dumps
  py tools/trace/shaderdb.py [shader-dir] --cbuffers      # summary: every cbuffer name, its layouts and slots
"""
from __future__ import annotations

import json
import pathlib
import re
import sys
from collections import defaultdict

DEFAULT_DIR = pathlib.Path(r"C:\Program Files (x86)\Steam\steamapps\common\Disgaea 5 Complete\Disgaea5-Reforged\shaders")

VAR_RE = re.compile(r"^//\s+(.+?)\s+(\w+)(\[\d+\])?;\s+// Offset:\s+(\d+) Size:\s+(\d+)( \[unused\])?")
BIND_RE = re.compile(r"^//\s+(\S+)\s+(\w+)\s+(\S+)\s+(\S+)\s+(\w+?)(\d+)\s+(\d+)\s*$")
SIG_RE = re.compile(r"^//\s+(\w+)\s+(\d+)\s+(\w+)\s+(\d+|N/A)\s+(\w+)\s+(\w+)\s*(\w*)\s*$")


def parse(path: pathlib.Path) -> dict:
    lines = path.read_text(errors="ignore").splitlines()
    stage = path.stem.split("_")[0]
    shader = {"hash": path.stem.split("_")[1], "stage": stage, "cbuffers": [], "bindings": [],
              "inputs": [], "outputs": []}
    cbuffer_defs = []  # in declaration order
    dcl_slots = []     # dcl_constantbuffer CBn, in code order (matches the definition order)
    section = None
    current = None
    for line in lines:
        if not line.startswith("//"):
            if line:
                section = "code"
                m = re.match(r"dcl_constantbuffer CB(\d+)\[", line)
                if m:
                    dcl_slots.append(int(m.group(1)))
            continue
        text = line[2:].strip()
        if text.startswith("Buffer Definitions"):
            section = "buffers"
            continue
        if text.startswith("Resource Bindings"):
            section = "bindings"
            continue
        if text.startswith("Input signature"):
            section = "inputs"
            continue
        if text.startswith("Output signature"):
            section = "outputs"
            continue
        if section == "buffers":
            m = re.match(r"(cbuffer|tbuffer|Resource bind info for)\s+(\S+)", text)
            if m:
                current = {"kind": m.group(1), "name": m.group(2), "vars": []}
                cbuffer_defs.append(current)
                continue
            m = VAR_RE.match(line)
            if m and current is not None:
                type_, name, array, offset, size, unused = m.groups()
                current["vars"].append({"type": type_.strip(), "name": name + (array or ""),
                                        "offset": int(offset), "size": int(size), "unused": bool(unused)})
        elif section == "bindings":
            m = BIND_RE.match(line)
            if m and not m.group(1).startswith("-"):
                name, type_, fmt, dim, reg, slot, count = m.groups()
                shader["bindings"].append({"name": name, "type": type_, "format": fmt, "dim": dim,
                                           "reg": reg, "slot": int(slot), "count": int(count)})
        elif section in ("inputs", "outputs"):
            m = SIG_RE.match(line)
            if m and m.group(1) != "Name":
                shader[section].append({"name": m.group(1), "index": int(m.group(2)), "mask": m.group(3),
                                        "register": m.group(4), "sysvalue": m.group(5), "format": m.group(6),
                                        "used": m.group(7)})

    # Attach each cbuffer definition to its slot. The code's dcl_constantbuffer lines come in definition order,
    # which also resolves shaders that declare two cbuffers with the same name (skinningBuffer: current and
    # previous bone palettes in the velocity pass). Without dcl lines (or if the counts differ) names are used.
    defs = [d for d in cbuffer_defs if d["kind"] == "cbuffer"]
    names_by_slot = {b["slot"]: b["name"] for b in shader["bindings"] if b["type"] == "cbuffer"}
    pairs = []
    if len(dcl_slots) == len(defs) and all(names_by_slot.get(s) == d["name"] for s, d in zip(dcl_slots, defs)):
        pairs = list(zip(dcl_slots, defs))
    else:
        by_name = defaultdict(list)
        for d in defs:
            by_name[d["name"]].append(d)
        for slot, name in sorted(names_by_slot.items()):
            if by_name.get(name):
                pairs.append((slot, by_name[name].pop(0)))
    for slot, d in sorted(pairs, key=lambda p: p[0]):
        size = max((v["offset"] + v["size"] for v in d["vars"]), default=0)
        shader["cbuffers"].append({"name": d["name"], "slot": slot, "size": size, "vars": d["vars"]})
    return shader


def build(shader_dir: pathlib.Path) -> dict:
    db = {}
    for path in sorted(shader_dir.glob("*.asm")):
        s = parse(path)
        db[s["hash"]] = s
    return db


def load(shader_dir: pathlib.Path = DEFAULT_DIR) -> dict:
    """Loads shaderdb.json, rebuilding it when any .asm is newer."""
    out = shader_dir / "shaderdb.json"
    newest = max((p.stat().st_mtime for p in shader_dir.glob("*.asm")), default=0)
    if out.exists() and out.stat().st_mtime >= newest:
        return json.loads(out.read_text())
    db = build(shader_dir)
    out.write_text(json.dumps(db))
    return db


def summary(db: dict) -> None:
    layouts = defaultdict(lambda: defaultdict(lambda: {"count": 0, "slots": set(), "stages": set()}))
    for s in db.values():
        for cb in s["cbuffers"]:
            key = tuple((v["name"], v["offset"], v["size"], v["type"]) for v in cb["vars"])
            entry = layouts[cb["name"]][key]
            entry["count"] += 1
            entry["slots"].add(cb["slot"])
            entry["stages"].add(s["stage"])
    for name in sorted(layouts, key=lambda n: -sum(e["count"] for e in layouts[n].values())):
        variants = layouts[name]
        total = sum(e["count"] for e in variants.values())
        print(f"== {name}: {total} shaders, {len(variants)} layout(s)")
        for key, e in sorted(variants.items(), key=lambda kv: -kv[1]["count"]):
            size = max((o + sz for _, o, sz, _ in key), default=0)
            print(f"   [{e['count']} shaders, slots {sorted(e['slots'])}, stages {''.join(sorted(e['stages']))}, "
                  f"{size} B]")
            for vname, off, sz, typ in key:
                print(f"      {off:5d} {sz:5d}  {typ} {vname}")


def main() -> int:
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    shader_dir = pathlib.Path(args[0]) if args else DEFAULT_DIR
    db = load(shader_dir)
    if "--cbuffers" in sys.argv:
        summary(db)
    else:
        print(f"{len(db)} shaders -> {shader_dir / 'shaderdb.json'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
