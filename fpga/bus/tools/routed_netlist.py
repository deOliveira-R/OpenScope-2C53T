#!/usr/bin/env python3
"""The placed and routed netlist of a Bus core as Verilog, for the bench (bench/run.py NETLIST=routed).
  routed_netlist.py [--bus DIR] [--family can] --out OUTDIR
Reads DIR/build/<family's routed JSON> (nextpnr-himbaechel's --write) and DIR/build/<family's synthesis JSON>, writes
  OUTDIR/routed_top.v         module top: the RTL top's ports, every routed cell as an instance named as in the JSON
                              (escaped identifiers: an SDF from nextpnr --sdf addresses the instances by these names),
                              and the signals the bench reads inside the design (tb_bench.sv's dut.X) as wires
  OUTDIR/routed_yosys_cells.v the cells whose routed convention is Yosys's own (LUT1..4, DFF*, GSR), copied from
                              $(yosys-config --datdir)/gowin/cells_sim.v
  OUTDIR/routed_rtl_names.json the RTL elaborated (Yosys, no synthesis): the names of each signal, for the probes
The other cells' models are sim/cells_routed.sv (with ../core/sim/cells_sim.sv under CELL_PREFIX_OUR).
Refuses (exit 1) rather than guessing: a cell type without a model, a port or parameter its model lacks, an unconnected
input that is not one of the packer's known disconnections or that its cell's function depends on, a net with no driver
or two, a bench probe it cannot follow into the routed netlist, or witnesses of a probe that disagree."""
import argparse, json, os, re, subprocess, sys
from collections import defaultdict
import routed_sdf

HERE = os.path.dirname(os.path.abspath(__file__)); BUS = os.path.dirname(HERE)
MODELS = os.path.join(BUS, 'sim', 'cells_routed.sv')
TB = os.path.join(BUS, 'bench', 'tb_bench.sv')
# each family's files, as build.sh names them (J = the synthesis JSON, $P.json = the routed one, F = the source list).
# The CAN core only: the bus core's top has a parameter (FIFO_BLOCKS) its netlist has fixed, and is not checked here.
FAMILIES = {'can': ('build/can_pnr.json', 'build/can.json', 'rtl/files_can.f'),
            'bus': ('build/pnr.json', 'build/top.json', 'rtl/files.f')}
# nextpnr's constant nets (pack_luts.cc:27, replace_constants)
VCC_NET, GND_NET = '$PACKER_VCC', '$PACKER_GND'
LUT_INPUTS = ['I0', 'I1', 'I2', 'I3']
ALU_INPUTS = ['I0', 'I1', 'I2', 'I3', 'CIN']       # sim/cells_routed.sv ALU
ALU_OUTPUTS = ['SUM', 'COUT']
PLLO_DIV_SEL_BITS = 6                               # IDSEL0..5, FBDSEL0..5 (pack.cc:177, the loop over them)
TIMESCALE = '\x60timescale 1ns/1ps'                 # as tb_bench.sv and the cell models


class Refuse(Exception):
    pass


def die(msg):
    raise Refuse(msg)


# ---------------------------------------------------------------- the models
def verilog_modules(text):
    """name -> (module text, ports, parameters) for each module in a Verilog source"""
    mods = {}
    for m in re.finditer(r'^module\s+(\w+)\b(.*?)^endmodule', text, re.S | re.M):
        body = m.group(0)
        head = body[:body.index(';')]
        ports = set(re.findall(r'\b(?:input|output|inout)\s+(?:wire\s+|reg\s+)?(?:\[[^\]]*\]\s*)?(\w+)', body))
        for decl in re.findall(r'\b(?:input|output|inout)\b([^;()]*)[;)]', body):   # "input I0, I1, I2;"
            ports |= set(re.findall(r'\b([A-Za-z_]\w*)\b', re.sub(r'\[[^\]]*\]|\b(?:wire|reg)\b', '', decl)))
        params = set(re.findall(r'\bparameter\s+(?:\[[^\]]*\]\s*|integer\s+|real\s+)?(\w+)', body))
        mods[m.group(1)] = (body, ports, params)
    return mods


