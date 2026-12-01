#!/bin/sh
# Bus analyser core for the FNIRSI 2C53T: open flow (Yosys, nextpnr-himbaechel, Apicula) -> build/top.fs
#   sh build.sh            build (the test bench is bench/, see bench/README.md)
# Tools are taken from PATH unless YOSYS, NEXTPNR, GOWIN_PACK or IVERILOG say otherwise. FREQ = the target in MHz.
# SEED = nextpnr's placement seed. Measured (this flow over seeds 1..32, FIFO_BLOCKS=1, 2026-11-30): build B3 (a CAN
# record's last byte the error flag may hold: 1933 LUT4 of 2304) passes on 23 of 32; the default 26 has the largest
# margin (136.48 / 80.29 MHz: 9.2 %), the next 13 (133.58: 6.9 %); B2's seed 29 misses (116.80). B2 (1923 LUT4): 24 of
# 32, seed 29 at 141.42. The design is crowded at 83 % LUT, so the margin moves from seed to seed more than with the
# logic added. FIFO_BLOCKS=2 (the 2048-word FIFO): pick its own seed (README). A build that misses 125 / 62.5 MHz fails.
# Synthesis: synth_gowin -nowidelut with its LUT mapping (abc9 -maxlut 4 -W 500); nextpnr with ff_sel.
# Tools: as ../core/README.md (nextpnr gw1n2-alusel 52c8e5fb, Apicula gw1n2-dff6 2bd7915, Yosys 0.71).
cd "$(dirname "$0")" || exit 1
mkdir -p build
# nextpnr's constraint reader wants one statement per line and no comments
python3 -c "import re; t=re.sub(r'//[^\n]*','',open('pins.cst').read()); print('\n'.join(x.strip()+';' for x in t.split(';') if x.strip()))" > build/pins_open.cst
SYN="synth_gowin -nowidelut -top top"
MAP_LUTS="sort; read_verilog -icells -lib -specify +/abc9_model.v; abc9 -maxlut 4 -W 500; clean"
${YOSYS:-yosys} -p "read_verilog -lib rtl/pllo_bb.v; read_verilog -sv $(tr "\n" " " < rtl/files.f); chparam -set FIFO_BLOCKS ${FIFO_BLOCKS:-1} top; $SYN -run begin:map_luts; $MAP_LUTS; $SYN -run map_cells: -json build/top.json" > build/yosys.log 2>&1 \
  || { echo "FAIL yosys"; tail -5 build/yosys.log; exit 1; }
${NEXTPNR:-nextpnr-himbaechel} --device GW1N-UV2QN48C7/I6 --vopt family=GW1N-2 --vopt cst=build/pins_open.cst --vopt ff_sel \
  --freq ${FREQ:-125} --seed ${SEED:-26} --sdc clocks.sdc --json build/top.json --write build/pnr.json > build/pnr.log 2>&1 \
  || { echo "FAIL nextpnr"; grep -iE 'error' build/pnr.log | head -5; exit 1; }
# a constraint that names a net which no longer exists is silently dropped: refuse that
if grep -q "matched no objects" build/pnr.log; then echo "FAIL clocks.sdc names a net that does not exist:"; grep "matched no objects" build/pnr.log; exit 1; fi
${GOWIN_PACK:-gowin_pack} -d GW1N-2 --sspi_as_gpio --mspi_as_gpio --i2c_as_gpio -o build/top.fs build/pnr.json > build/pack.log 2>&1 \
  || { echo "FAIL pack"; tail -5 build/pack.log; exit 1; }
grep -E "Max frequency for clock" build/pnr.log | tail -2
# both clocks must be met (nextpnr only warns)
python3 - build/pnr.log <<'EOF' || { echo "FAIL timing"; exit 1; }
import re, sys
t = open(sys.argv[1]).read()
got = {c: float(f) for c, f in re.findall(r"Max frequency for clock +'([^']+)': ([0-9.]+) MHz", t)}
# the core clock 'clk' at 125 MHz; the SPI clock (its net's name moves with synthesis) at 62.5
ok = len(got) == 2 and got.get('clk', 0) >= 125.0 and all(v >= 62.5 for k, v in got.items() if k != 'clk')
sys.exit(0 if ok else 1)
EOF
shasum -a 256 build/top.fs
echo "ok: build/top.fs"
