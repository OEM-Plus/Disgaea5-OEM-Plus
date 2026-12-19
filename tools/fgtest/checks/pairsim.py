# The mod's sprite pairing (Fits, FindPrevSprite) replayed on a dump's logs: the rule as built, and the changed rule.
import sys, math, collections
KX, KY, MAXJ, STILL, SLACK, ORDER, RESTED = 640.0, 360.0, 64.0, 2.0, 4.0, 0.5, 4
def load(path, first):
    lines = open(path, encoding='utf-8').read().splitlines(); head = lines[0].split('\t'); out = []
    for line in lines[1:]:
        c = line.split('\t'); d = dict(zip(head[:first], c[:first])); v = [float(x) for x in c[first:]]
        xs = [a / (w or 1) * KX for a, w in zip(v[0::6], v[3::6])]; ys = [a / (w or 1) * KY for a, w in zip(v[1::6], v[3::6])]
        d.update(cx=sum(xs) / len(xs), cy=sum(ys) / len(ys), hw=(max(xs) - min(xs)) / 2, hh=(max(ys) - min(ys)) / 2, nf=len(v), pts=list(zip(xs, ys)))
        d.update(ox=xs[0] - d['cx'], oy=ys[0] - d['cy'])
        out.append(d)
    return out
def run(stem, new):
    rec, now = load(stem + '_1_sprites.tsv', 11), load(stem + '_3_sprites.tsv', 14)
    for r in rec: r.update(mx=float(r['motion_x']), my=float(r['motion_y']), rest=int(r['rest']), hist=r['paired'] == '1', grp=int(r['group_before']), used=False)
    by = collections.defaultdict(list)
    for i, r in enumerate(rec): by[r['key']].append(i)
    def fits(i, s, many=False):
        p = rec[i]
        if p['used']: return None
        dx, dy = s['cx'] - p['cx'], s['cy'] - p['cy']; dd = dx * dx + dy * dy
        if dd >= MAXJ * MAXJ: return None
        size = abs(s['hw'] - p['hw']) + abs(s['hh'] - p['hh'])
        turn = math.hypot(s['ox'] - p['ox'], s['oy'] - p['oy'])
        if new and many and turn >= MAXJ: return None
        if new: size = max(size, turn)
        ok = dd <= STILL * STILL; cost = math.sqrt(dd)
        if (p['mx'] or p['my']) and (not p['hist'] or p['rest'] < RESTED):
            e = math.hypot(dx - p['mx'], dy - p['my'])
            if e <= max(SLACK, 1.5 * math.hypot(p['mx'], p['my'])) and (not ok or e < cost): cost, ok = e, True
        return (cost + size, size) if ok else None
    ranks = collections.Counter(); wrong = []; paired = 0; changed = 0
    for s in now:
        cand = [i for i in by.get(s['key'], []) if rec[i]['nf'] == s['nf']]
        rank = ranks[(s['twin'], s['key'])]; ranks[(s['twin'], s['key'])] += 1
        jr = cand[rank] if rank < len(cand) else None
        j = None
        if cand:
            many = len(cand) > 1
            fr = fits(jr, s, many) if jr is not None else None
            if fr and fr[0] <= ORDER: j = jr
            else:
                best, bsize = math.inf, 0.0
                for i in cand:
                    f = fits(i, s, many)
                    if f and f[0] < best:
                        best, bsize, j = f[0], f[1], i
                        if f[0] == 0: break
                steady = len(cand) > 1 and rec[cand[0]]['grp'] == len(cand)
                if fr and j != jr and (best > ORDER if steady else fr[0] <= best + ORDER):
                    if not new or fr[1] <= bsize + ORDER: j = jr
        if j is not None: rec[j]['used'] = True; paired += 1
        s['sim'] = rec[j]['seq'] if j is not None else '-1'
        changed += s['sim'] != s['seq']
        # the right record: the nearest in place and size of all (used or not)
        cd = lambda i: sum(math.hypot(a[0] - b[0], a[1] - b[1]) for a, b in zip(s['pts'], rec[i]['pts'])) / len(s['pts'])
        own = min(cand, key=cd) if cand else None
        if j is not None and own is not None and j != own:
            off = cd(j) - cd(own)
            if off > 8.0: wrong.append((s['key'][:8], round(s['hw'] * 2), rec[j]['seq'], round(rec[j]['hw'] * 2), rec[own]['seq'], round(rec[own]['hw'] * 2)))
    return len(now), paired, changed, wrong
for stem in sys.argv[1:]:
    for new in (False, True):
        n, paired, changed, wrong = run(stem, new)
        print('%s  %s: %d sprites, %d paired, %d picks unlike the game log, %d paired with another sprite\'s record' % (stem[-15:], 'changed rule' if new else 'rule as built', n, paired, changed, len(wrong)))
        for w in wrong[:8]: print('      image %s, %d wide: took record #%s (%d wide), its own is #%s (%d wide)' % w)