def alu_mode_luts(models):
    """ALU_MODE -> its 16 LUT bits, read from the ALU model's table (localparam [15:0] LUT_<mode> = 16'b...)"""
    body = models['ALU'][0]
    t = {m: int(b, 2) for m, b in re.findall(r"localparam \[15:0\] LUT_(\w+)\s*=\s*16'b([01]{16})", body)}
    if not t: die('sim/cells_routed.sv: no ALU mode table')
    return t


def alu_eval(lut, v):
    """doc/alu.md: P = LUT4(lut; I0..I3), G = LUT2(lut[3:0]; I0, I1), SUM = P ^ CIN, COUT = P ? CIN : G"""
    p = (lut >> (v['I3'] << 3 | v['I2'] << 2 | v['I1'] << 1 | v['I0'])) & 1
    g = (lut >> (v['I1'] << 1 | v['I0'])) & 1
    return {'SUM': p ^ v['CIN'], 'COUT': v['CIN'] if p else g}


# ---------------------------------------------------------------- JSON helpers
def param_value(v):
    """a Yosys / nextpnr JSON parameter as Verilog: bit strings are numbers, other strings strings (a string that
    looks like bits carries a trailing space, Yosys's write_json convention)"""
    if isinstance(v, int): return str(v)
    if re.fullmatch(r'[01]+', v): return "%d'b%s" % (len(v), v)
    if re.fullmatch(r'[01xz]+', v): die('parameter value with x or z bits: %r' % v)
    if v.endswith(' ') and re.fullmatch(r'[01xz]* ', v): v = v[:-1]
    return '"%s"' % v.replace('\\', '\\\\').replace('"', '\\"')


def esc(name):
    return '\\' + name + ' '


def int_param(c, k):
    v = c['parameters'][k]
    return v if isinstance(v, int) else int(v, 2)


def load(path):
    d = json.load(open(path))['modules']
    if 'top' not in d: die('%s: no module top' % path)
    return d['top']


def drivers(mod):
    """net bit -> (cell, port, index) of its driver; a top input port as ('', port, index)"""
    d = {}
    for pn, pv in mod['ports'].items():
        if pv['direction'] == 'input':
            for i, b in enumerate(pv['bits']): d[b] = ('', pn, i)
    for n, c in mod['cells'].items():
        for p, bits in c['connections'].items():
            if c.get('port_directions', {}).get(p) == 'output':
                for i, b in enumerate(bits):
                    if isinstance(b, int): d[b] = (n, p, i)
    return d


