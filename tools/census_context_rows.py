import re, glob, sys, collections
root = sys.argv[1]
reg = open(root + '/host/src/experiments.cpp').read()
rows = re.findall(r'\{"([a-z0-9_]+)", ([0-9A-Za-z]+), Expect::k([A-Za-z]+), Tier::k([A-Za-z]+)', reg)
disp = dict(re.findall(r'name == "([a-z0-9_]+)"\) ok = (run_[a-z0-9_]+)\(', reg))
src = {f: open(f).read() for f in glob.glob(root + '/host/src/*.cpp')}
ALL = {}
def body1(fn):
    for f, s in src.items():
        m = re.search(r'^bool ' + fn + r'\(', s, re.M)
        if m:
            e = re.search(r'^\}', s[m.start():], re.M)
            return s[m.start(): m.start() + (e.end() if e else 20000)]
    return None
def body(fn, depth=2, seen=None):
    seen = seen if seen is not None else set()
    if fn in seen: return ''
    seen.add(fn)
    b = body1(fn)
    if b is None: return None if depth == 2 else ''
    if depth > 0:
        for callee in set(re.findall(r'\b([a-z][a-z0-9_]{3,})\(', b)):
            if callee in seen or callee in ('printf','check','size','push_back','begin','end'): continue
            if any(re.search(r'^(?:static |inline )?[A-Za-z_:<>0-9 ,*&]+ ' + callee + r'\(', s2, re.M) for s2 in src.values()):
                for f2, s2 in src.items():
                    m = re.search(r'^(?:static |inline )?[A-Za-z_:<>0-9 ,*&]+ ' + callee + r'\(.*\)\s*(?:const\s*)?\{', s2, re.M)
                    if m:
                        e = re.search(r'^\}', s2[m.start():], re.M)
                        b += s2[m.start(): m.start() + (e.end() if e else 5000)]
                        seen.add(callee)
                        break
    return b
pat = re.compile(r'context_slots|context_source|ctx_slots|ctx_param|ctx_proto|kContext|active_context|set_context|ctx_pin|context_present|\.slots *=')
# Optional argv[2] (§110 Stage 0 on the factored candidate, 2026-12-10): an EXTRA regex whose
# hits are appended as a second column. Without it the output is the registered census, unchanged.
extra = re.compile(sys.argv[2]) if len(sys.argv) > 2 else None
out = collections.Counter(); lines = []
for name, ticks, exp, tier in rows:
    if tier not in ('Fast', 'Long', 'Teach'): continue
    fn = disp.get(name)
    b = body(fn) if fn else None
    if b is None: cls = 'UNRESOLVED'
    else:
        hits = sorted(set(pat.findall(b)))
        cls = 'CONTEXT(' + ','.join(hits) + ')' if hits else 'no-context-code'
    key = (exp, 'ctx' if cls.startswith('CONTEXT') else ('unres' if cls == 'UNRESOLVED' else 'none'))
    out[key] += 1
    xcol = ''
    if extra is not None and b is not None:
        xh = sorted(set(extra.findall(b)))
        xcol = '  EXTRA(' + ','.join(xh) + ')' if xh else ''
        if xh: out[(exp, 'extra')] += 1
    lines.append(f'{tier:5s} {exp:5s} {name:22s} {fn or "-":34s} {cls}{xcol}')
print('\n'.join(lines)); print(); 
for k, v in sorted(out.items()): print(k, v)
