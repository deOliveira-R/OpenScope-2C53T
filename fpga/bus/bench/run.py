#!/usr/bin/env python3
"""Bus core bench: generate the cases, run the RTL (Icarus, tb_bench.sv) and the firmware's C decoders (cbench.c) on
each, compare (compare.py).
  run.py OUTDIR [--slow] [CASE...]   all cases but the slow ones (gen.SLOW) by default; --slow adds them.
  The C decoders are this repository's (firmware/src/decode); JOBS=8; SIM=icarus (default) or verilator"""
import json, os, subprocess, sys
from concurrent.futures import ThreadPoolExecutor
import gen

HERE = os.path.dirname(os.path.abspath(__file__)); BUS = os.path.dirname(HERE)
REPO = os.path.abspath(os.path.join(BUS, '..', '..'))                  # fpga/bus/bench -> the repository
DEC = os.path.join(REPO, 'firmware', 'src', 'decode')
CELLS = os.path.abspath(os.path.join(BUS, '..', 'core', 'sim', 'cells_sim.sv'))   # the cell models, shared with the capture core

VVP_TIMEOUT_S = 30 * 60      # one simulation, wall clock: the slowest case (kline_fast_init_kwp, ~13 min) twice over;
                             # longer is a hang (an error, not a result)

SIM = os.environ.get('SIM', 'icarus')   # icarus (vvp) or verilator (~45x faster; the 5-baud init needs it)

def sh(cmd, **kw): return subprocess.run(cmd, shell=True, check=True, **kw)

def build(out, fifo_blocks, bus=BUS):
    """the testbench for FIFO_BLOCKS = fifo_blocks, in the simulator SIM, of the RTL in bus (rtl/, sim/)"""
    src = f'-f rtl/files.f {HERE}/tb_bench.sv {CELLS}'
    if SIM == 'verilator':
        sh(f'cd {bus} && verilator --binary --timing -Wno-fatal -Wno-lint -Wno-style -GFIFO_BLOCKS={fifo_blocks} --top-module tb_bench '
           f'-Mdir {out}/vl{fifo_blocks} {src} > {out}/verilator{fifo_blocks}.log 2>&1')
    else:
        sh(f'cd {bus} && iverilog -g2012 -s tb_bench -P tb_bench.FIFO_BLOCKS={fifo_blocks} -o {out}/tb{fifo_blocks}.vvp -c rtl/files.f '
           f'{HERE}/tb_bench.sv {CELLS} > {out}/iverilog{fifo_blocks}.log 2>&1')

def sim_cmd(out, fifo_blocks):
    return f'{out}/vl{fifo_blocks}/Vtb_bench' if SIM == 'verilator' else f'vvp -n {out}/tb{fifo_blocks}.vvp'

def main():
    out = os.path.abspath(sys.argv[1]); os.makedirs(out, exist_ok=True)
    args = sys.argv[2:]
    slow = '--slow' in args; args = [a for a in args if a != '--slow']
    names = args or [n for n in gen.CASES if (slow or n not in gen.SLOW) and (SIM == 'verilator' or n not in gen.VERILATOR_ONLY)]
    for n in names: gen.write_case(out, gen.make(n))
    rev = subprocess.run(['git', '-C', REPO, 'rev-parse', '--short', 'HEAD'], capture_output=True, text=True).stdout.strip()
    dirty = subprocess.run(['git', '-C', REPO, 'status', '--porcelain', '--', 'firmware/src/decode'], capture_output=True, text=True).stdout.strip()
    print('C decoders: firmware %s%s' % (rev, ' (firmware/src/decode modified)' if dirty else ''), flush=True)
    blocks = [1] + ([2] if any(gen.make(n).get('fifo_blocks') == 2 for n in names) else [])   # 2: the 2048-word FIFO
    for fb in blocks: build(out, fb)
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
        tb = sim_cmd(out, meta.get('fifo_blocks', 1))
        if 'seeds' not in meta: sh(f'cd {out} && {tb} +stim={n}.stim +out={n}.rtl{extra} > {n}.vvp.log', timeout=VVP_TIMEOUT_S)
        for s in meta.get('seeds', []):                 # the reads' times and phases differ with the seed
            sh(f'cd {out} && {tb} +stim={n}.stim +out={n}.s{s}.rtl +seed={s}{extra} > {n}.s{s}.vvp.log', timeout=VVP_TIMEOUT_S)
    with ThreadPoolExecutor(int(os.environ.get('JOBS', '8'))) as ex: list(ex.map(one, names))
    return subprocess.run([sys.executable, os.path.join(HERE, 'compare.py'), out] + names).returncode

if __name__ == '__main__':
    sys.exit(main())