# ---------------------------------------------------------------- the netlist
class Netlist:
    def __init__(self, pnr, models, yosys_mods, mode_luts):
        self.p = pnr; self.cells = pnr['cells']; self.models = models; self.ymods = yosys_mods
        self.mode_luts = mode_luts
        self.extra = defaultdict(dict)       # cell -> port -> a wire made here (a restored internal connection)
        self.ties = defaultdict(dict)        # cell -> port -> constant (an input proven not to matter)
        self.notes = []
        self.vcc = self.single_net(VCC_NET); self.gnd = self.single_net(GND_NET)

    def single_net(self, name):
        v = self.p['netnames'].get(name)
        if not v or len(v['bits']) != 1: die('the routed netlist has no net %s' % name)
        return v['bits'][0]

    def model(self, typ):
        if typ in self.models: return 'sim/cells_routed.sv', self.models[typ]
        if typ in self.ymods: return 'yosys', self.ymods[typ]
        die('cell type %s: no model (neither sim/cells_routed.sv nor Yosys gowin/cells_sim.v)' % typ)

    def bel(self, name):
        b = self.cells[name]['attributes'].get('NEXTPNR_BEL')
        if not b or '/' not in b: die('%s: no NEXTPNR_BEL' % name)
        return b.split('/', 1)

    def conn(self, name, port):
        return self.cells[name]['connections'].get(port, [])

    # the packer's known disconnections -------------------------------------------------
    def restore_iologic(self, syn):
        """IDDRC.D and ODDRC.Q0 are wired to their pads inside the IO tile (pack_iologic.cc:143-146, 358-361), the IOB's
        side disconnected too; the IOB is the one at the same tile and letter: IOB<L> (z = IOBA_Z + i) with
        IOLOGIC<L>I / IOLOGIC<L>O (z = IOLOGICA_Z + i, +2 on the input side; gowin_arch_gen.py:1274, 1291-1295;
        pack_iologic.cc:35-61). Cross-checked against the synthesis netlist, where the wire still exists."""
        iobs = {}
        for n, c in self.cells.items():
            uses_iologic = 'IOLOGIC_IOB' in c['parameters'] and int_param(c, 'IOLOGIC_IOB') != 0
            if c['type'] in ('IBUF', 'OBUF') and uses_iologic:
                tile, b = self.bel(n)
                m = re.fullmatch(r'IOB([AB])', b)
                if not m: die('%s: IOLOGIC_IOB at bel %s' % (n, b))
                iobs[(tile, m.group(1), 'I' if c['type'] == 'IBUF' else 'O')] = n
        k = 0
        for n, c in sorted(self.cells.items()):
            if c['type'] not in ('IDDRC', 'ODDRC'): continue
            tile, b = self.bel(n)
            m = re.fullmatch(r'IOLOGIC([AB])([IO])', b)
            if not m: die('%s: placed at %s, not an IOLOGIC bel' % (n, b))
            side = m.group(2)
            iob = iobs.pop((tile, m.group(1), side), None)
            if not iob: die('%s at %s: no IOB with IOLOGIC_IOB at %s/IOB%s' % (n, b, tile, m.group(1)))
            if side == 'I':
                mine, theirs, ip, op = (n, 'D'), (iob, 'O'), (n, 'D'), (iob, 'O')
            else:
                mine, theirs, ip, op = (n, 'Q0'), (iob, 'I'), (iob, 'I'), (n, 'Q0')
            if self.conn(*mine) or self.conn(*theirs):
                die('%s.%s / %s.%s: expected both disconnected by the packer' % (mine + theirs))
            sc = syn['cells']                       # the synthesis netlist: the same two cells on one net
            if n not in sc or iob not in sc: die('%s or %s not in the synthesis netlist' % (n, iob))
            if sc[op[0]]['connections'][op[1]] != sc[ip[0]]['connections'][ip[1]]:
                die('synthesis netlist: %s.%s does not drive %s.%s' % (op + ip))
            w = 'iol_%d' % k; k += 1
            self.extra[n][mine[1]] = w; self.extra[iob][theirs[1]] = w
            self.notes.append('restored %s.%s -> %s.%s (one IOB, %s %s)' % (op + ip + (tile, b)))
        if iobs: die('IOBs marked IOLOGIC_IOB without an IOLOGIC cell: %s' % sorted(iobs.values()))

    def restore_pll_clkin(self, syn):
        """CLKIN of a PLL at its input pin's dedicated bel is disconnected, INSEL = CLKIN0 (pack.cc:184-201): its
        driver is the one CLKIN had at synthesis (the pin's IBUF)"""
        sdrv = drivers(syn)
        for n, c in self.cells.items():
            if c['type'] != 'PLLO' or self.conn(n, 'CLKIN'): continue
            if c['parameters'].get('INSEL') != 'CLKIN0': die('%s: CLKIN disconnected but INSEL is not CLKIN0' % n)
            sb = syn['cells'].get(n, {}).get('connections', {}).get('CLKIN')
            if not sb or not isinstance(sb[0], int) or sb[0] not in sdrv: die('%s: no CLKIN driver at synthesis' % n)
            dc, dp, di = sdrv[sb[0]]
            if dc not in self.cells or self.cells[dc]['type'] != 'IBUF' or dp != 'O':
                die('%s: CLKIN driven at synthesis by %s.%s, not an IBUF of the routed netlist' % (n, dc, dp))
            net = self.conn(dc, 'O')
            if len(net) != 1: die('%s.O is not connected in the routed netlist' % dc)
            self.extra[n]['CLKIN'] = net[0]
            self.notes.append('restored %s.O -> %s.CLKIN (INSEL CLKIN0)' % (dc, n))

    def check_unconnected(self):
        """every input left empty must be a known disconnection whose signal the cell does not use, or an input its
        cell's function does not depend on (proven from its truth table)"""
        unused = {('ODDRC', 'TX'): 'pack_iologic.cc:160-173 (tri-state unused)',
                  ('PLLO', 'CLKFB'): 'pack.cc:169-173 (internal feedback)'}
        for i in range(PLLO_DIV_SEL_BITS):
            unused[('PLLO', 'IDSEL%d' % i)] = unused[('PLLO', 'FBDSEL%d' % i)] = 'pack.cc:174-181 (static dividers)'
        for n, c in self.cells.items():
            t = c['type']; dirs = c['port_directions']
            empty = [p for p, b in c['connections'].items() if dirs.get(p) == 'input' and not b and p not in self.extra[n]]
            if t in ('LUT1', 'LUT2', 'LUT3', 'LUT4'):
                self.prove_lut(n, c, empty + [p for p in LUT_INPUTS[:int(t[3:])] if p not in c['connections']])
            elif t == 'ALU':
                self.prove_alu(n, c, empty)
            else:
                for p in empty:
                    if (t, p) not in unused: die('%s (%s): input %s unconnected, not a known disconnection' % (n, t, p))
                    self.ties[n][p] = "1'b0"

    def prove_lut(self, n, c, free):
        """a free input must not matter for any value of the others (a LUT's constant inputs are not used here)"""
        k = int(c['type'][3:]); init = int_param(c, 'INIT')
        if init >> (1 << k): die('%s: INIT %x has bits beyond its %d inputs' % (n, init, k))
        for p in free:
            bit = LUT_INPUTS.index(p)
            if any(((init >> i) & 1) != ((init >> (i ^ (1 << bit))) & 1) for i in range(1 << k)):
                die('%s: LUT input %s unconnected but INIT %x depends on it' % (n, p, init))
            self.ties[n][p] = "1'b0"

    def alu_lut(self, n, c):
        prm = c['parameters']
        if 'RAW_ALU_LUT' in prm: return int_param(c, 'RAW_ALU_LUT') & 0xffff   # gowin_pack.py:1602-1603: its last 16 bits
        mode = prm['ALU_MODE']
        mode = str(int(mode, 2)) if re.fullmatch(r'[01]+', mode) else mode.rstrip(' ')
        if mode not in self.mode_luts: die('%s: ALU_MODE %s has no LUT in the model' % (n, mode))
        return self.mode_luts[mode]

    def prove_alu(self, n, c, empty):
        lut = self.alu_lut(n, c)
        outs = [o for o in ALU_OUTPUTS if c['connections'].get(o)]
        free = [p for p in ALU_INPUTS if p in empty or p not in c['connections']]
        const = {p: {self.vcc: 1, self.gnd: 0}[c['connections'][p][0]] for p in ALU_INPUTS
                 if p not in free and c['connections'][p][0] in (self.vcc, self.gnd)}   # on a constant net: its value
        bound = [p for p in ALU_INPUTS if p not in free and p not in const]
        for bv in range(1 << len(bound)):
            seen = set()
            for fv in range(1 << len(free)):
                v = dict(const)
                v.update({p: (bv >> i) & 1 for i, p in enumerate(bound)})
                v.update({p: (fv >> i) & 1 for i, p in enumerate(free)})
                r = alu_eval(lut, v); seen.add(tuple(r[o] for o in outs))
            if len(seen) > 1:
                die('%s: ALU outputs %s depend on its unconnected inputs %s (LUT %04x)' % (n, outs, free, lut))
        for p in free: self.ties[n][p] = "1'b0"

    # ---------------------------------------------------------------------------------
    def check_cells(self):
        for n, c in self.cells.items():
            src, (body, ports, params) = self.model(c['type'])
            for p in list(c['connections']) + list(self.ties[n]):
                if p not in ports: die('%s (%s): port %s not in its model (%s)' % (n, c['type'], p, src))
            for k in c['parameters']:
                if k not in params: die('%s (%s): parameter %s not in its model (%s)' % (n, c['type'], k, src))

    def check_drivers(self):
        """every net a cell reads has exactly one driver (a cell output or an input port), but a BUFG's input
        (globals.cc:661-662: its net loses its driver to the routed net after the buffer)"""
        drv = defaultdict(list)
        for pn, pv in self.p['ports'].items():
            if pv['direction'] == 'input':
                for b in pv['bits']: drv[b].append('port ' + pn)
        for n, c in self.cells.items():
            for p, bits in c['connections'].items():
                if c['port_directions'].get(p) == 'output':
                    for b in bits: drv[b].append('%s.%s' % (n, p))
        for n, c in self.cells.items():
            for p, bits in c['connections'].items():
                if c['port_directions'].get(p) != 'input': continue
                for b in bits:
                    if not isinstance(b, int): continue
                    d = drv.get(b, [])
                    if len(d) > 1: die('net %s has %d drivers: %s' % (b, len(d), d[:4]))
                    if not d and not (c['type'] == 'BUFG' and p == 'I'):
                        die('%s.%s reads net %s, which nothing drives' % (n, p, b))
        for pn, pv in self.p['ports'].items():
            if pv['direction'] == 'output':
                for b in pv['bits']:
                    if isinstance(b, int) and len(drv.get(b, [])) != 1:
                        die('output %s: %d drivers' % (pn, len(drv.get(b, []))))


