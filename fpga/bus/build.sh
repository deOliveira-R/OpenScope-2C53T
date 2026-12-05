#!/bin/sh
# Bus analyser core for the FNIRSI 2C53T: open flow (Yosys, nextpnr-himbaechel, Apicula) -> build/top.fs
#   sh build.sh            build (the test bench is bench/, see bench/README.md)
#   FAMILY=can sh build.sh the CAN core (rtl/can_pkg.sv) from the same sources -> build/can.fs (its files build/can_*)
#   sh build.sh pnr OUTDIR the place and route only, again, with nextpnr's delays (SDF) into OUTDIR (below)
# The build ends with the bench on the netlist it has just routed (bench/README.md "The routed netlist": the default
# cases in Verilator, about 2 minutes): a core whose netlist does not do what its sources do fails here, as the one
# with kline_wake's two drivers would have. ROUTED_BENCH=0 leaves it out and says so (for a seed search; not for a
# core that goes into the firmware).
# CAN core C2 (this flow, seeds 1..32, 2026-12-01; rtl/files_can.f): 17 of 32 seeds meet both clocks; the default 4
# has the largest clk margin (134.68 / 74.55 MHz: 7.7 %), then 8 (133.51 / 73.30: 6.8 %), 9 (132.98 / 79.16); seeds 6,
# 7, 24 and 28 do not place (84 % LUT4, 79 % DFF), the other misses reach 112.31-123.17 MHz. (C1: 19 of 32, seed 9 at
# 139.45 / 70.60.)
# Tools are taken from PATH unless YOSYS, NEXTPNR, GOWIN_PACK or IVERILOG say otherwise. FREQ = the target in MHz.
# SEED = nextpnr's placement seed. Measured (this flow over seeds 1..32, FIFO_BLOCKS=1, 2026-12-05): build B3 with the
# 5-baud address sampler in it (2012 LUT4 of 2304, 87 %) places on 5 seeds and passes on 3: the default 31 (133.44 /
# 74.15 MHz: 6.7 %), 8 (130.72 / 80.01) and 17 (130.14 / 78.17); 9 (124.77) and 32 (119.60) miss, the other 27 do not
# place. (Until then kline_wake's adr had two drivers and synthesis dropped the sampler: 1933 LUT4, 23 of 32 seeds,
# seed 26 at 136.48 / 80.29; B2, 1923 LUT4: 24 of 32, seed 29 at 141.42.) No room is left: one more addition needs
# something taken out. FIFO_BLOCKS=2 (the 2048-word FIFO) has not been built since. A build that misses 125 / 62.5 MHz fails.
# Synthesis: synth_gowin -nowidelut with its LUT mapping (abc9 -maxlut 4 -W 500); nextpnr with ff_sel.
# Tools: as ../core/README.md (nextpnr gw1n2-alusel 52c8e5fb, Apicula gw1n2-dff6 2bd7915, Yosys 0.71).
cd "$(dirname "$0")" || exit 1
mkdir -p build
# the family: the bus core (rtl/files.f) or the CAN core (rtl/files_can.f: its own top and command decoder), each with
# its files, its outputs, its seed and its parameters (FIFO_BLOCKS: the bus core's; the CAN core has one FIFO block)
case "${FAMILY:-bus}" in
  bus) N=top; J=build/top.json; P=build/pnr; L=build/; F=rtl/files.f; DSEED=31; PAR="chparam -set FIFO_BLOCKS ${FIFO_BLOCKS:-1} top;" ;;
  can) N=can; J=build/can.json; P=build/can_pnr; L=build/can_; F=rtl/files_can.f; DSEED=4; PAR= ;;
  *) echo "FAMILY is bus or can"; exit 1 ;;
