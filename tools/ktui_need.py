#!/usr/bin/env python3
"""Resolve the transitive #include closure for the 8-widget KTUI subset.

Reads the GitHub tree JSON and the already-downloaded headers, follows both
<ktui/...> and "..." includes, and emits the list of repo-relative paths that
still need fetching.  Run repeatedly after each fetch batch until empty.
"""
import os, re, sys, json

BASE = os.path.join(os.path.dirname(__file__), '..', 'third_party', 'ktui')
TREE = os.path.join(os.path.dirname(__file__), '..', 'build', 'ktprobe', 'kt_tree.json')
WIDGETS = ['label','button','vstack','hstack','textbox','checkbox','toggle_switch','slider']

inc_re = re.compile(r'#include\s*[<"](ktui/[^>"]+)[>"]')
local_re = re.compile(r'#include\s*"([^"]+)"')

d = json.load(open(TREE))
available = {x['path'] for x in d['tree'] if x['type']=='blob'}

queue = []
for w in WIDGETS:
    for f in os.listdir(os.path.join(BASE,'widgets',w)):
        if f.endswith(('.hpp','.cpp')):
            queue.append('KTUI/include/ktui/widgets/%s/%s' % (w,f))
for sub in ('core','layout','theme','pal','tree','presentation'):
    for f in os.listdir(os.path.join(BASE,sub)):
        if f.endswith('.hpp'):
            queue.append('KTUI/include/ktui/%s/%s' % (sub,f))

seen=set(); need=set()
while queue:
    rel=queue.pop()
    if rel in seen: continue
    seen.add(rel)
    local = os.path.join(BASE, rel[len('KTUI/'):])
    if os.path.exists(local):
        txt=open(local,encoding='utf-8',errors='replace').read()
        for m in inc_re.finditer(txt): queue.append('KTUI/'+m.group(1))
        for m in local_re.finditer(txt):
            queue.append(os.path.normpath(os.path.join(os.path.dirname(rel),m.group(1))).replace('\\','/'))
    elif rel in available:
        need.add(rel)
    else:
        print('WARN unresolved: '+rel, file=sys.stderr)

for x in sorted(need):
    print(x)