# ---------------------------------------------------------------- the bench's probes
def bench_probes(tb):
    """the names tb_bench.sv reads inside the design (dut.X)"""
    return sorted(set(re.findall(r'\bdut\.(\w+)', open(tb).read())))


def rtl_names(bus, files, yosys, out):
    """the RTL elaborated and flattened (no synthesis): each signal with every name it has (an alias of a port or a
    concatenation shares the bits), and the instantiated cells (they keep their names through synthesis)"""
    srcs = ' '.join(l.strip() for l in open(os.path.join(bus, files)) if l.strip())
    path = os.path.join(out, 'routed_rtl_names.json')
    script = ('read_verilog -lib rtl/pllo_bb.v; read_verilog -lib +/gowin/cells_sim.v; '
              'read_verilog -lib +/gowin/cells_xtra_gw1n.v; read_verilog -sv %s; hierarchy -top top; proc; flatten; '
              'opt_clean; select top; write_json -selected %s' % (srcs, path))
    r = subprocess.run([yosys, '-q', '-p', script], cwd=bus, capture_output=True, text=True)
    if r.returncode: die('yosys (RTL names): ' + r.stdout[-500:] + r.stderr[-500:])
    return load(path)


def resolve_probes(rtl, syn, net, probes):
    """each probe bit -> the routed net, through every witness: a name the RTL gives the same bit that the synthesis
    netlist still has, or a port of an instantiated cell (same name and type at synthesis) it reaches; from the
    witness's driver cell and port at synthesis to the same cell and port in the routed netlist (nextpnr keeps cell
    names). A name the routed netlist itself keeps is a witness too. All must agree; a bit without one is an error."""
    sdrv = drivers(syn); p = net.p
    alias = defaultdict(list)
    for n, v in rtl['netnames'].items():
        for i, b in enumerate(v['bits']):
            if isinstance(b, int): alias[b].append((n, i))
    cellw = defaultdict(list)
    for cn, c in rtl['cells'].items():
        if cn in syn['cells'] and syn['cells'][cn]['type'] == c['type']:
            for port, bits in c['connections'].items():
                for i, b in enumerate(bits):
                    if isinstance(b, int): cellw[b].append((cn, port, i))
    out = {}
    for pr in probes:
        v = rtl['netnames'].get(pr)
        if not v: die('probe dut.%s: no such signal in the RTL top' % pr)
        bits = []
        for i, b in enumerate(v['bits']):
            if not isinstance(b, int): die('probe %s[%d] is a constant in the RTL' % (pr, i))
            found = {}
            for n, k in alias[b]:                    # the names of the bit
                width = len(rtl['netnames'][n]['bits'])
                sv = syn['netnames'].get(n)
                if sv and len(sv['bits']) == width:
                    found['syn name %s[%d]' % (n, k)] = syn_to_pnr(sv['bits'][k], sdrv, net)
                pv = p['netnames'].get(n if width == 1 else '%s[%d]' % (n, k))   # nextpnr: one net per bit
                if pv and len(pv['bits']) == 1:
                    found['routed name %s[%d]' % (n, k)] = pv['bits'][0]
            for cn, port, k in cellw[b]:            # instantiated cells' ports, at synthesis and in the routed netlist
                sb = syn['cells'][cn]['connections'].get(port)
                if sb and k < len(sb):
                    found['syn cell %s.%s[%d]' % (cn, port, k)] = syn_to_pnr(sb[k], sdrv, net)
                pc = net.cells.get(cn)
                if pc and len(rtl['cells'][cn]['connections'][port]) == 1:
                    pb = net.extra[cn].get(port) or (pc['connections'].get(port) or [None])[0]
                    if isinstance(pb, int): found['routed cell %s.%s' % (cn, port)] = pb
            vals = set(found.values())
            if not found: die('probe dut.%s[%d]: no witness in the synthesis or routed netlist' % (pr, i))
            if len(vals) != 1: die('probe dut.%s[%d]: witnesses disagree: %s' % (pr, i, found))
            bits.append((vals.pop(), sorted(found)))
        out[pr] = bits
    return out


