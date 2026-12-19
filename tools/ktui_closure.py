#!/usr/bin/env python3
"""Compute the transitive ktui include closure for the 8-widget subset."""
import os, re, sys

BASE = os.path.join(os.path.dirname(__file__), '..', 'third_party', 'ktui')
WIDGETS = ['label','button','vstack','hstack','textbox','checkbox','toggle_switch','slider']

inc_re = re.compile(r'#include\s*[<"](ktui/[^>"]+)[>"]')
local_re = re.compile(r'#include\s*"([^"]+)"')

seen = set()
missing = []
queue = []

# roots: all pulled widget headers + .cpp
for w in WIDGETS:
    d = os.path.join(BASE, 'widgets', w)
    for f in sorted(os.listdir(d)):
        if f.endswith(('.hpp','.cpp')):
            queue.append(os.path.relpath(os.path.join(d,f), BASE))

# also core/layout/theme/pal/tree roots
for sub in ('core','layout','theme','pal','tree','presentation'):
    d = os.path.join(BASE, sub)
    for f in sorted(os.listdir(d)):
        if f.endswith('.hpp'):
            queue.append(os.path.relpath(os.path.join(d,f), BASE))

def norm(p):
    return os.path.normpath(p).replace('\\','/')

while queue:
    rel = norm(queue.pop())
    if rel in seen:
        continue
    seen.add(rel)
    path = os.path.join(BASE, rel)
    if not os.path.exists(path):
        missing.append(rel)
        continue
    txt = open(path, encoding='utf-8', errors='replace').read()
    for m in inc_re.finditer(txt):
        # ktui/foo/bar.hpp -> relative to BASE
        queue.append(m.group(1)[len('ktui/'):])
    for m in local_re.finditer(txt):
        d = os.path.dirname(rel)
        queue.append(os.path.join(d, m.group(1)))

print('== transitive closure: %d files ==' % len(seen))
for sub in sorted(set(x.split('/')[0] for x in seen)):
    items = sorted(x for x in seen if x.split('/')[0]==sub)
    b = sum(os.path.getsize(os.path.join(BASE,x)) for x in items if os.path.exists(os.path.join(BASE,x)))
    print('\n[%s] %d files, %d bytes' % (sub,len(items),b))
    for x in items:
        p = os.path.join(BASE,x)
        sz = os.path.getsize(p) if os.path.exists(p) else -1
        mark = ' MISSING' if sz<0 else ''
        print('  %8d  %s%s' % (sz,x,mark))

print('\n== path-mapped ktui headers not in our shim tree ==')
for m in sorted(missing):
    print('  ', m)
