#!/bin/sh
# Capture core for the FNIRSI 2C53T: open flow (Yosys, nextpnr-himbaechel, Apicula) -> build/top.fs
#   sh build.sh            build
#   sh build.sh sim        run the testbenches (Icarus Verilog): tb/tb.sv, then tb/tb_peak.sv (peak-detect records)
#   sh build.sh peak       run tb/tb_peak.sv only
#   sh build.sh cells      check our simulation models of the vendor cells against the vendor's library
#   sh build.sh lockstep   this core against core D4, pin for pin (a few minutes per seed); NETLIST=1 adds the
#                          netlist, ARGS="+force" / "+peak" adds op 09 / peak-detect traffic (see the lockstep branch)
# Tools are taken from PATH unless YOSYS, NEXTPNR, GOWIN_PACK or IVERILOG say otherwise. FREQ = the target in MHz.
# SEED = nextpnr's placement seed. The result varies a lot with it (core D9: clk 129.0..153.9 MHz over seeds 1..16, SCLK
# 72.2..77.7 MHz); the default has the largest margin on the tighter of the two. A build that misses 125 / 62.5 MHz fails.
cd "$(dirname "$0")" || exit 1
mkdir -p build
if [ "$1" = sim ] || [ "$1" = peak ]; then
  # our own cell models by default; GOWIN_SIMLIB=<vendor>/simlib/gw1n/prim_sim.v uses the vendor's instead.
  # Each testbench ends with a line saying "CHECKS PASSED" when all its checks passed.
  rc=0
  for t in $([ "$1" = sim ] && echo tb) tb_peak; do
    rm -f build/$t.vvp
    ${IVERILOG:-iverilog} -g2012 -s $t -o build/$t.vvp -c rtl/files.f tb/$t.sv "${GOWIN_SIMLIB:-sim/cells_sim.sv}" || exit 1
    vvp -n build/$t.vvp | tee build/$t.log
    grep -q "CHECKS PASSED" build/$t.log || rc=1
  done
  exit $rc
fi
if [ "$1" = cells ]; then
  # our cell models against the vendor's library
  test -f "$GOWIN_SIMLIB" || { echo "set GOWIN_SIMLIB to the vendor's simlib/gw1n/prim_sim.v"; exit 1; }
  rm -f build/cells.vvp
  ${IVERILOG:-iverilog} -g2012 -DCELL_PREFIX_OUR -s cells_tb -o build/cells.vvp tb/cells_tb.sv sim/cells_sim.sv "$GOWIN_SIMLIB" || exit 1
  exec vvp -n build/cells.vvp
