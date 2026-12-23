# review.py <out dir> <materials.txt> <run dir>...: candidate textures for the material table.
# Merges survey runs, drops textures the table already lists, and writes contact sheets
# (cand_NN.png, 8 x 5 cells of 168 px) with an index (cand_NN.txt). Candidates:
#   S: drawn with the game's bump + specular stages on level geometry (largest area first);
#   F: plain, facing up, large (floors).
# Index line: cell, hash, levels, kind, what the runtime infers, statistics.
import csv
import os
import subprocess
import sys
from collections import Counter

out, table, runs = sys.argv[1], sys.argv[2], sys.argv[3:]
here = os.path.dirname(os.path.abspath(__file__))
listed = set()
for line in open(table, encoding='utf-8'):
    line = line.split('#')[0].split()
    if len(line) >= 2:
        listed.add(line[0].lower())

tex = {}
for run in runs:
    path = os.path.join(run, 'materials', 'survey.csv')
    if not os.path.exists(path):
        continue
    lv = os.path.basename(os.path.normpath(run)).split('-')[1]
    rows = list(csv.DictReader(open(path)))
    by = {r['hash']: r for r in rows}
    world = Counter()
    for r in rows:
        if int(r['draws']) and 'top_mtx' in r:
            world[r['top_mtx']] += int(r['tris'])
    wm = world.most_common(1)[0][0] if world else None
    # In a run of many frames the view matrix changes with every sway of the camera: the matrix
    # hash tells level geometry from props only when most triangles agree on one (a single frame).
    if wm is not None and world[wm] < 0.5 * sum(world.values()):
        wm = None
    for r in rows:
        if int(r['draws']) == 0:
            continue
        f = os.path.join(run, 'materials', 'tex_%s.png' % r['hash'])
        if not os.path.exists(f):
            continue
        b = by.get(r['bump_hash'])
        t = tex.setdefault(r['hash'], dict(hash=r['hash'], file=f, levels=set(), area=0.0, up=0.0, shaded=False, world=False, prop=False,
                                          skinned=False, cut=True, st=r, bump=0.0, cls=r.get('class', '?')))
        a = float(r['area'])
        t['levels'].add(lv)
        t['up'] = (t['up'] * t['area'] + float(r['up']) * a) / (t['area'] + a) if t['area'] + a > 0 else 0
        t['area'] += a
        t['shaded'] |= int(r['bump_draws']) > 0 or int(r['litsphere_draws']) > 0
        t['cut'] &= int(r['cutout_draws']) == int(r['draws'])
        t['skinned'] |= int(r.get('skinned_draws', 0) or 0) > 0
        if wm is not None:
            if r['top_mtx'] == wm:
                t['world'] = True
            else:
                t['prop'] = True
        else:
            t['world'] = True
        if b:
            t['bump'] = max(t['bump'], float(b['detail']))

cand = []
for t in tex.values():
    if t['hash'] in listed or t['cut']:
        continue
    st = t['st']
    if float(st['bright']) > 0.5:
        continue
    if t['shaded'] and t['world']:
        t['kind'] = 'S'
        cand.append(t)
    elif not t['shaded'] and t['world'] and t['up'] > 0.6 and t['area'] > 500:
        t['kind'] = 'F'
        cand.append(t)
    elif not t['shaded'] and t['area'] > 300:
        t['kind'] = 'P'  # plain, not a floor: trains, doors, railings hide among walls and signs
        cand.append(t)
cand.sort(key=lambda t: (t['kind'], -t['area']))
print(len(tex), 'textures,', len(cand), 'candidates (%d S, %d F), %d already listed' % (
    sum(t['kind'] == 'S' for t in cand), sum(t['kind'] == 'F' for t in cand), len(listed)))
os.makedirs(out, exist_ok=True)
per = 40
for n in range(0, len(cand), per):
    part = cand[n:n + per]
    name = os.path.join(out, 'cand_%02d' % (n // per))
    subprocess.run([sys.executable, os.path.join(here, 'sheet.py'), name + '.png', '168', '8'] + [t['file'] for t in part], check=True,
                   stdout=subprocess.DEVNULL)
    with open(name + '.txt', 'w') as f:
        for i, t in enumerate(part):
            st = t['st']
            f.write('%d,%d %s %-18s %s%s%s %-8s up %.2f sat %.2f lum %.2f det %.3f bump %.3f %sx%s\n' % (
                i // 8, i % 8, t['hash'], ','.join(sorted(t['levels']))[:18], t['kind'], 'p' if t['prop'] else '-', 'K' if t['skinned'] else '-',
                t['cls'], t['up'], float(st['sat']), float(st['lum']), float(st['detail']), t['bump'], st['w'], st['h']))
