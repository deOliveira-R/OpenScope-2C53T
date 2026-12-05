#!/usr/bin/env python3
"""Bus core bench: generate the cases, run the RTL (Icarus, tb_bench.sv) and the firmware's C decoders (cbench.c) on
each, compare (compare.py).
  run.py OUTDIR [--slow] [CASE...]   all cases but the slow ones (gen.SLOW) by default; --slow adds them.
  The C decoders are this repository's (firmware/src/decode); JOBS=8; SIM=icarus (default) or verilator.
  FAMILY=can: the cases on the CAN core (rtl/files_can.f): by default the CAN ones (gen.CAN_CASES, the bus
  core's CAN, CAN match and CAN waveform cases, and the CAN core's own). A case of the CAN core's own (gen: family 'can')
  runs on it whatever FAMILY says.
  NETLIST=routed: the same cases on the family's placed and routed netlist (build/pnr.json, build/can_pnr.json; made
  Verilog by tools/routed_netlist.py, on sim/cells_routed.sv), no delays, instead of the RTL; the bus core's without
  the FIFO_BLOCKS=2 cases (the netlist is the built core, FIFO_BLOCKS=1). ROUTED_BUS=DIR takes the netlist,
  synthesis JSON and RTL from DIR (a copy with its own build/) instead of this directory. README.md "The routed netlist".
  SDF=max|typ|min (with NETLIST=routed, Icarus only): the routed netlist with nextpnr's delays at that corner. build.sh
  pnr runs nextpnr again into OUTDIR with --sdf; its JSON must be the netlist's byte for byte. SDF_SCALE=X: every
  delay times X (a copy of the SDF). tools/routed_sdf.py audits the delays in the netlist and stops the run if any
  entry is not carried. README.md "The timed run"."""
import filecmp, json, os, subprocess, sys, time
from concurrent.futures import ThreadPoolExecutor
import gen
from pkg import K

HERE = os.path.dirname(os.path.abspath(__file__)); BUS = os.path.dirname(HERE)
REPO = os.path.abspath(os.path.join(BUS, '..', '..'))                  # fpga/bus/bench -> the repository
DEC = os.path.join(REPO, 'firmware', 'src', 'decode')
CELLS = os.path.abspath(os.path.join(BUS, '..', 'core', 'sim', 'cells_sim.sv'))   # the cell models, shared with the capture core
ROUTED_CELLS = os.path.join(BUS, 'sim', 'cells_routed.sv')   # the routed netlist's cells (some wrap CELLS' as our_*)
ROUTED_GEN = os.path.join(BUS, 'tools', 'routed_netlist.py')
ROUTED_SDF = os.path.join(BUS, 'tools', 'routed_sdf.py')
TIMED_CELLS = os.path.join(BUS, 'sim', 'cells_timed.sv')     # the delay elements of the timed run

VVP_TIMEOUT_S = 30 * 60      # one simulation, wall clock: the slowest case (kline_fast_init_kwp, ~13 min) twice over;
                             # longer is a hang (an error, not a result)
VVP_ROUTED_TIMEOUT_S = 2 * 60 * 60  # the routed netlist, no delays: kline_5baud_2 (2.5 s of bus time) took about 40 min in
                                    # Verilator beside three other simulations (2026-12-05); the rest take seconds
VVP_TIMED_TIMEOUT_S = 4 * 60 * 60   # the timed run (SDF=...): can_500k_std took 562 s alone and 1,720 s beside 13 other
                                    # simulations on 10 cores (2026-12-04), the deep cases longer still

SIM = os.environ.get('SIM', 'icarus')   # icarus (vvp) or verilator (~45x faster; the 5-baud init needs it)
FAMILY = os.environ.get('FAMILY', 'bus')
FILES = {'bus': 'rtl/files.f', 'can': 'rtl/files_can.f'}   # each family's sources (its own top)
NETLIST = os.environ.get('NETLIST', 'rtl')    # rtl (the sources) or routed (the family's placed and routed netlist)
# the routed netlist is one built core: its FIFO_BLOCKS as build.sh was given it (the same variable, the same default)
# says which cases run; a netlist built otherwise fails every case's identity check
ROUTED_FIFO_BLOCKS = int(os.environ.get('FIFO_BLOCKS', '1'))
if NETLIST not in ('rtl', 'routed'): sys.exit('NETLIST is rtl or routed')
SDF = os.environ.get('SDF', '')               # the timed run's corner: max, typ or min (empty: no delays)
SDF_SCALE = float(os.environ.get('SDF_SCALE', '1'))
if 'SDF_SCALE' in os.environ and not SDF: sys.exit('SDF_SCALE needs SDF=max|typ|min: without it the run has no delays to scale')
if SDF and (NETLIST != 'routed' or SIM != 'icarus' or SDF not in ('max', 'typ', 'min')):
    sys.exit('SDF=max|typ|min needs NETLIST=routed and SIM=icarus (the delays are Icarus-only here)')

