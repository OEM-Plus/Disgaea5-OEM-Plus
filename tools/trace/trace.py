"""Reads Disgaea5-Reforged frame traces (v3; v2 too) and prints summaries.

v3 traces have a ctx column: I = the immediate context, Dn = the game's deferred context n (plus :thread id).
(Replicant's notes:) Replicant draws its whole frame on the immediate context (render thread); it creates one deferred context but did not
use it in the captured scenes. "passes" and "order" still show events in the order the GPU runs them: a deferred
list is spliced in at the ExecuteCommandList that runs it.

Usage:
  py tools/trace/trace.py passes  <trace.tsv>            # events grouped into passes by output targets (GPU order)
  py tools/trace/trace.py order   <trace.tsv>            # one line per event, in GPU order
  py tools/trace/trace.py maps    <trace.tsv>            # Map/Update traffic by resource and call site
  py tools/trace/trace.py timing  <trace.tsv>            # timing calls by call site, with Present times
  py tools/trace/trace.py event   <trace.tsv> <n> [...]  # one event in full, constant buffers decoded by name
  py tools/trace/trace.py cb      <trace.tsv> <name>     # every version of a named cbuffer (e.g. SceneBuffer) used
  py tools/trace/trace.py shaders <trace.tsv>            # shader hashes with draw counts and cbuffer names
Options: --shaders <dir> reads the shader dumps from <dir> (default: the game folder's Disgaea5-Reforged/shaders).
"""
from __future__ import annotations

import math
import pathlib
import re
import struct
import sys
from collections import Counter, defaultdict

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import shaderdb  # noqa: E402

COLUMNS = ["event", "t_us", "ctx", "call", "caller", "args", "ia", "shaders", "state", "outputs", "inputs",
           "constants", "viewport"]


class Trace:
    def __init__(self, path: pathlib.Path):
        self.path = path
        self.header: list[str] = []
        self.events: list[dict] = []
        self.states: dict[str, str] = {}
        self.resources: dict[str, dict] = {}
        self.timing: list[dict] = []
        self.cbdata: dict[int, bytes] = {}
        self.gpu: dict[int, float] = {}
        self.camera: list[str] = []
        section = "events"
        columns = COLUMNS
        for line in path.read_text(errors="ignore").splitlines():
            if not line:
                continue
            if line.startswith("# "):
                name = line[2:].strip()
                if name in ("states", "resources", "timing", "cbdata", "gpu", "camera search"):
                    section = name
                elif section == "events":
                    self.header.append(name)
                elif section == "camera search":
                    self.camera.append(line)
                continue
            cols = line.split("\t")
            if section == "events" and cols[0] == "event":
                columns = cols  # (v2 traces have no ctx column)
                continue
            if cols[0] in ("event", "id", "func", "version", "needle"):
                continue
            if section == "gpu":
                if len(cols) == 2 and cols[0].isdigit():
                    self.gpu[int(cols[0])] = float(cols[1])
                continue
            if section == "camera search":
                self.camera.append(line)
                continue
            if section == "events":
                e = dict(zip(columns, cols + [""] * (len(columns) - len(cols))))
                e.setdefault("ctx", "I")
                self.events.append(e)
            elif section == "states":
                self.states[cols[0]] = cols[1] if len(cols) > 1 else ""
            elif section == "resources":
                self.resources[cols[0]] = dict(zip(["id", "type", "size", "format", "mips", "array", "samples",
                                                    "usage", "bind", "misc", "cpu"], cols))
            elif section == "timing":
                self.timing.append(dict(zip(["func", "caller", "thread", "count", "total_us", "longest_us",
                                             "first_us", "last_us", "arg_min", "arg_max"], cols)))
            elif section == "cbdata":
                hexdata = cols[3].split(" ")[0]
                self.cbdata[int(cols[0][1:])] = bytes.fromhex(hexdata)
        # Versions defined in earlier frames of the same capture.
        m = re.match(r"(frame_\d+_\d+)_f(\d+)\.tsv", path.name)
        if m and int(m.group(2)) > 1:
            for k in range(1, int(m.group(2))):
                prev = path.with_name(f"{m.group(1)}_f{k}.tsv")
                if prev.exists():
                    for v, data in Trace(prev).cbdata.items():
                        self.cbdata.setdefault(v, data)


def list_id(e: dict) -> str | None:
    m = re.search(r"\blist=(L\d+)", e.get("args", ""))
    return m.group(1) if m else None