fi
# synth_gowin, with its LUT mapping step (map_luts, as in Yosys 0.71) run with abc9's wire delay estimate at
# ABC9_WIRE_PS instead of synth_gowin's 500, with -dff (abc9 maps across flip-flops and merges those that always
# hold the same value: one on this core, in the trigger), and with LUTs of at most ABC9_MAXLUT inputs instead of 8
# (on this chip a LUT of 5..8 inputs is 2..16 LUT4 joined by the slices' wide multiplexers).
# Measured with nextpnr with ff_sel, seeds 1..16, both clocks met:
#   core D6:  -W 500: 12 of 16; -W 900, 1000, 1100: 15, 16, 15 of 16; -W 1000 -dff: 16 of 16, 693 LUT4 instead of 777;
#             -W 1000 -dff -maxlut 4: 13 of 16, 584 LUT4.
#   core D7 (trigger position):  -W 1000 -dff: 7 of 16, 1029 LUT4;  -W 1000 -dff -maxlut 4: 16 of 16, 685 LUT4.
#   core D8 (roll extremes), -maxlut 4:  -W 1000 -dff: 16 of 16, 797 LUT4 (clk 130.6..152.1, SCLK 70.4..76.6 MHz);
#             without -dff also 16 of 16, 821 LUT4 (clk 130.6..150.3, SCLK 72.4..80.3). A draft of D8 without the
#             converter clock's changeover time (adc_front.sv, M50_SWITCH_CYCLES) made only 13 of 16 with -dff
#             (16 without; -W 800..1200 and -maxlut 5 were no better): the margin is thin and moves with small changes.
#   core D9 (peak-detect records), -maxlut 4 -W 1000 -dff: 16 of 16, 938 LUT4 (clk 129.0..153.9, SCLK 72.2..77.7 MHz;
#             seed 5: 151.1 / 75.7). Drafts of D9 made 98..141 MHz on seeds 1..4 (most below 125) until three paths
#             were cut: the trigger's crossing for a peak point had the capture's state in front of it (held), the
#             points' extremes restarted from the restart's own logic (now the restart one cycle late, peak.sv "cut"),
#             and the forced hold waited on a 10-bit compare (now the borrow bit of capture.sv's new_n). A later draft
#             decided "this timebase has room for peak" from the divider on the core clock's side, behind the SCLK
#             registers: 15.3 ns from them to the capture's loads, of the 16 a settings change leaves; the bit is now
#             kept with the timebase (core_pkg tb_room), 5.8..7.2 ns (D8: 3.6).
# Holds for this RTL; recheck when it changes.
ABC9_WIRE_PS=1000
ABC9_MAXLUT=4
SYNTH="synth_gowin -top top"
MAP_LUTS="sort; read_verilog -icells -lib -specify +/abc9_model.v; abc9 -maxlut $ABC9_MAXLUT -W $ABC9_WIRE_PS -dff; clean"
if [ "$1" = lockstep ]; then
  # core D4 (ref/capcore_d4.v) and this core on the same pins under random traffic; SEEDS="1 2 3", FRAMES=400.
  # ARGS: plusargs for every seed: +force (op 09 in the traffic), +peak (peak-detect episodes: ops 0B, 0A; see
  # tb/lockstep.sv). Either leaves core D4, which knows neither op, out of the comparison: run them with NETLIST.
  # NETLIST=1: the netlist as a third copy (-DNETLIST), compared with the source: the synthesis above with TAG D4,
  # written to build/ls_syn.v (build/top.json and top.fs are not touched), simulated on Yosys's Gowin cell models
  # with ours (sim/cells_sim.sv) for IDDRC, ODDRC and GSR, which both define, and SDPB and PLLO, which Yosys's lack.
  # The netlist runs slowly: about 20 minutes for 400 frames.
  sed -e 's/^module top(/module top_d4(/' -e 's/always @\* case (tb)/always_comb case (tb)/' -e 's/always @\* case (ph)/always_comb case (ph)/' ref/capcore_d4.v > build/top_d4.v
  rm -f build/ls.vvp
  LOCKSTEP_TAG="8'hD4"   # the netlist's TAG: tb/lockstep.sv's new_c has TAG D4, so that E0 / E2 equal core D4's
  netdef=""; netsrc=""
  if [ -n "$NETLIST" ]; then
    ${YOSYS:-yosys} -p "read_verilog -lib rtl/pllo_bb.v; read_verilog -sv $(tr "\n" " " < rtl/files.f); chparam -set TAG $LOCKSTEP_TAG top; $SYNTH -run begin:map_luts; $MAP_LUTS; $SYNTH -run map_cells:; rename top top_syn; write_verilog -noattr build/ls_syn.v" > build/ls_syn.log 2>&1 \
      || { echo "FAIL yosys (lockstep netlist)"; tail -5 build/ls_syn.log; exit 1; }
    netdef="-DNETLIST"; netsrc="build/ls_syn.v"
    if [ -z "$GOWIN_SIMLIB" ]; then
      awk '/^module (IDDRC|ODDRC|GSR)[ (]/ {skip = 1} !skip {print} /^endmodule/ {skip = 0}' "$(${YOSYS:-yosys}-config --datdir)/gowin/cells_sim.v" > build/ls_cells_yosys.v
      netsrc="$netsrc build/ls_cells_yosys.v"
    fi
  fi
  ${IVERILOG:-iverilog} -g2012 $netdef -s lockstep -o build/ls.vvp -c rtl/files.f tb/lockstep.sv build/top_d4.v $netsrc "${GOWIN_SIMLIB:-sim/cells_sim.sv}" || exit 1
  rc=0
  for s in ${SEEDS:-1 2 3}; do vvp -n build/ls.vvp +seed=$s +frames=${FRAMES:-400} $ARGS | grep -E "lockstep seed|LOCKSTEP|MISMATCH|netlist against|^\("; done | tee build/lockstep.log
  grep -q "LOCKSTEP FAIL" build/lockstep.log && rc=1
  grep -q "LOCKSTEP PASS" build/lockstep.log || rc=1
  exit $rc
fi
# nextpnr's constraint reader wants one statement per line and no comments
python3 -c "import re; t=re.sub(r'//[^\n]*','',open('pins.cst').read()); print('\n'.join(x.strip()+';' for x in t.split(';') if x.strip()))" > build/pins_open.cst
${YOSYS:-yosys} -p "read_verilog -lib rtl/pllo_bb.v; read_verilog -sv $(tr "\n" " " < rtl/files.f); $SYNTH -run begin:map_luts; $MAP_LUTS; $SYNTH -run map_cells: -json build/top.json" > build/yosys.log 2>&1 \
  || { echo "FAIL yosys"; tail -5 build/yosys.log; exit 1; }
${NEXTPNR:-nextpnr-himbaechel} --device GW1N-UV2QN48C7/I6 --vopt family=GW1N-2 --vopt cst=build/pins_open.cst --vopt ff_sel \
  --freq ${FREQ:-125} --seed ${SEED:-5} --sdc clocks.sdc --json build/top.json --write build/pnr.json > build/pnr.log 2>&1 \
  || { echo "FAIL nextpnr"; grep -iE 'error' build/pnr.log | head -5; exit 1; }
# a constraint that names a net which no longer exists is silently dropped: refuse that
if grep -q "matched no objects" build/pnr.log; then echo "FAIL clocks.sdc names a net that does not exist:"; grep "matched no objects" build/pnr.log; exit 1; fi
${GOWIN_PACK:-gowin_pack} -d GW1N-2 --sspi_as_gpio --mspi_as_gpio --i2c_as_gpio -o build/top.fs build/pnr.json > build/pack.log 2>&1 \
  || { echo "FAIL pack"; tail -5 build/pack.log; exit 1; }
grep -E "Max frequency for clock" build/pnr.log | tail -2
echo "ok: build/top.fs"