def family(meta): return meta.get('family') or FAMILY

def sh(cmd, **kw): return subprocess.run(cmd, shell=True, check=True, **kw)

def build(out, fifo_blocks, bus=BUS, fam='bus'):
    """the testbench for FIFO_BLOCKS = fifo_blocks and the family fam, in the simulator SIM, of the RTL in bus (rtl/, sim/)"""
    tag = f'{fifo_blocks}{fam}'
    # tb_bench: a top without the FIFO_BLOCKS parameter (the CAN core's; a routed netlist, which is one built core)
    dfn = ' -DTOP_FIXED' if fam == 'can' or NETLIST == 'routed' else ''
    if NETLIST == 'routed':                             # the design: the routed netlist, not the sources
        if fifo_blocks != ROUTED_FIFO_BLOCKS: sys.exit('NETLIST=routed: the built core has FIFO_BLOCKS=%d' % ROUTED_FIFO_BLOCKS)
        rb = os.path.abspath(os.environ.get('ROUTED_BUS', bus)); rd = f'{out}/routed{tag}'
        timed = ''
        if SDF:                                        # nextpnr again, with the delays, into the output directory
            sys.path.insert(0, os.path.dirname(ROUTED_GEN)); import routed_netlist
            pnr_rel = routed_netlist.FAMILIES[fam][0]; pd = f'{out}/pnr{tag}'
            sh(f'cd {rb} && FAMILY={fam} sh build.sh pnr {pd}')
            got = os.path.join(pd, os.path.basename(pnr_rel))
            if not filecmp.cmp(got, os.path.join(rb, pnr_rel), shallow=False):
                sys.exit(f'SDF: {got} is not {rb}/{pnr_rel}: the SDF belongs to another netlist')
            sdf = got.replace('_pnr.json', '.sdf'); used = f'{pd}/applied_x{SDF_SCALE:g}.sdf'
            sh(f'{sys.executable} {ROUTED_SDF} scale {sdf} {used} {SDF_SCALE!r}')
            timed = f' --sdf {used} --corner {SDF}'
        sh(f'{sys.executable} {ROUTED_GEN} --bus {rb} --family {fam} --out {rd}{timed} > {rd}.log 2>&1')
        print(open(f'{rd}.log').readline().strip(), flush=True)
        src = isrc = f'{HERE}/tb_bench.sv {rd}/routed_top.v {rd}/routed_yosys_cells.v {ROUTED_CELLS} {CELLS}'
        if SDF:                                        # the audit: every delay carried, or the run stops
            a = subprocess.run([sys.executable, ROUTED_SDF, 'audit', f'{rd}/routed_top.v', used, got, SDF],
                               capture_output=True, text=True)
            open(f'{rd}.audit', 'w').write(a.stdout + a.stderr); print(a.stdout + a.stderr, end='', flush=True)
            if a.returncode: sys.exit('SDF audit failed: ' + f'{rd}.audit')
            src = isrc = src + ' ' + TIMED_CELLS
        dfn += ' -DCELL_PREFIX_OUR'                     # CELLS' models as our_*: the routed cells wrap them
    else:
        src = f'-f {FILES[fam]} {HERE}/tb_bench.sv {CELLS}'
        isrc = f'-c {FILES[fam]} {HERE}/tb_bench.sv {CELLS}'
    if SIM == 'verilator':
        sh(f'cd {bus} && verilator --binary --timing -Wno-fatal -Wno-lint -Wno-style -GFIFO_BLOCKS={fifo_blocks} '
           f'--top-module tb_bench -Mdir {out}/vl{tag}{dfn} {src} > {out}/verilator{tag}.log 2>&1')
    else:
        sh(f'cd {bus} && iverilog -g2012{dfn} -s tb_bench -P tb_bench.FIFO_BLOCKS={fifo_blocks} '
           f'-o {out}/tb{tag}.vvp {isrc} > {out}/iverilog{tag}.log 2>&1')

def sim_cmd(out, fifo_blocks, fam='bus'):
    tag = f'{fifo_blocks}{fam}'
    return f'{out}/vl{tag}/Vtb_bench' if SIM == 'verilator' else f'vvp -n {out}/tb{tag}.vvp'