def syn_to_pnr(sb, sdrv, net):
    """a synthesis net bit -> the routed net bit, by its driver (cell and port) at synthesis"""
    if not isinstance(sb, int): die('a probe bit is the constant %r at synthesis: not a signal to follow' % sb)
    if sb not in sdrv: die('synthesis net %s has no driver' % sb)
    cell, port, i = sdrv[sb]
    if cell == '':
        pb = net.p['ports'].get(port, {}).get('bits', [])
        if i >= len(pb): die('port %s missing in the routed netlist' % port)
        return pb[i]
    if cell not in net.cells: die('cell %s (a driver at synthesis) not in the routed netlist' % cell)
    c = net.cells[cell]
    pport = routed_port(c, port, i)
    b = c['connections'].get(pport, [])
    if len(b) != 1 or not isinstance(b[0], int): die('%s.%s: not connected in the routed netlist' % (cell, pport))
    return b[0]


def routed_port(c, port, i):
    """a synthesis cell's single-bit port -> the routed cell's port of the same name. A bus port or a renamed one
    (IDDRC's Q0 -> Q8, SDPB's DO / DI: sim/cells_routed.sv) has no rule here yet: no probe needs one, so it is refused"""
    if i == 0 and port in c['connections']: return port
    die('%s port %s[%d]: no rule for it in the routed netlist' % (c['type'], port, i))


