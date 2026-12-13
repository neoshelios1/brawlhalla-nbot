# v8.41: research/rehber/research_combos.md (web combo guides with sources; not included) -> config/bot_guide_combos.csv
# Row: weapon;prev;next;kind;source;max_damage;condition
#   kind: true (source says "true"/"kill"), string (has a dodge window / the "NOT true" list)
#   source: number of distinct source groups (PG/CI/BS count as one group, KOS is not counted)
#   max_damage: "(low %)" / "(white)" -> 60 (2021 Gauntlets guide: white-orange ~0-100; only numeric mapping), else -1
# Skipped: legend-specific rows, +GC / +CD (the bot does not gravity cancel / chase dodge), niche/read/combo types.
import re, sys
src = sys.argv[1] if len(sys.argv) > 1 else 'research/rehber/research_combos.md'
out = sys.argv[2] if len(sys.argv) > 2 else 'config/bot_guide_combos.csv'
KIND = {'NLight':'NLight','SLight':'SLight','DLight':'DLight','NAir':'NAir','SAir':'SAir','DAir':'DAir',
        'Recovery':'Recovery','Rec':'Recovery','GroundPound':'GroundPound','GP':'GroundPound',
        'NSig':'NSig','SSig':'SSig','DSig':'DSig'}
WEP = {'Sword':'Sword','Hammer':'Hammer','Spear':'Spear','Pistol':'Pistol','Blasters':'Pistol','RocketLance':'RocketLance',
       'Rocket':'RocketLance','Katar':'Katar','Katars':'Katar','Axe':'Axe','Bow':'Bow','Fists':'Fists','Gauntlets':'Fists',
       'Scythe':'Scythe','Cannon':'Cannon','Orb':'Orb','Greatsword':'Greatsword','Boots':'Boots','Chakram':'Chakram',
       'Unarmed':'Unarmed'}
def step_kinds(step):
    if '+GC' in step or '+CD' in step: return None
    alts = []
    for a in step.split('/'):
        toks = re.findall(r'\b(e?(?:NLight|SLight|DLight|NAir|SAir|DAir|Recovery|Rec|GroundPound|GP|NSig|SSig|DSig))\b', a)
        if toks:
            t = toks[0]
            if t.startswith('e') and t[1:] in KIND: t = t[1:]
            alts.append(KIND[t])
    return alts
def chain(cell):
    steps = []
    for st in re.split(r'→|->', cell):
        k = step_kinds(st)
        if k is None: return steps, True
        if k: steps.append(k)
    return steps, False
def nsrc(cell):
    ids = set(re.findall(r'\[([A-Za-z0-9\-\.]+)\]', cell))
    ids = {('PG' if i in ('PG','CI','BS') else i) for i in ids if i != 'KOS' and not i.startswith('P')} | \
          ({'PG'} if ids & {'PG','CI','BS'} else set())
    ids = {i for i in ids if not re.match(r'^P\d', i)}
    return max(1, len(ids))
rows = {}
def add(w, a, b, tur, n, mx, cond):
    k = (w, a, b)
    old = rows.get(k)
    # true > string; within the same kind, more sources wins
    if old is None or (old[0] != 'true' and tur == 'true') or (old[0] == tur and n > old[1]):
        rows[k] = (tur, n, mx, cond)
weapon = None; avoid = False
for line in open(src, encoding='utf-8'):
    h = re.match(r'^## (\S+)', line)
    if h:
        weapon = WEP.get(h.group(1)); avoid = line.startswith('## Strings the sources say are NOT true')
        continue
    if not line.startswith('|') or line.startswith('|---'): continue
    c = [x.strip() for x in line.strip().strip('|').split('|')]
    if avoid:
        if len(c) < 4: continue
        w = WEP.get(c[0].split()[0]) if c[0] else None
        if w is None: continue
        for part in c[1].split(';'):
            s, cut = chain(part)
            for i in range(len(s) - 1):
                for a in s[i]:
                    for b in s[i+1]: add(w, a, b, 'string', nsrc(c[3]), -1, 'NOT true list')
        continue
    if weapon is None or len(c) < 5 or c[0] in ('Starter',): continue
    typ = c[3].lower()
    if '**' in c[0] or '**' in c[1] or 'legend' in typ: continue
    if 'string' in typ: tur = 'string'   # "string ("semi-true")" counts as string
    elif 'true' in typ and 'niche' not in typ: tur = 'true'
    else: continue
    mx = 60 if re.search(r'\((low|white)', typ) else -1
    s1, _ = chain(c[0]); s2, _ = chain(c[1])
    s = s1 + s2
    for i in range(len(s) - 1):
        for a in s[i]:
            for b in s[i+1]: add(weapon, a, b, tur, nsrc(c[4]), mx, c[2].replace(';', ','))
with open(out, 'w', encoding='utf-8', newline='\r\n') as f:
    f.write('# Source: research/rehber/research_combos.md (web guides, 2026-12-06; source URLs and dates are listed there).\n')
    f.write('# Generator: tools/guide_combos.py. The bot adds this to its combo book as a prior (pseudo tries); its own measurements win.\n')
    f.write('weapon;prev;next;kind;source;max_damage;condition\n')
    for (w, a, b), (tur, n, mx, cond) in sorted(rows.items()):
        f.write(f'{w};{a};{b};{tur};{n};{mx};{cond[:120]}\n')
print(len(rows), 'rows', sum(1 for v in rows.values() if v[0]=='true'), 'true')