def main():
    out = os.path.abspath(sys.argv[1]); os.makedirs(out, exist_ok=True)
    args = sys.argv[2:]
    slow = '--slow' in args; args = [a for a in args if a != '--slow']
    pool = gen.CAN_CASES if FAMILY == 'can' else [n for n in gen.CASES if gen.make_family(n) != 'can']
    names = args or [n for n in pool if (slow or n not in gen.SLOW) and (SIM == 'verilator' or n not in gen.VERILATOR_ONLY)]
    made = []
    for n in names:
        c = gen.make(n); c.setdefault('family', FAMILY)
        if NETLIST == 'routed' and not args and c.get('fifo_blocks', 1) != ROUTED_FIFO_BLOCKS:
            print('%-28s left out: FIFO_BLOCKS=%d is not the routed core' % (n, c['fifo_blocks']), flush=True); continue
        gen.write_case(out, c); made.append(n)
    names = made
    rev = subprocess.run(['git', '-C', REPO, 'rev-parse', '--short', 'HEAD'], capture_output=True, text=True).stdout.strip()
    dirty = subprocess.run(['git', '-C', REPO, 'status', '--porcelain', '--', 'firmware/src/decode'], capture_output=True, text=True).stdout.strip()
    print('C decoders: firmware %s%s' % (rev, ' (firmware/src/decode modified)' if dirty else ''), flush=True)
    builds = sorted({(json.load(open(f'{out}/{n}.json')).get('fifo_blocks', 1), json.load(open(f'{out}/{n}.json'))['family'])
                     for n in names})                  # FIFO_BLOCKS 2: the 2048-word FIFO; the family
    for fb, fam in builds: build(out, fb, fam=fam)
    srcs = ' '.join(os.path.join(DEC, f) for f in ['decode_uart.c', 'decode_can.c', 'decode_i2c.c', 'decode_spi.c', 'decode_kline.c'])
    sh(f'cc -std=gnu11 -O1 -Wall -Wextra -I{DEC} {HERE}/cbench.c {srcs} -lm -o {out}/cbench')
    def one(n):
        meta = json.load(open(f'{out}/{n}.json'))
        for i, c in enumerate([] if meta.get('rtl_only') else meta['cdec']):   # rtl_only: the C decoders hold 64 frames
            args = {'uart': lambda c: f"uart {c['chan']} {c['baud']} {c['data_bits']} {c['parity']} {c['stop_bits']}",
                    'can': lambda c: f"can {c['chan']} {c['rate']} {c['polarity']}",
                    'i2c': lambda c: f"i2c {c['sda']} {c['scl']}",
                    'kline': lambda c: f"kline {c['chan']}",
                    'spi': lambda c: f"spi {c['mosi']} {c['clk']} {c['cpol']} {c['cpha']} {c['lsb']} {out}/{n}.cs"}[c['proto']](c)
            sh(f"{out}/cbench {out}/{n}.stim {meta['sample_hz']} {meta['c_threshold']} {args} > {out}/{n}.c{i}")
        extra = gen.tb_args(meta)
        tb = sim_cmd(out, meta.get('fifo_blocks', 1), meta['family'])
        t0 = time.time()
        tmo = VVP_TIMED_TIMEOUT_S if SDF else VVP_ROUTED_TIMEOUT_S if NETLIST == 'routed' else VVP_TIMEOUT_S
        if 'seeds' not in meta: sh(f'cd {out} && {tb} +stim={n}.stim +out={n}.rtl{extra} > {n}.vvp.log', timeout=tmo)
        for s in meta.get('seeds', []):                 # the reads' times and phases differ with the seed
            sh(f'cd {out} && {tb} +stim={n}.stim +out={n}.s{s}.rtl +seed={s}{extra} > {n}.s{s}.vvp.log', timeout=tmo)
        if SDF: print(f'{n}: simulated in {time.time() - t0:.0f} s (SDF={SDF} x{SDF_SCALE:g})', flush=True)
    with ThreadPoolExecutor(int(os.environ.get('JOBS', '8'))) as ex: list(ex.map(one, names))
    rc = subprocess.run([sys.executable, os.path.join(HERE, 'compare.py'), out] + names).returncode
    if SDF:                                            # a clock edge where the clear model is off (cells_timed.sv)
        win = [l for f in sorted(os.listdir(out)) if f.endswith('.vvp.log') for l in open(os.path.join(out, f))
               if l.startswith('TIMED ASYNC WINDOW')]
        print('timed run: %d clock edges inside a clear/preset window%s' % (len(win), ': FAIL' if win else ''))
        for l in win[:10]: print('  ' + l.strip())
        rc = rc or bool(win)
    return rc

if __name__ == '__main__':
    sys.exit(main())