def context(e: dict) -> str:
    return e.get("ctx", "I").split(":")[0]


def gpu_order(t: Trace) -> list[dict]:
    """The events in the order the GPU runs them: a deferred context's events since its last FinishCommandList form
    that list; the list's events follow the ExecuteCommandList that runs it. Lists not executed in this frame (the
    next frame runs them) are put at the end, marked."""
    pending: dict[str, list[dict]] = defaultdict(list)  # deferred context -> events since its last Finish
    lists: dict[str, list[dict]] = {}
    for e in t.events:
        ctx = context(e)
        if ctx == "I":
            continue
        pending[ctx].append(e)
        if e["call"] == "FinishCommandList" and list_id(e):
            lists[list_id(e)] = pending.pop(ctx)
    out = []
    for e in t.events:
        if context(e) != "I":
            continue
        out.append(e)
        if e["call"] == "ExecuteCommandList" and list_id(e) in lists:
            out.extend(lists.pop(list_id(e)))
    for lid, evs in lists.items():
        out.extend(dict(x, call=x["call"] + " (list " + lid + " not executed in this frame)") for x in evs)
    for ctx, evs in pending.items():
        out.extend(dict(x, call=x["call"] + " (not finished in this frame)") for x in evs)
    return out


def parse_items(field: str) -> list[tuple[str, str]]:
    """'vs.b0=#12 256B v3 ; ps.t0=#4 ...' -> [('vs.b0', '#12 256B v3'), ...]"""
    out = []
    for part in field.split(" ; "):
        if "=" in part:
            k, v = part.split("=", 1)
            out.append((k.strip(), v.strip()))
    return out


def shader_hashes(event: dict) -> dict[str, str]:
    return dict(parse_items(event["shaders"]))