esac
# nextpnr, one command line for the build below and for "sh build.sh pnr OUTDIR" (more arguments follow it)
place_route() {
  ${NEXTPNR:-nextpnr-himbaechel} --device GW1N-UV2QN48C7/I6 --vopt family=GW1N-2 --vopt cst=build/pins_open.cst --vopt ff_sel \
    --freq ${FREQ:-125} --seed ${SEED:-$DSEED} --sdc clocks.sdc --json $J "$@"
}
# sh build.sh pnr OUTDIR: the place and route again, from this build's $J and build/pins_open.cst as they are, into
# OUTDIR: <N>_pnr.json, <N>.sdf (nextpnr's delays: bench/run.py's timed run), <N>_pnr.log; nothing else is written
if [ "$1" = pnr ]; then
  [ -n "$2" ] && [ -f "$J" ] && [ -f build/pins_open.cst ] || { echo "usage: sh build.sh pnr OUTDIR, after a build"; exit 1; }
  mkdir -p "$2"
  place_route --write "$2/${N}_pnr.json" --sdf "$2/$N.sdf" > "$2/${N}_pnr.log" 2>&1 \
    || { echo "FAIL nextpnr"; grep -iE 'error' "$2/${N}_pnr.log" | head -5; exit 1; }
  exit 0
fi
# nextpnr's constraint reader wants one statement per line and no comments
python3 -c "import re; t=re.sub(r'//[^\n]*','',open('pins.cst').read()); print('\n'.join(x.strip()+';' for x in t.split(';') if x.strip()))" > build/pins_open.cst
SYN="synth_gowin -nowidelut -top top"
MAP_LUTS="sort; read_verilog -icells -lib -specify +/abc9_model.v; abc9 -maxlut 4 -W 500; clean"
${YOSYS:-yosys} -p "read_verilog -lib rtl/pllo_bb.v; read_verilog -sv $(tr "\n" " " < $F); $PAR $SYN -run begin:map_luts; $MAP_LUTS; $SYN -run map_cells: -json $J" > ${L}yosys.log 2>&1 \
  || { echo "FAIL yosys"; tail -5 ${L}yosys.log; exit 1; }
# a register written from two always blocks: Yosys only warns and builds something else than the simulation runs
if grep -q "multiple conflicting drivers" ${L}yosys.log; then echo "FAIL a signal with more than one driver:"; grep -A2 "multiple conflicting drivers" ${L}yosys.log; exit 1; fi
place_route --write $P.json > $P.log 2>&1 || { echo "FAIL nextpnr"; grep -iE 'error' $P.log | head -5; exit 1; }
# a constraint that names a net which no longer exists is silently dropped: refuse that
if grep -q "matched no objects" $P.log; then echo "FAIL clocks.sdc names a net that does not exist:"; grep "matched no objects" $P.log; exit 1; fi
${GOWIN_PACK:-gowin_pack} -d GW1N-2 --sspi_as_gpio --mspi_as_gpio --i2c_as_gpio -o build/$N.fs $P.json > ${L}pack.log 2>&1 \
  || { echo "FAIL pack"; tail -5 ${L}pack.log; exit 1; }
grep -E "Max frequency for clock" $P.log | tail -2
# both clocks must be met (nextpnr only warns)
python3 - $P.log <<'EOF' || { echo "FAIL timing"; exit 1; }
import re, sys
t = open(sys.argv[1]).read()
got = {c: float(f) for c, f in re.findall(r"Max frequency for clock +'([^']+)': ([0-9.]+) MHz", t)}
# the core clock 'clk' at 125 MHz; the SPI clock (its net's name moves with synthesis) at 62.5
ok = len(got) == 2 and got.get('clk', 0) >= 125.0 and all(v >= 62.5 for k, v in got.items() if k != 'clk')
sys.exit(0 if ok else 1)
EOF
# the bench on this build's routed netlist: the family's default cases (the bus core's for this FIFO_BLOCKS)
if [ "${ROUTED_BENCH:-1}" = 0 ]; then
  echo "routed bench LEFT OUT (ROUTED_BENCH=0): build/$N.fs is not checked against its sources"
else
  rm -rf ${L}routed_bench
  FAMILY=${FAMILY:-bus} FIFO_BLOCKS=${FIFO_BLOCKS:-1} NETLIST=routed SIM=verilator python3 bench/run.py ${L}routed_bench > ${L}routed_bench.log 2>&1
  if ! tail -1 ${L}routed_bench.log | grep -q "^BENCH PASS"; then
    echo "FAIL routed bench (${L}routed_bench.log):"; grep -E "FAIL|REFUSED|Error|error" ${L}routed_bench.log | head -10; tail -2 ${L}routed_bench.log; exit 1
  fi
  echo "routed bench: $(grep -c PASS ${L}routed_bench.log) checks pass on $P.json"
fi
shasum -a 256 build/$N.fs
echo "ok: build/$N.fs"
