#!/usr/bin/env python3
"""Every I/O of two placed designs (nextpnr --write JSON) side by side: bel, buffer type and pad settings. A design
for this board must match the shipped capture core's pins exactly (outputs only where it drives, PCI_CLAMP=OFF on
every input; see pins.cst).  io_same.py CORE_pnr.json OTHER_pnr.json   (exit 1 on any difference)"""
import json, sys
def io(path):
    m = json.load(open(path))['modules']['top']; out = {}
    for n, c in m['cells'].items():
        if c['type'] in ('IBUF', 'OBUF'):
            a = c.get('attributes', {})
            out[a.get('NEXTPNR_BEL')] = (c['type'], {k: v for k, v in sorted(a.items()) if k.startswith('&') or k in ('IO_TYPE',)})
    return out
a, b = io(sys.argv[1]), io(sys.argv[2])
print('core', len(a), 'bus', len(b))
for bel in sorted(set(a) | set(b)):
    x, y = a.get(bel), b.get(bel)
    print(bel, 'SAME' if x == y else 'DIFF', x if x == y else (x, y))
sys.exit(0 if a == b else 1)
