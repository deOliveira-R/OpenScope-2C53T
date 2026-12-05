#!/usr/bin/env python3
"""nextpnr's SDF for the timed routed run (bench/run.py SDF=max|typ|min, tools/routed_netlist.py --sdf).
  routed_sdf.py scale IN OUT FACTOR          a copy of IN with every delay times FACTOR (rounded to the unit)
  routed_sdf.py audit NETLIST SDF JSON CORNER  the timed netlist against the SDF, read from the netlist's text alone:
                                               every IOPATH and INTERCONNECT entry carried once by a delay element
                                               on the right wire, or zero, or on an output nothing uses; anything
                                               else fails (exit 1). Also lists what the SDF does not time.
The netlist carries the delays itself as transport delays (sim/cells_timed.sv ROUTED_DLY), in the SDF's unit."""
import json, re, sys
from collections import defaultdict, Counter

CORNERS = {'min': 0, 'typ': 1, 'max': 2}                # an SDF triple (min:typ:max)
UNIT = '1ps'                                            # sim/cells_timed.sv's timescale: the delays' unit
TRIPLE = re.compile(r'\(([-\d.]*):([-\d.]*):([-\d.]*)\)')
LUTS = ('LUT1', 'LUT2', 'LUT3', 'LUT4')
ASYNC = {'DFFC': 'CLEAR', 'DFFCE': 'CLEAR', 'DFFP': 'PRESET', 'DFFPE': 'PRESET'}   # Yosys gowin cells_sim.v


class SdfError(Exception):
    pass


def unesc(s):
    return re.sub(r'\\(.)', r'\1', s)


def pin(s):
    """'inst/port' (SDF, escaped) -> (inst, port)"""
    i, p = unesc(s).rsplit('/', 1)
    return i, p


def read(path, corner):
    """the SDF as {'timescale', 'iopath': [(inst, celltype, src, dst, ps)], 'interconnect': [(src_pin, dst_pin, ps)],
    'timingcheck': [(inst, celltype, text)]}; rise and fall must be equal (a transport delay has one value)"""
    t = open(path).read()
    ts = re.search(r'\(TIMESCALE\s+(\S+)\)', t)
    if not ts or ts.group(1) != UNIT: raise SdfError('%s: TIMESCALE %s, the models want %s' % (path, ts and ts.group(1), UNIT))
    k = CORNERS[corner]
    def val(a, b):
        va, vb = TRIPLE.fullmatch(a).groups(), TRIPLE.fullmatch(b).groups()
        if va != vb: raise SdfError('rise %s and fall %s differ' % (a, b))
        x = float(va[k])
        if x != int(x) or x < 0: raise SdfError('delay %s is not a whole number of %s' % (va[k], UNIT))
        return int(x)
    out = {'timescale': ts.group(1), 'iopath': [], 'interconnect': [], 'timingcheck': []}
    for c in re.split(r'\(CELL\b', t)[1:]:
        ty = re.search(r'\(CELLTYPE\s+"([^"]+)"\)', c).group(1)
        inst = unesc(re.search(r'\(INSTANCE\s*([^)]*)\)', c).group(1).strip())
        for a, b, d1, d2 in re.findall(r'\(IOPATH\s+(\S+)\s+(\S+)\s+(\([^)]*\))\s+(\([^)]*\))\)', c):
            out['iopath'].append((inst, ty, a, b, val(d1, d2)))
        for a, b, d1, d2 in re.findall(r'\(INTERCONNECT\s+(\S+)\s+(\S+)\s+(\([^)]*\))\s+(\([^)]*\))\)', c):
            out['interconnect'].append((pin(a), pin(b), val(d1, d2)))
        for x in re.findall(r'\((SETUPHOLD|SETUP|HOLD|RECOVERY|REMOVAL|RECREM|WIDTH|PERIOD)\s', c):
            out['timingcheck'].append((inst, ty, x))
    all_io = len(re.findall(r'\(IOPATH\s', t)); all_ic = len(re.findall(r'\(INTERCONNECT\s', t))
    if all_io != len(out['iopath']) or all_ic != len(out['interconnect']):
        raise SdfError('parsed %d of %d IOPATH, %d of %d INTERCONNECT' % (len(out['iopath']), all_io,
                                                                        len(out['interconnect']), all_ic))
    return out


def scale(src, dst, factor):
    """a copy of the SDF with every number of every triple times factor, rounded to the unit"""
    t = open(src).read()
    def f(m):
        return '(%s)' % ':'.join('' if x == '' else str(int(round(float(x) * factor))) for x in m.groups())
    open(dst, 'w').write(TRIPLE.sub(f, t))