def fmt_value(typ: str, data: bytes) -> str:
    base = typ.split()[-1] if typ else "float"
    if base.startswith("uint") or base.startswith("int") or base.startswith("bool"):
        vals = struct.unpack(f"<{len(data) // 4}{'I' if base.startswith('uint') else 'i'}", data[: len(data) // 4 * 4])
        return " ".join(str(v) for v in vals)
    vals = struct.unpack(f"<{len(data) // 4}f", data[: len(data) // 4 * 4])
    return " ".join(f"{v:.6g}" if math.isfinite(v) else str(v) for v in vals)


def decode(layout: dict, data: bytes, max_floats: int = 64) -> list[str]:
    lines = []
    for var in layout["vars"]:
        chunk = data[var["offset"]: var["offset"] + var["size"]]
        if not chunk:
            lines.append(f"    {var['name']}: (beyond {len(data)} bytes)")
            continue
        text = fmt_value(var["type"], chunk[: max_floats * 4])
        more = " ..." if len(chunk) > max_floats * 4 else ""
        unused = " [unused]" if var.get("unused") else ""
        if var["type"].endswith("4x4") and len(chunk) == 64:
            rows = struct.unpack("<16f", chunk)
            text = " | ".join(" ".join(f"{x:.5g}" for x in rows[r * 4:r * 4 + 4]) for r in range(4))
        lines.append(f"    {var['type']} {var['name']}{unused}: {text}{more}")
    return lines


def cb_layout(db: dict, event: dict, binding: str) -> dict | None:
    """binding 'vs.b0' -> the cbuffer layout the bound shader declares at that slot."""
    stage, slot = binding.split(".")
    h = shader_hashes(event).get(stage)
    if not h or h not in db:
        return None
    for cb in db[h]["cbuffers"]:
        if cb["slot"] == int(slot[1:]):
            return cb
    return None


def version_of(value: str) -> int | None:
    m = re.search(r"\bv(\d+)\b", value)
    return int(m.group(1)) if m else None


def target_key(event: dict) -> str:
    items = [v.split(" ")[0] + ":" + k for k, v in parse_items(event["outputs"])]
    return " ".join(sorted(items))


def cb_names(db: dict, h: str) -> str:
    names = [c["name"] for c in db.get(h, {}).get("cbuffers", []) if not c["name"].startswith(("SystemCbScene", "CbDynamicResolution"))]
    return "(" + ",".join(names) + ")" if names else ""


def cmd_passes(t: Trace, verbose: bool = False, db: dict | None = None) -> None:
    db = db or {}
    def fmt_targets(event: dict) -> str:
        return " ; ".join(f"{k}={v}" for k, v in parse_items(event["outputs"]))

    groups = []
    for e in gpu_order(t):
        if e["call"] in ("Map", "UpdateSubresource", "UpdateSubresource1", "FinishCommandList"):
            continue
        key = (target_key(e), e["call"].startswith("Dispatch"))
        if groups and groups[-1]["key"] == key and not e["call"].startswith(("Clear", "Copy", "Resolve")):
            g = groups[-1]
        else:
            g = {"key": key, "events": []}
            groups.append(g)
        g["events"].append(e)
    for g in groups:
        evs = g["events"]
        first, last = evs[0], evs[-1]
        calls = Counter(e["call"] for e in evs)
        gpu_ms = sum(t.gpu.get(int(e["event"]), 0.0) for e in evs) / 1000.0
        gpu = f" gpu={gpu_ms:.2f}ms" if t.gpu else ""
        if not first["call"].startswith(("Draw", "Dispatch")):
            print(f"[{first['event']}] {context(first)} {first['call']} {first['args']}  {first['inputs'] or ''} -> "
                  f"{first['outputs']}{gpu}")
            continue
        if verbose:
            states = Counter(e["state"] for e in evs)
            ins = Counter(" ; ".join(f"{k}={v.split(' ')[0]}" for k, v in parse_items(e["inputs"])
                                     if not re.match(r"ps\.t[0-9]$|ps\.t1[01]$", k)) for e in evs)
            print(f"[{first['event']}-{last['event']}] t={first['t_us']}us{gpu} {dict(calls)} vp={first['viewport']}")
            print(f"    out: {fmt_targets(first) or '-'}")
            for s, n in states.most_common(3):
                print(f"    state {n}x: {s}")
            for s, n in ins.most_common(2):
                print(f"    in {n}x: {s}")
            for (vs, ps), n in Counter((shader_hashes(e).get("vs") or shader_hashes(e).get("cs") or "-",
                                        shader_hashes(e).get("ps", "-")) for e in evs).most_common(4):
                print(f"    {n:4d}x {vs} / {ps}")
            continue
        shader_set = Counter()
        for e in evs:
            sh = shader_hashes(e)
            shader_set[(sh.get("vs") or sh.get("cs") or "-", sh.get("ps", "-"))] += 1
        print(f"[{first['event']}-{last['event']}] {context(first)} t={first['t_us']}us{gpu} {dict(calls)} "
              f"vp={first['viewport']}")
        print(f"    out: {fmt_targets(first) or '-'}")
        for (vs, ps), n in shader_set.most_common(6):
            print(f"    {n:4d}x {vs}{cb_names(db, vs)} / {ps}{cb_names(db, ps)}")
        if len(shader_set) > 6:
            print(f"    ... {len(shader_set) - 6} more shader pairs")


def cmd_order(t: Trace) -> None:
    for e in gpu_order(t):
        sh = shader_hashes(e)
        g = t.gpu.get(int(e["event"]))
        gpu = f" {g:.1f}us" if g is not None else ""
        print(f"[{e['event']}] {e.get('ctx', 'I'):>10s} {e['call']} {e['args']}{gpu}  "
              f"{sh.get('vs') or sh.get('cs') or ''} {sh.get('ps', '')}  -> {e['outputs'][:90]}")


def cmd_maps(t: Trace) -> None:
    by_res = defaultdict(lambda: {"count": 0, "callers": Counter(), "types": Counter(), "unchanged": 0})
    for e in t.events:
        if e["call"] not in ("Map", "UpdateSubresource", "UpdateSubresource1"):
            continue
        res = e["outputs"].split(" ")[0]
        entry = by_res[res]
        entry["count"] += 1
        entry["callers"][e["caller"].split("<")[0]] += 1
        entry["types"][e["call"] + ":" + (e["args"].split(" ")[0] if e["call"] == "Map" else "")] += 1
        if "unchanged" in e["args"]:
            entry["unchanged"] += 1
    for res, entry in sorted(by_res.items(), key=lambda kv: -kv[1]["count"]):
        r = t.resources.get(res, {})
        print(f"{res} {r.get('type', '?')} {r.get('size', '?')} {r.get('format', '')} {r.get('usage', '')} "
              f"{r.get('bind', '')}: {entry['count']}x (unchanged {entry['unchanged']}) {dict(entry['types'])} "
              f"callers {dict(entry['callers'].most_common(4))}")


def cmd_timing(t: Trace) -> None:
    for h in t.header:
        if "Present" in h or "limiter" in h or "render thread" in h or "events:" in h:
            print(h)
    for row in sorted(t.timing, key=lambda r: float(r["first_us"])):
        print(f"{row['func']:24s} exe+{row['caller']:>8s} thread {row['thread']:>6s} x{row['count']:>6s} "
              f"total {row['total_us']:>9s}us longest {row['longest_us']:>8s}us  t={row['first_us']}..{row['last_us']}"
              f"  arg {row['arg_min']}..{row['arg_max']}")
    draws = [e for e in t.events if e["call"].startswith("Draw") or e["call"].startswith("Dispatch")]
    if draws:
        print(f"first draw/dispatch t={draws[0]['t_us']}us, last t={draws[-1]['t_us']}us, {len(draws)} total")


def cmd_event(t: Trace, db: dict, numbers: list[str]) -> None:
    for n in numbers:
        e = t.events[int(n)]
        for c in COLUMNS:
            if c == "constants" or c not in e:
                continue
            print(f"{c:10s} {e[c]}")
        for binding, value in parse_items(e["constants"]):
            layout = cb_layout(db, e, binding)
            v = version_of(value)
            print(f"  {binding} = {value}  ({layout['name'] if layout else 'no layout'})")
            if layout and v and v in t.cbdata:
                for line in decode(layout, t.cbdata[v]):
                    print(line)
        print()


def cmd_cb(t: Trace, db: dict, name: str) -> None:
    seen = set()
    for e in t.events:
        for binding, value in parse_items(e["constants"]):
            layout = cb_layout(db, e, binding)
            if not layout or layout["name"] != name:
                continue
            v = version_of(value)
            if v in seen:
                continue
            seen.add(v)
            print(f"event {e['event']} {binding} {value}")
            if v in t.cbdata:
                for line in decode(layout, t.cbdata[v]):
                    print(line)


def cmd_uses(t: Trace, ids: list[str]) -> None:
    """Every event that writes or reads the given resources (#n)."""
    for rid in ids:
        rid = rid if rid.startswith("#") else "#" + rid
        print(f"== {rid} {t.resources.get(rid, {}).get('size', '')} {t.resources.get(rid, {}).get('format', '')}")
        pat = re.compile(re.escape(rid) + r"\b")
        for e in t.events:
            w = [k or "dst" for k, v in (parse_items(e["outputs"]) or [("", e["outputs"])]) if pat.match(v)]
            r = [k or "src" for k, v in (parse_items(e["inputs"]) or [("", e["inputs"])]) if pat.match(v)]
            if w or r:
                sh = shader_hashes(e)
                print(f"  [{e['event']}] {e['call']:14s} {'W:' + ','.join(w) if w else ''} {'R:' + ','.join(r) if r else ''}"
                      f"  {sh.get('vs') or sh.get('cs') or ''} / {sh.get('ps', '')}")


def cmd_shaders(t: Trace, db: dict) -> None:
    counts = Counter()
    for e in t.events:
        for stage, h in shader_hashes(e).items():
            counts[(stage, h)] += 1
    for (stage, h), n in counts.most_common():
        cbs = ",".join(f"{c['name']}@b{c['slot']}" for c in db.get(h, {}).get("cbuffers", []))
        print(f"{n:5d} {stage} {h} {cbs}")


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 1
    shader_dir = None
    if "--shaders" in sys.argv:
        i = sys.argv.index("--shaders")
        shader_dir = pathlib.Path(sys.argv[i + 1])
        del sys.argv[i:i + 2]
    cmd, path = sys.argv[1], pathlib.Path(sys.argv[2])
    t = Trace(path)
    db = {}
    if cmd in ("event", "cb", "shaders", "passes"):
        db = shaderdb.load(shader_dir) if shader_dir else shaderdb.load()
    if cmd == "passes":
        cmd_passes(t, "-v" in sys.argv, db)
    elif cmd == "order":
        cmd_order(t)
    elif cmd == "maps":
        cmd_maps(t)
    elif cmd == "timing":
        cmd_timing(t)
    elif cmd == "event":
        cmd_event(t, db, sys.argv[3:])
    elif cmd == "cb":
        cmd_cb(t, db, sys.argv[3])
    elif cmd == "shaders":
        cmd_shaders(t, db)
    elif cmd == "uses":
        cmd_uses(t, sys.argv[3:])
    else:
        print(__doc__)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