# ---------------------------------------------------------------- output
def emit(net, probes, pnr_path, timing=None):
    """the netlist; with timing (routed_sdf.plan) each delay as a ROUTED_DLY on its pin (sim/cells_timed.sv)"""
    p = net.p
    dl = []                                              # the delay elements and their wires
    def dly(a, y, pin_, v, part):
        f = dict(ic='', ic_ps=0, io='', io_ps=0, extra_ps=0)
        if part in ('all', 'ic'): f.update(ic=v['ic'], ic_ps=v['ic_ps'])
        if part in ('all', 'io'): f.update(io=v['io'], io_ps=v['io_ps'], extra_ps=v['extra_ps'])
        d = f['ic_ps'] + f['io_ps'] + f['extra_ps']
        dl.append('  ROUTED_DLY #(.D_PS(%d), .PIN("%s"), .IC("%s"), .IC_PS(%d), .IO("%s"), .IO_PS(%d), .EXTRA_PS(%d)) '
                  '%s (.A(%s), .Y(%s));' % (d, pin_, f['ic'], f['ic_ps'], f['io'], f['io_ps'], f['extra_ps'],
                                           esc('~dly%d/%s' % (len(dl), pin_)), a, y))
    def tw():
        dl.append(None); return 't%d' % len(dl)      # a fresh wire name (the None is dropped)
    def w(b):
        if isinstance(b, int): return 'n%d' % b
        if b in ('0', '1'): return "1'b" + b
        die('constant %r in a connection' % b)
    L = ['// Generated by tools/routed_netlist.py from %s: do not edit.' % pnr_path, TIMESCALE, 'module top (']
    pl = []
    for pn, pv in p['ports'].items():
        if pv.get('offset', 0) or pv.get('upto', 0): die('port %s: offset or upto' % pn)
        width = len(pv['bits'])
        pl.append('  %s %s%s' % (pv['direction'], '[%d:0] ' % (width - 1) if width > 1 else '', pn))
    L.append(',\n'.join(pl) + ');')
    used = set()
    for c in p['cells'].values():
        for bits in c['connections'].values(): used |= {b for b in bits if isinstance(b, int)}
    for pv in p['ports'].values(): used |= {b for b in pv['bits'] if isinstance(b, int)}
    for b in sorted(used): L.append('  wire n%d;' % b)
    for x in sorted({x for d in net.extra.values() for x in d.values() if isinstance(x, str)}): L.append('  wire %s;' % x)
    for pn, pv in p['ports'].items():
        for i, b in enumerate(pv['bits']):
            ref = pn if len(pv['bits']) == 1 else '%s[%d]' % (pn, i)
            L.append('  assign %s = %s;' % ((w(b), ref) if pv['direction'] == 'input' else (ref, w(b))))
    timed_wires = []; CL = []                            # the cells' lines, after the wires they use
    for n, c in p['cells'].items():
        prm = ', '.join('.%s(%s)' % (k, param_value(v)) for k, v in c['parameters'].items())
        base = {}
        for port, bits in c['connections'].items():
            if port in net.extra[n]:
                x = net.extra[n][port]; base[port] = x if isinstance(x, str) else w(x)
            elif port in net.ties[n]: base[port] = net.ties[n][port]
            elif not bits: base[port] = ''
            else:
                if len(bits) != 1: die('%s.%s: %d bits (the routed netlist has single-bit ports)' % (n, port, len(bits)))
                base[port] = w(bits[0])
        for port, x in net.ties[n].items():
            if port not in c['connections']: base[port] = x
        copies = [(n, None)]
        if timing and n in timing['split']: copies = [(n, 'SUM'), (n + '~COUT', 'COUT')]   # one ALU per output
        elif timing and c['type'] == 'ALU': copies = [(n, ([o for o in ('SUM', 'COUT') if c['connections'].get(o)] or [None])[0])]
        for name, only in copies:
            cn = []
            for port, x in base.items():
                d = c['port_directions'].get(port)
                if only and d == 'output' and port in ('SUM', 'COUT') and port != only: x = ''
                if timing and x and d == 'input' and not x.startswith("1'b"):
                    v = timing['in'].get((n, port, only if c['type'] == 'ALU' else None))
                    if v and v['d_ps']:
                        pin_ = '%s/%s' % (n, port)
                        if v['extra_ps']:                # an asynchronous clear: interconnect, then the rest
                            t1, t2 = tw(), tw(); timed_wires += [t1, t2]
                            dly(x, t1, pin_, v, 'ic'); dly(t1, t2, pin_, v, 'io')
                            clk = timing.setdefault('async', [])
                            clk.append((n, t1, t2)); x = t2
                        else:
                            t = tw(); timed_wires.append(t); dly(x, t, pin_, v, 'all'); x = t
                if timing and x and d == 'output':
                    v = timing['out'].get((n, port))
                    if v and v['d_ps']:
                        t = tw(); timed_wires.append(t); dly(t, x, '%s/%s' % (n, port), v, 'all'); x = t
                cn.append('.%s(%s)' % (port, x))
            CL.append('  %s %s%s (%s);' % (c['type'], '#(%s) ' % prm if prm else '', esc(name), ', '.join(cn)))
            if timing: timing.setdefault('pins', {})[name] = dict(re.findall(r'\.(\w+)\(([^()]*)\)', ', '.join(cn)))
    L += ['  wire %s;' % t for t in timed_wires] + CL
    if timing:
        L += [x for x in dl if x]
        for n, at_pin, seen in timing.get('async', []):
            L.append('  ROUTED_ASYNC_WIN #(.CELL("%s")) %s (.CLK(%s), .AT_PIN(%s), .SEEN(%s));'
                     % (n, esc('~win/' + n), timing['pins'][n]['CLK'], at_pin, seen))
    L.append('  // the signals tb_bench.sv reads inside the design (dut.X), followed into the routed netlist')
    for pr, bits in probes.items():
        width = len(bits)
        L.append('  wire %s%s = {%s};' % ('[%d:0] ' % (width - 1) if width > 1 else '', pr,
                                         ', '.join(w(b) for b, _ in reversed(bits))))
    L.append('endmodule')
    return '\n'.join(L) + '\n'


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--bus', default=BUS, help='the core directory: its rtl/ and build/ (default: this one)')
    ap.add_argument('--family', default='can', choices=sorted(FAMILIES))
    ap.add_argument('--out', required=True)
    ap.add_argument('--sdf', help="nextpnr's SDF for this netlist: its delays in the netlist (sim/cells_timed.sv)")
    ap.add_argument('--corner', default='max', choices=sorted(routed_sdf.CORNERS))
    a = ap.parse_args()
    bus = os.path.abspath(a.bus); out = os.path.abspath(a.out); os.makedirs(out, exist_ok=True)
    pnr_rel, syn_rel, files = FAMILIES[a.family]
    pnr_path = os.path.join(bus, pnr_rel)
    yosys = os.environ.get('YOSYS', 'yosys')
    datdir = subprocess.run([os.environ.get('YOSYS_CONFIG', yosys + '-config'), '--datdir'], capture_output=True,
                            text=True, check=True).stdout.strip()
    ycells = os.path.join(datdir, 'gowin', 'cells_sim.v')
    models = verilog_modules(open(MODELS).read()); ymods = verilog_modules(open(ycells).read())
    pnr = load(pnr_path); syn = load(os.path.join(bus, syn_rel))
    net = Netlist(pnr, models, {k: v for k, v in ymods.items() if k not in models}, alu_mode_luts(models))
    net.restore_iologic(syn); net.restore_pll_clkin(syn)
    net.check_unconnected(); net.check_cells(); net.check_drivers()
    rtl = rtl_names(bus, files, yosys, out)
    probes = resolve_probes(rtl, syn, net, bench_probes(TB))
    timing = None
    if a.sdf:
        try:
            timing = routed_sdf.plan(routed_sdf.read(a.sdf, a.corner), pnr['cells'],
                                     {(c, pt) for c, d in net.extra.items() for pt in d})
        except routed_sdf.SdfError as e:
            die(str(e))
    open(os.path.join(out, 'routed_top.v'), 'w').write(emit(net, probes, pnr_path, timing))
    count = defaultdict(int)
    for c in pnr['cells'].values(): count[c['type']] += 1
    ytypes = sorted(set(count) - set(models))
    open(os.path.join(out, 'routed_yosys_cells.v'), 'w').write(
        "// Copied by tools/routed_netlist.py from %s: the cells whose routed convention is Yosys's own.\n%s\n"
        % (ycells, TIMESCALE) + '\n'.join(ymods[t][0] for t in ytypes) + '\n')
    print('routed netlist %s: %d cells of %d types (%s)' % (pnr_path, len(pnr['cells']), len(count),
          ' '.join('%s %d' % kv for kv in sorted(count.items(), key=lambda kv: -kv[1]))))
    print('  models: sim/cells_routed.sv %s; Yosys gowin/cells_sim.v %s' % (' '.join(sorted(set(count) & set(models))),
                                                                          ' '.join(ytypes)))
    for x in net.notes: print('  ' + x)
    print('  %d unconnected inputs tied to 0 (each a known disconnection or proven not to matter)'
          % sum(len(v) for v in net.ties.values()))
    for pr, bits in probes.items():
        kinds = defaultdict(int)
        for _, ws in bits:
            for x in ws: kinds[' '.join(x.split(' ')[:2]) + ' ' + re.sub(r'\[\d+\]', '', x.split(' ')[2])] += 1
        print('  probe %-6s %2d bits; witnesses: %s' % (pr, len(bits), ', '.join('%s (%d)' % kv for kv in sorted(kinds.items()))))
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Refuse as e:
        print('routed_netlist.py: REFUSED: %s' % e, file=sys.stderr); sys.exit(1)