def plan(sdf, cells, restored):
    """the delay elements for the netlist: {(cell, port, out): {...}} for input pins (out: the ALU output a copy
    drives, else None), {(cell, port): {...}} for output pins; the LUTs' and ALUs' pin -> output IOPATHs go to the
    input pin (a transport delay per input is exact for one output: rise = fall everywhere), the flip-flops' and
    the RAM's clock -> output to the output; an asynchronous clear's longer path is the difference on its pin."""
    drv = {}
    for n, c in cells.items():
        for p, bits in c['connections'].items():
            if c['port_directions'].get(p) == 'output':
                for b in bits: drv[b] = (n, p)
    ins = defaultdict(dict); outs = {}; na = []
    def alu_outs(n):
        return [o for o in ('SUM', 'COUT') if cells[n]['connections'].get(o)]
    for inst, ty, a, b, ps in sdf['iopath']:
        c = cells.get(inst)
        if not c or c['type'] != ty: raise SdfError('IOPATH on %s (%s): not that cell in the JSON' % (inst, ty))
        if not c['connections'].get(b):
            na.append(('IOPATH', inst, a, b, ps)); continue          # an output nothing reads
        if ty in LUTS and b == 'F':
            ins[(inst, a, None)].update(io=a + '->' + b, io_ps=ps)
        elif ty == 'ALU' and b in ('SUM', 'COUT'):
            ins[(inst, a, b)].update(io=a + '->' + b, io_ps=ps)
        elif ty.startswith('DFF') and a == 'CLK' and b == 'Q':
            outs[(inst, 'Q')] = dict(io=a + '->' + b, io_ps=ps)
        elif ty in ASYNC and a == ASYNC[ty] and b == 'Q':
            ins[(inst, a, None)].update(io=a + '->' + b, io_ps=ps)
        elif ty == 'SDP' and a == 'CLKB' and re.fullmatch(r'DO\d+', b):
            outs[(inst, b)] = dict(io=a + '->' + b, io_ps=ps)
        else:
            raise SdfError('IOPATH %s %s -> %s on a %s: no rule for it' % (inst, a, b, ty))
    for key in [k for k in ins if cells[k[0]]['type'] in ASYNC]:       # the clear's path less the clock's
        inst = key[0]; clk = outs.get((inst, 'Q'))
        if not clk: raise SdfError('%s: %s->Q without CLK->Q' % (inst, key[1]))
        extra = ins[key]['io_ps'] - clk['io_ps']
        if extra < 0: raise SdfError('%s: %s->Q shorter than CLK->Q: not modelled' % (inst, key[1]))
        ins[key]['extra_ps'] = -clk['io_ps']
    for (si, sp), (di, dp), ps in sdf['interconnect']:
        c = cells.get(di)
        if not c: raise SdfError('INTERCONNECT to %s/%s: no such cell' % (di, dp))
        bits = c['connections'].get(dp)
        if not bits or (di, dp) in restored: raise SdfError('INTERCONNECT to %s/%s: the pin is not on a JSON net' % (di, dp))
        if drv.get(bits[0]) != (si, sp):
            raise SdfError('INTERCONNECT %s/%s -> %s/%s: the net is driven by %s' % (si, sp, di, dp, drv.get(bits[0])))
        for o in (alu_outs(di) if c['type'] == 'ALU' else [None]):
            ins[(di, dp, o)].update(ic=si + '/' + sp, ic_ps=ps)
    for k, v in ins.items():
        for f in ('ic', 'io'): v.setdefault(f, ''); v.setdefault(f + '_ps', 0)
        v.setdefault('extra_ps', 0)
        v['d_ps'] = v['ic_ps'] + v['io_ps'] + v['extra_ps']
    for v in outs.values():
        v.update(ic='', ic_ps=0, extra_ps=0, d_ps=v['io_ps'])
    split = {n for n, c in cells.items() if c['type'] == 'ALU' and len(alu_outs(n)) == 2}
    return {'in': dict(ins), 'out': outs, 'split': split, 'not_applicable': na}


# ---------------------------------------------------------------- the audit
INST = re.compile(r'^  (\w+) (?:#\((.*)\) )?\\(\S+)\s+\((.*)\);$')
CONN = re.compile(r'\.(\w+)\(([^()]*)\)')
PARAM = re.compile(r'\.(\w+)\(("(?:[^"\\]|\\.)*"|[^,()]*)\)')


