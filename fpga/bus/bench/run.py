#!/usr/bin/env python3
"""Bus core bench: generate the cases, run the RTL (Icarus, tb_bench.sv) and the firmware's C decoders (cbench.c) on
each, compare (compare.py).
  run.py OUTDIR [--slow] [CASE...]   all cases but the slow ones (gen.SLOW) by default; --slow adds them.
  The C decoders are this repository's (firmware/src/decode); JOBS=8; SIM=icarus (default) or verilator.
  FAMILY=can: the cases on the CAN core (rtl/files_can.f): by default the CAN ones (gen.CAN_CASES, the bus
  core's CAN, CAN match and CAN waveform cases, and the CAN core's own). A case of the CAN core's own (gen: family 'can')
  runs on it whatever FAMILY says.
  NETLIST=routed: the same cases on the CAN core's placed and routed netlist (build/can_pnr.json, made Verilog by
  tools/routed_netlist.py, on sim/cells_routed.sv), no delays, instead of the RTL; ROUTED_BUS=DIR takes the netlist,
  synthesis JSON and RTL from DIR (a copy with its own build/) instead of this directory. README.md "The routed netlist"."""
import json, os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
import gen
from pkg import K

HERE = os.path.dirname(os.path.abspath(__file__)); BUS = os.path.dirname(HERE)
REPO = os.path.abspath(os.path.join(BUS, '..', '..'))                  # fpga/bus/bench -> the repository
DEC = os.path.join(REPO, 'firmware', 'src', 'decode')
CELLS = os.path.abspath(os.path.join(BUS, '..', 'core', 'sim', 'cells_sim.sv'))   # the cell models, shared with the capture core
ROUTED_CELLS = os.path.join(BUS, 'sim', 'cells_routed.sv')   # the routed netlist's cells (some wrap CELLS' as our_*)
ROUTED_GEN = os.path.join(BUS, 'tools', 'routed_netlist.py')

VVP_TIMEOUT_S = 30 * 60      # one simulation, wall clock: the slowest case (kline_fast_init_kwp, ~13 min) twice over;
                             # longer is a hang (an error, not a result)

SIM = os.environ.get('SIM', 'icarus')   # icarus (vvp) or verilator (~45x faster; the 5-baud init needs it)
FAMILY = os.environ.get('FAMILY', 'bus')
FILES = {'bus': 'rtl/files.f', 'can': 'rtl/files_can.f'}   # each family's sources (its own top)
NETLIST = os.environ.get('NETLIST', 'rtl')    # rtl (the sources) or routed (the CAN core's routed netlist)
if NETLIST not in ('rtl', 'routed'): sys.exit('NETLIST is rtl or routed')

def family(meta): return meta.get('family') or FAMILY

def sh(cmd, **kw): return subprocess.run(cmd, shell=True, check=True, **kw)

def build(out, fifo_blocks, bus=BUS, fam='bus'):
    """the testbench for FIFO_BLOCKS = fifo_blocks and the family fam, in the simulator SIM, of the RTL in bus (rtl/, sim/)"""
    tag = f'{fifo_blocks}{fam}'
    dfn = ' -DCAN_CORE' if fam == 'can' else ''          # tb_bench: the CAN core's top has no FIFO_BLOCKS
    if NETLIST == 'routed':                             # the design: the routed netlist, not the sources
        if fam != 'can': sys.exit('NETLIST=routed: the CAN core only (FAMILY=can), not a bus core case')
        rb = os.path.abspath(os.environ.get('ROUTED_BUS', bus)); rd = f'{out}/routed{tag}'
        sh(f'{sys.executable} {ROUTED_GEN} --bus {rb} --family {fam} --out {rd} > {rd}.log 2>&1')
        print(open(f'{rd}.log').readline().strip(), flush=True)
        src = isrc = f'{HERE}/tb_bench.sv {rd}/routed_top.v {rd}/routed_yosys_cells.v {ROUTED_CELLS} {CELLS}'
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
    for n in names:
        c = gen.make(n); c.setdefault('family', FAMILY); gen.write_case(out, c)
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
        if 'seeds' not in meta: sh(f'cd {out} && {tb} +stim={n}.stim +out={n}.rtl{extra} > {n}.vvp.log', timeout=VVP_TIMEOUT_S)
        for s in meta.get('seeds', []):                 # the reads' times and phases differ with the seed
            sh(f'cd {out} && {tb} +stim={n}.stim +out={n}.s{s}.rtl +seed={s}{extra} > {n}.s{s}.vvp.log', timeout=VVP_TIMEOUT_S)
    with ThreadPoolExecutor(int(os.environ.get('JOBS', '8'))) as ex: list(ex.map(one, names))
    return subprocess.run([sys.executable, os.path.join(HERE, 'compare.py'), out] + names).returncode

if __name__ == '__main__':
    sys.exit(main())