def audit(netlist, sdf_path, json_path, corner):
    sdf = read(sdf_path, corner)
    cells = json.load(open(json_path))['modules']['top']['cells']
    dly = []; inst = {}
    drive = {}; reads = defaultdict(list)
    for l in open(netlist):
        m = INST.match(l.rstrip('\n'))
        if not m: continue
        typ, prm, name, cn = m.groups()
        conns = dict(CONN.findall(cn))
        if typ == 'ROUTED_DLY':
            p = {k: (v[1:-1] if v.startswith('"') else int(v)) for k, v in PARAM.findall(prm)}
            dly.append(dict(p, name=name, A=conns['A'], Y=conns['Y']))
            drive[conns['Y']] = ('DLY', len(dly) - 1); reads[conns['A']].append(('DLY', len(dly) - 1))
        elif typ == 'ROUTED_ASYNC_WIN':
            continue
        else:
            base = name.split('~')[0]
            if base not in cells: raise SdfError('netlist instance %s not in the JSON' % name)
            inst[name] = (base, typ, conns)
            for port, w in conns.items():
                d = cells[base]['port_directions'].get(port)
                if d == 'output' and w: drive[w] = ('PIN', base, port)
                elif d == 'input' and w: reads[w].append(('PIN', base, port, name))
    bad = []
    def source(w, seen=0):
        """the cell pin a wire comes from, through delay elements, and the delays on the way"""
        path = []
        while True:
            d = drive.get(w)
            if d is None: return None, path
            if d[0] == 'PIN': return (d[1], d[2]), path
            k = dly[d[1]]; path.append(d[1]); w = k['A']
    def sink(w):
        """the cell pins a wire reaches through delay elements"""
        out = []; todo = [(w, [])]
        while todo:
            x, path = todo.pop()
            for r in reads.get(x, []):
                if r[0] == 'PIN': out.append(((r[1], r[2]), path))
                else: todo.append((dly[r[1]]['Y'], path + [r[1]]))
        return out
    carried = Counter()
    clkq = {i_: ps for i_, _, a, b, ps in sdf['iopath'] if a == 'CLK' and b == 'Q'}
    for i, k in enumerate(dly):
        if k['D_PS'] != k['IC_PS'] + k['IO_PS'] + k['EXTRA_PS']: bad.append('%s: D_PS is not the sum of its parts' % k['name'])
        if not k['IC'] and not k['IO']: bad.append('%s: carries no SDF entry' % k['name'])
        pi0 = tuple(k['PIN'].rsplit('/', 1))
        if k['EXTRA_PS']:                                # only a clear / preset: less its cell's CLK->Q
            ty = cells.get(pi0[0], {}).get('type')
            if ty not in ASYNC or pi0[1] != ASYNC[ty] or k['EXTRA_PS'] != -clkq.get(pi0[0], 0) or not k['IO']:
                bad.append('%s: EXTRA_PS %d is not minus its CLK->Q on a clear / preset' % (k['name'], k['EXTRA_PS']))
        src, _ = source(k['A'])
        dst = [p for p, _ in sink(k['Y'])]
        pi = tuple(k['PIN'].rsplit('/', 1))
        on_output = k['IO'] and pi[1] == k['IO'].split('->')[1]
        if not on_output and set(dst) != {pi}:           # a pin's delay must reach that pin and nothing else
            bad.append('%s: reaches %s, not only %s' % (k['name'], sorted(set(dst))[:3], k['PIN']))
        if k['IC']:
            if src != tuple(k['IC'].rsplit('/', 1)): bad.append('%s: comes from %s, not %s' % (k['name'], src, k['IC']))
            if pi not in dst: bad.append('%s: does not reach %s' % (k['name'], k['PIN']))
            carried[('IC', k['IC'], k['PIN'], k['IC_PS'])] += 1
        if k['IO']:
            a, b = k['IO'].split('->')
            on_out = pi[1] == b
            if on_out and src != pi: bad.append('%s: not on the output %s' % (k['name'], k['PIN']))
            if not on_out and pi not in dst: bad.append('%s: does not reach %s' % (k['name'], k['PIN']))
            carried[('IO', pi[0], a, b, k['IO_PS'])] += 1
    applied = Counter(); zero = Counter(); missing = []; sums = Counter()
    for (si, sp), (di, dp), ps in sdf['interconnect']:
        key = ('IC', si + '/' + sp, di + '/' + dp, ps); ty = cells[di]['type']
        want = 2 if ty == 'ALU' and all(cells[di]['connections'].get(o) for o in ('SUM', 'COUT')) else 1
        if ps == 0:                                   # no element: the pin must be on the source's wire
            srcs = [source(cn[dp])[0] for b, t, cn in inst.values() if b == di and cn.get(dp)]
            carried.pop(key, 0)                        # a pin delay carrying only its IOPATH labels it with 0
            if srcs and all(s == (si, sp) for s in srcs): zero['INTERCONNECT'] += 1
            else: missing.append('INTERCONNECT %s/%s -> %s/%s (0): not connected so' % (si, sp, di, dp))
        elif carried.pop(key, 0) == want:
            applied['INTERCONNECT'] += 1; sums['INTERCONNECT'] += ps
        else:
            missing.append('INTERCONNECT %s/%s -> %s/%s %d ps' % (si, sp, di, dp, ps))
    na = 0
    for i_, ty, a, b, ps in sdf['iopath']:
        if not cells[i_]['connections'].get(b): na += 1; continue
        key = ('IO', i_, a, b, ps)
        if ps == 0: zero['IOPATH'] += 1; continue
        if carried.pop(key, 0) >= 1: applied['IOPATH'] += 1; sums['IOPATH'] += ps
        else: missing.append('IOPATH %s %s -> %s %d ps (%s)' % (i_, a, b, ps, ty))
    extra_labels = [k for k, v in carried.items() if v]
    # what the SDF does not time: connected pins with no INTERCONNECT, outputs with no IOPATH
    has_ic = {(d[0], d[1]) for _, d, _ in sdf['interconnect']}
    has_io_out = {(i_, b) for i_, _, _, b, _ in sdf['iopath']}
    untimed_in = Counter(); untimed_out = Counter()
    drv_t = {}
    for n, c in cells.items():
        for p, bits in c['connections'].items():
            if c['port_directions'].get(p) == 'output' and bits: drv_t[bits[0]] = c['type'] + '.' + p
    for n, c in cells.items():
        for p, bits in c['connections'].items():
            d = c['port_directions'].get(p)
            if not bits: continue
            if d == 'input' and (n, p) not in has_ic:
                untimed_in['%s.%s <- %s' % (c['type'], p, drv_t.get(bits[0], 'a top port / restored wire'))] += 1
            if d == 'output' and (n, p) not in has_io_out:
                untimed_out['%s.%s' % (c['type'], p)] += 1
    restored = Counter()                                 # pins the JSON leaves empty that the netlist connects
    for name, (b, t, cn) in inst.items():
        for p, w in cn.items():
            if w and not w.startswith("1'b") and not cells[b]['connections'].get(p) and cells[b]['port_directions'].get(p) == 'input':
                restored['%s.%s' % (t, p)] += 1
    if restored: untimed_in.update({'%s (restored, inside the IO tile or the PLL pin)' % k: v for k, v in restored.items()})
    n_io, n_ic = len(sdf['iopath']), len(sdf['interconnect'])
    print('SDF %s (%s, corner %s): %d IOPATH, %d INTERCONNECT, %d timing checks' % (sdf_path, sdf['timescale'], corner,
          n_io, n_ic, len(sdf['timingcheck'])))
    print('  applied as delay elements: %d IOPATH (sum %d ps), %d INTERCONNECT (sum %d ps); %d delay elements'
          % (applied['IOPATH'], sums['IOPATH'], applied['INTERCONNECT'], sums['INTERCONNECT'], len(dly)))
    print('  zero (nothing to apply, connection checked): %d IOPATH, %d INTERCONNECT' % (zero['IOPATH'], zero['INTERCONNECT']))
    print('  IOPATH to an output nothing reads (no effect): %d' % na)
    print('  not applied: %d timing checks (%s): no setup / hold checks in this simulation'
          % (len(sdf['timingcheck']), ', '.join('%s %d' % kv for kv in Counter(x[2] for x in sdf['timingcheck']).items())))
    rest = n_io + n_ic - applied['IOPATH'] - applied['INTERCONNECT'] - zero['IOPATH'] - zero['INTERCONNECT'] - na
    print('  unexplained: %d entries; %d delay-element labels without an SDF entry; %d structural errors'
          % (rest, len(extra_labels), len(bad)))
    for x in (missing + ['label ' + str(k) for k in extra_labels] + bad)[:40]: print('    ' + x)
    print('  untimed by the SDF (pins with no INTERCONNECT): ' + '; '.join('%s %d' % kv for kv in sorted(untimed_in.items())))
    print('  untimed by the SDF (outputs with no IOPATH): ' + '; '.join('%s %d' % kv for kv in sorted(untimed_out.items())))
    ok = rest == 0 and not extra_labels and not bad and not missing
    print('SDF AUDIT %s' % ('PASS' if ok else 'FAIL'))
    return ok


def main():
    if sys.argv[1:2] == ['scale'] and len(sys.argv) == 5:
        scale(sys.argv[2], sys.argv[3], float(sys.argv[4])); return 0
    if sys.argv[1:2] == ['audit'] and len(sys.argv) == 6:
        return 0 if audit(*sys.argv[2:6]) else 1
    print(__doc__); return 2


if __name__ == '__main__':
    try:
        sys.exit(main())
    except SdfError as e:
        print('routed_sdf.py: %s' % e, file=sys.stderr); sys.exit(1)
