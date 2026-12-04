# OpenScope capture core for the FNIRSI 2C53T

The FPGA design OpenScope loads into the scope's GW1N-UV2 (QN48). Written from scratch in SystemVerilog, it builds
with the open tools (Yosys, nextpnr-himbaechel, Apicula) and with the vendor's, and answers the SPI commands the
firmware already used, so one firmware image drives either design.

`firmware/src/drivers/fpga_bitstream_core.h` is core `D9` (this folder: D8 and peak-detect records, op 0B,
`CAP_PEAK`), built into the firmware with the header generated from its package; not yet run on the unit. The
firmware asks for peak records only through its acquisition mode (tb.acq) and takes every record's kind from its
header. Its D7 part was: on unit #2 the crossing lands at 1024 - P for P = 2..1023 on both converters and both edges.
A firmware for D8 runs on D9 unchanged (it never sends op 0B, and D9 behaves as D8 without it).
`firmware/src/drivers/fpga_core_regs.h` is generated from `rtl/core_pkg.sv` (opcodes, bit fields, reply byte
positions, record geometry, the timebase divider table); the firmware names every protocol number through it and
`make test-core-regs-header` fails when the two disagree.

## What the core does

- Clocks the two 8-bit converters at 125 MHz in antiphase (250 MS/s when the firmware merges them), or both at a
  real 50 MHz for the 50 MS/s timebase, and divides down to 500 S/s for the slow ones.
- Keeps writing both converters into one 1024-word ring. A trigger (level crossing on the chosen converter:
  either direction, rising only or falling only, with hysteresis) stops it once P samples have been stored from the
  crossing on, the crossing included: the record holds 1024 - P samples before the crossing and P from it. P, the
  trigger position, is set by op 0A (2..1023; a request outside is clamped to the nearer end, never wrapped) and is
  512 until then, which puts the crossing in the middle of the record as in every core before D7. Op E0 reads P back.
- Hands the record over on ops 04 and 05 with a header that says where the oldest sample is (the seam), so the
  firmware does not have to search for it. Re-arms by itself after the pair has been read.
- Holds a record without a trigger when asked (op 09), for Auto mode on a signal that never crosses the level:
  1024 successive samples of both converters, in order, marked "forced" in the header, held as soon as all 1024 are
  newer than the last restart (whatever P is). Before D6 the firmware
  read the memory while it was being written, which is neither.
- Keeps, for op 03, the minimum and maximum of every sample of each converter since the op 03 before (D8, `CAP_RPEAK`,
  bytes 5-8; `rtl/live_peak.sv` says which samples belong to which op 03). In roll mode the firmware reads op 03
  once per roll step; bytes 2 and 4 are one sample each, and anything faster than the step aliases. The extremes
  cover every sample in between, whatever the timebase and whether a record is held or being read.
- Peak-detect records (D9, op 0B bit 0, `CAP_PEAK`): every stored point is the minimum and the maximum of each
  converter over every converter sample since the point before (`rtl/peak.sv` says which samples exactly), stored as
  two words, {B min, A min} at an even address and then {B max, A max}: 512 points per record, so a glitch of one
  sample shows at any timebase. P counts points (at most 511, `TPOS_MAX_PEAK`); the crossing point's min word is at
  seam + 1024 - 2P, and the seam of a peak record is even. The trigger looks at every converter sample, so a glitch
  narrower than a point triggers too, in the point that holds it. Peak needs two memory writes per point: on the
  timebases with divider 1 and at 50 MS/s the bit has no effect. Byte 1 bit 6 of ops 04/05 (`SEAM_PEAK`) says
  which kind each record is; E0 byte 18 reads op 0B back.
- Pin 38 (PC0 on the MCU) pulses low when a held record starts going out.
- Captures nothing until the PLL has locked, and counts the times lock was lost.
- Says what it is: op E2 returns a magic, the protocol version, the build tag and capability bits.

The protocol is specified in the header of `rtl/cmd.sv`; its numbers are in `rtl/core_pkg.sv`.

## Structure

    clkgen ── clk (125 MHz) ──┬─ adc_front ── sample pair ─┬─ trigger ── fire ─┐
                              │                            ├─ live_peak (op 03's extremes) ─┐
                              ├─ timebase ── tick ─────────┼─ peak (the word to store) ──────┴─ capture ── we, wp ── memory
                              └─ cmd_sync ══ crossing ══ cmd ── spi_slave ── MCU          (read side: SCLK)

| File | Clock | Job |
|---|---|---|
| `rtl/core_pkg.sv` | - | Opcodes, reset values, record geometry, capture states, the register bundle, the timebase table. The protocol's numbers live here and nowhere else. |
| `rtl/clkgen.sv` | - | PLL: 25 MHz -> 125 MHz, and the reset that holds the capture until the PLL has locked. |
| `rtl/adc_front.sv` | clk | Converter clocks out, data in, the pair of samples that belongs together, the 50 MS/s phasing. |
| `rtl/timebase.sv` | clk | One tick per stored sample. |
| `rtl/trigger.sv` | clk | Level, direction, hysteresis -> "this point holds the crossing". |
| `rtl/capture.sv` | clk | The ring and its four states, in words; a peak record starts on an even address. |
| `rtl/live_peak.sv` | clk | The running min and max of each converter for op 03, and the definition of its interval. |
| `rtl/peak.sv` | clk | The word to store: the sample pair, or a point's min and max words (a second `live_peak`, taken at every tick). |
| `rtl/spi_slave.sv` | SCLK | Bits and bytes; knows no commands. |
| `rtl/cmd.sv` | SCLK | Registers, record read-out, reply bytes. |
| `rtl/cmd_sync.sv` | clk | Every signal that crosses between the two clocks, the PC0 pulse, the re-arm. |
| `rtl/top.sv` | - | Wiring and the record memory. |
| `rtl/pllo_bb.v` | - | Port and parameter declaration of the GW1N-2 `PLLO` cell, for a Yosys that does not know it yet. |
| `pins.cst`, `clocks.sdc` | - | Pins and pad settings; the clocks (125 MHz core, 62.5 MHz SPI, 25 MHz reference). |
| `sim/cells_sim.sv` | - | Our own simulation models of the four vendor cells used (PLL, DDR in, DDR out, RAM). |
| `tb/tb.sv` | - | Directed testbench: the firmware's frames at 60 MHz against a model of the two converters. |
| `tb/tb_peak.sv` | - | Peak-detect records: the frames against a converter model that numbers its samples, and a scoreboard on the memory's write port. |
| `tb/lockstep.sv` | - | This core and core D4 (`ref/capcore_d4.v`) on the same pins under random traffic, every output compared at every change. |
| `tb/cells_tb.sv` | - | Our cell models against the vendor's simulation library. |
| `tools/gen_c_header.py` | - | Makes the firmware's `fpga_core_regs.h` from the package. |
| `ref/capcore_d4.v` | - | Core D4, the one-file Verilog this core was restructured from. Kept as the reference for the lockstep. |

Names follow the firmware: converter A = op 04 = pins 39..46 (clock pin 47), converter B = op 05 = pins 18..27
(clock pin 17).

## Build and test

    sh build.sh             # -> build/top.fs
    sh build.sh sim         # both directed testbenches (Icarus Verilog only), tb.sv then tb_peak.sv
    sh build.sh peak        # tb_peak.sv only
    sh build.sh lockstep    # against core D4; SEEDS="1 2 3" FRAMES=400
    NETLIST=1 ARGS="+peak" SEEDS=1 FRAMES=120 sh build.sh lockstep   # the netlist too; +force / +peak traffic
    GOWIN_SIMLIB=<vendor>/simlib/gw1n/prim_sim.v sh build.sh cells     # our cell models against the vendor's
    GOWIN_SIMLIB=... sh build.sh sim                                   # the testbench on the vendor's models
    python3 tools/gen_c_header.py [--check] ../../firmware/src/drivers/fpga_core_regs.h

`YOSYS`, `NEXTPNR`, `GOWIN_PACK`, `IVERILOG` choose the tools (default: from `PATH`); `SEED` the placement seed.

GW1N-2 support for the PLL, the clock network and this package is not in the released tools yet. The builds below
(D9, this folder; D8, in the firmware; D7) were made with:

| Tool | Version |
|---|---|
| Yosys | 0.71 (stock release; `rtl/pllo_bb.v` supplies the PLL declaration) |
| nextpnr | `deOliveira-R/nextpnr`, branch `gw1n2-alusel`, commit `52c8e5fb` (`--vopt ff_sel`: a flip-flop may take its D over the slice's SEL wire; the flip-flop on an ALU's sum is placed beside that ALU) |
| Apicula | `deOliveira-R/apicula`, branch `gw1n2-dff6`, commit `2bd7915` (packs the SEL input, `REGn_SD`) |

With those and seed 5, `build/top.fs` (D9) has sha256 `bafdfff31e795f72053a89666fa7df5866ec6e8af1f9c80bf5b1d0234376ef60`
(597,948 bytes; 938 LUT4, 324 ALU, 556 DFF, 1 BSRAM; clk 151.1 MHz, SCLK 75.7 MHz after routing; over seeds 1-16 clk
129.0..153.9 MHz, SCLK 72.2..77.7 MHz, all above 125 / 62.5; seed 5 has the largest margin on the tighter clock, 20.9 %;
the path from the SCLK registers to the capture's loads, which a settings change has 16 ns for, is 5.8..7.2 ns, D8's
3.6 ns), with D7's synthesis settings. With seed 15, `build/top.fs` (D8, commit `751b3c5f`) has sha256 `b469200b9b56b7983767ab3033d98c3560782fe62c9037fe20e06d2a4d625af3`
(597,948 bytes; 797 LUT4, 284 ALU, 499 DFF, 1 BSRAM; clk 147.7 MHz, SCLK 73.8 MHz after routing; over seeds 1-16 clk
130.6..152.1 MHz, SCLK 70.4..76.6 MHz, all above 125 / 62.5), with D7's synthesis settings. The same tools rebuild D7
from its commit (`b511f20e`) bit for bit: with seed 15, D7's `build/top.fs` has sha256 `14e805b94a517c3d71cd656002b3ee6d6acae53e3b5ec577f5813bb96727cf98`
(597,948 bytes; 685 LUT4, 244 ALU, 418 DFF, 1 BSRAM; clk 156.7 MHz, SCLK 75.1 MHz after routing). D7's synthesis mapped
LUTs with `abc9 -maxlut 4 -W 1000 -dff` instead of `synth_gowin`'s `-maxlut 8 -W 500` (see `build.sh`: with LUTs of up to 8
inputs D7 took 1029 LUT4 and missed the clocks on 9 seeds of 16). nextpnr's result depends strongly on the seed (clk
131.9..158.8 MHz, SCLK 72.2..78.3 MHz over sixteen seeds for D7, all of them above 125 / 62.5), which is why it is pinned; a
build that misses 125 / 62.5 MHz fails. `build.sh` also refuses a clock constraint that matches no net (nextpnr only
warns). The D6 before it was seed 5 with `-maxlut 8`: sha256 `26d9c3001a4cea704ffcd90550826114ed43a3e38c8b0c0b2efdde8faa7970ee`
(693 LUT4; clk 153.6, SCLK 76.9 MHz; the vendor tool gives 135.1 and 75.1).

To put a build into the firmware:

    python3 scripts/fs2header.py --symbol fpga_bitstream_core --size-macro FPGA_BITSTREAM_CORE_SIZE \
        --name capcore_d9 --guard FPGA_BITSTREAM_CORE_H fpga/core/build/top.fs \
        firmware/src/drivers/fpga_bitstream_core.h

or, for development, store it in the unit's FPGA core store without reflashing and have it load at power-on:
`scripts/fpga_put.py build/top.fs --family capture --boot --name NAME` (`--load` also loads it now; `fpga cores boot N off`
goes back to the compiled-in design).

## SystemVerilog subset

What Yosys 0.71 (`read_verilog -sv`, no plugin), Icarus Verilog 13 and Gowin 1.9.12 all take:
- yes: `package` with `localparam`, `typedef enum`, `typedef struct packed`, functions; `logic`; `always_ff`,
  `always_comb`; typed parameters; scoped names (`core_pkg::X`);
- no: `import` (Yosys rejects it), `return` in functions (Yosys), `unique`/`priority` (Yosys acts on them,
  Icarus ignores them: simulation and hardware could differ), interfaces (Yosys);
- every file starts with `` `default_nettype none `` and ends with `` `default_nettype wire `` (the vendor's
  simulation library needs the default).

## Rules for any design on this board

- **`PCI_CLAMP=OFF` on every input.** The MCU reloads the FPGA by switching its supply off (PC6). With the clamp
  diodes on, the converters' outputs and the SPI lines keep the FPGA powered and it never restarts.
- MISO changes on the rising SCLK edge (SPI mode 3) and the reply's first byte is `80`.
- Bit 7 of byte 1 of every reply is 0: that bit leaves before the opcode has been taken in.
- Op 03 bytes 5-8 mean something only in a core whose identity has `CAP_RPEAK` (older cores send 00). Every op 03
  ends an interval, also one that reads only bytes 0-4.
- Ops `E0`..`EF` exist only in this core (`E0` status, `E1` bench tuning, `E2` identity). Do not send them to the
  factory design. Op `09` (hold a record without a trigger) is sent only to a core whose identity has `CAP_FORCE`,
  op `0A` (trigger position) only to one with `CAP_TPOS`, op `0B` (peak-detect records) only to one with `CAP_PEAK`.
  E0 bytes 16-17 (P) exist from D7 on; before, byte 15 repeated to the end of the frame. E0 byte 18 (reg 0B) exists
  from D9 on.
- A record says what it is: the firmware takes "peak" from byte 1 bit 6 of the record's header, never from what it
  wrote to op 0B (a timebase where peak does not fit gives normal records). A firmware that knows only D8 masks
  byte 1 with F4 and reads a peak record as "no seam": it never takes the pairs for samples (D9 keeps `PROTO_VER` 1).
- P is one register for both kinds of record (2..1023 as the core clamps it; E0 reads it back): a peak record uses
  min(P, 511) points. P = 600 is 511 points in peak mode and 600 samples again in normal mode.
- The firmware keeps P as the core clamps it (`TPOS_MIN`..`TPOS_MAX`): E0 reads back the clamped value, so a copy
  of an unclamped request would never match it.
- A change of behaviour gets a new `TAG`, a change a firmware could misread a new `PROTO_VER`.
- Every protocol number is named in `rtl/core_pkg.sv` and the source uses the names. Three reply bytes in `cmd.sv`
  are bit concatenations instead (state byte, first seam byte, edge read-back): built from the masks they
  synthesise to an equivalent but different netlist, which would change a verified bitstream for no gain.
  `tb/tb.sv` checks those bytes against the masks.

## Verification

- **D9 (peak-detect records), in simulation:** `tb/tb_peak.sv` (`sh build.sh peak`). A scoreboard on the memory's write
  port recomputes every point of a peak record from the samples the core takes (`va`/`vb` with `cha_q`/`chb_q`, which
  `tb/tb.sv` checks against the converter model) and the boundaries `rtl/peak.sv` gives, and compares each min and
  max word, its address (min words even, the max word next) and its cycle: 180,139 points, no mismatch. Records read
  over SPI: sawtooth records (one code per sample) at dividers 5, 100 and 2 (2 forced into the timebase: no timebase code
  has it; it is `PEAK_MIN_DIV`), every point (x, x + n - 1), or (00, FF) where the codes wrap, so no sample lost or
  counted twice at a boundary; forced records at dividers 2, 5 and 100 with 12 one-sample spikes per converter at
  known sample numbers and a 9-sample burst: each spike in exactly one point; at the slowest timebase (divider 250000)
  5 points on the scoreboard with spikes and a burst (a whole record there is 1 s of simulated time, about
  2 hours of simulation). Alignment: op 0B 01 from normal records at 48 offsets 0.85 ns apart over 40 ns (the 4096 prototype
  failed at 8-40 ns; 18 entries with the pointer odd, 31 even), 48 level writes, 48 re-arms while the capture writes
  (op 04, a level write, op 05 at swept offsets) and 48 op 09 in peak mode: every seam even, every sixth record read
  whole and checked; settings writes fell 18 times in the cycle of a min word, 14 in that of a max word, 127 between
  points, re-arms 10, 10 and 230; 250 peak records held, all at even addresses. Trigger: P = 2, 100, 256, 500, 511 on
  either converter, rising and falling only: the crossing point is NP - P from the seam, the first whose max reaches
  (min falls below) the level, and every point is the triangle's; requests 0, 1, 512, 600, FFFF keep 2, 2, 512, 600,
  1023 in the register (E0) and give 2, 2, 511, 511, 511 points; one-sample glitches up and down on either converter
  at each of the five places in a point: 20 of 20 trigger, each in the crossing point (also with either direction, edge
  mode 00, where the triangle's crossing point is found too); normal -> peak -> normal with P = 600
  (600 samples, 511 points, 600 samples; E0 reads 600 throughout); op 0B 01 at divider 1 and at 50 MS/s: normal records,
  header normal, E0 byte 18 reads 01; normal records at divider 5 trigger only on stored samples (5 of 5); from 50 MS/s
  to a peak timebase the first 2 or 3 points of the capture hold no sample and read FF, 00. E2 reads TAG D9, caps FF.
  Mutations, each caught (`+stop`, first failure): the pointer not aligned at a peak restart (scoreboard; without it,
  an odd seam), a sample dropped at each point boundary and min/max not reset at a tick (scoreboard; without it, the
  sawtooth check), the max word of a point cut by a restart still written (scoreboard; without it, an odd seam), a
  forced hold in the middle of a point (scoreboard: held at an odd address for one cycle, before the max word lands;
  the records read over SPI do not show it unless a frame starts in that cycle), the prototype's trigger rule (only
  the sample at the tick: a glitch between ticks does not trigger), and normal records gathering crossings between
  stored samples (the divider-5 glitch test; the lockstep caught it first in a draft).
  `tb/tb.sv` (D8's checks, normal records) passes unchanged. Against D4: `tb/lockstep_runs_d9.log`, seeds 1, 2, 3, 5
  on the source, no mismatch (op 0B left out of the traffic). The lockstep on the
  netlist of this build's mapping (Yosys's Gowin cell models) ran for seed 1 and for seed 4 with op 09 (50 forced records
  read): the netlist equals the source, 0 mismatches. With peak-detect traffic (`+peak`: 0B = 1 at dividers 5..25,
  P small, middle, large and above TPOS_MAX_PEAK, both edges, records and E0 read, then 0B = 0 and a normal record),
  seeds 1 and 2: 96 peak records and 20 normal records after the switch back, held by a trigger and read; the netlist
  equals the source, 0 mismatches (a netlist with one bit of A's max word flipped fails). Not run for D9: the
  testbenches on the vendor's cell models.
- **D8 (roll extremes), in simulation:** `tb/tb.sv` (end of file), black box from the pins. The interval: `rtl/live_peak.sv`
  (in core clock cycles: the k-th op 03 returns the samples of the cycles from the (k-1)-th op 03's arrival up to the
  cycle before its own). Measured on the converter model, a spike the converter took up to 24 ns (A) / 20 ns (B)
  before the SCLK edge completing the opcode is in that op 03, from 24 / 20 ns on in the next (125 MHz); at 50 MS/s
  40 / 29..31 ns. One spike swept in 0.33 ns steps over +-64 ns around that edge, frames back to back (62.5 MHz SCLK,
  no gap between bytes, chip select high 200 ns), 384 times at 125 MHz and 384 at 50 MS/s with the converter
  outputs showing a junk code while they change: each spike in exactly one op 03, on both converters. A ramp
  (00 to FF, one code per sample): 764 (125 MHz) and 958 (50 MS/s) boundaries where each interval starts one code
  above where the one before ended, intervals as wide as their time. 301 reads at random spacings (200 ns to 200 us,
  three 3 ms apart) with ops 04/05 (short and whole), E0, 0A, 09, 01 (50 MS/s among the timebases), 06, 07, 08
  between them, records held in some: 155 spikes per converter, 155 reported. Also: the first op 03 after power-up;
  an op 03 cut at 7 bits is none, one of only its opcode or of 5 bytes ends the interval; 3 ms of the triangle; an
  op 03 in reset reads FF/00 and no sample of the reset counts; "A now" / "B now" in the interval at 125 MHz; 40
  changes between 125 MHz and 50 MS/s with outputs in mid-change: none counted (M50_SWITCH_CYCLES). Also passes with
  TCO 2 and 4, and TA = TB = 2. Mutations, each caught: A or B ungated at 50 MS/s, the take's sample counted twice,
  lost, reset not emptying, an interval also ended by a settings write, a re-arm or op 09, extremes stopped while a
  record is held. Against D4: `tb/lockstep_runs_d8.log` (op 03 read to byte 4), seeds 1, 2, 3, 5 on the source; on the
  netlist of this build's mapping seed 1, and seed 4 with op 09 and op 03 read to byte 8: no mismatch.

- **D7 (trigger position), in simulation:** `tb/lockstep_runs_d7.log`. Against D4 on the source, seeds 1-3 (12 million
  comparisons), and on the Yosys netlist of this build's mapping (`-maxlut 4`, TAG D4, Yosys's Gowin cell models: the
  vendor's were not at hand), seed 1 and seed 4 with op 09 (47 forced records read): no mismatch, the netlist equal to
  the source. Op 0A is left out of that traffic (D4 does not know it), and E0 is read to byte 15 only (bytes 16-17 are
  new). Directed testbench, added for D7: P read back before any op 0A; P = 2, 100, 512, 1000, 1023 with the trigger on
  either converter, rising only and falling only (the crossing at seam + 1024 - P in the triggering converter's data);
  requests 0, 1, 1024, 1030, FFFF clamped to 2, 2, 1023, 1023, 1023 (read back and in the record); op 0A drops a held
  record, a frame cut after hh changes nothing; op 09 with P = 100; P kept over three re-arms and a level write; every
  record held by op 09 that was asked for early comes exactly 1024 samples after its restart (the same check passes on D6).
- **Against D4, in simulation:** `tb/lockstep_runs_d6.log` (D5: `tb/lockstep_runs_d5.log`): six seeds on the source (26 million comparisons)
  and three on the Yosys netlist (13 million), no mismatch. Three more netlist runs with op 09 in the traffic (141
  forced records read): the netlist equals the source; D4 does not know the op and is not compared there. D4 is brought to this core's state once, after the PLL has
  locked (this core starts later by design); the netlist equals the source with no alignment.
- **Directed testbench:** records, seam header against the data, trigger direction and hysteresis, 50 MS/s, a
  700-pair sweep of the hand-over race, identity, loss of lock, and op 09 (no trigger possible; right after a
  restart; while a triggered record is held; before a trigger that comes; not a restart). Passes on our cell
  models and on the vendor's.
- **Cell models:** DDR cells and RAM equal to the vendor's at every instant, with the same number of output
  changes; PLL equal in frequency and lock (phase not compared; CLEAR not exercised).
- **On the unit, D6:** untriggered Auto at four timebases: 48 of 48 forced records in time order and without a break at
  32 records/s (the read of the running memory it replaces: 0 of 48 in order, a break in 43); a trigger still wins
  (2 Hz triggers among forced records, none asked for while triggers come, none in Normal); one channel at
  250 MS/s without a trigger updates (it froze before). The D5 set repeated: trigger position and direction, seam
  header, slowest timebase, roll, stale-record and register-check tests, 250 MS/s image -51.6 / -49.1 dBc, 50 MS/s
  rate. Run from the slot and as the built-in copy. Cold boot: pending.
- **On the unit, D5:** the D4 regression set repeated on D5 (trigger position and direction on both channels, all
  timebases, seam header against the search, roll, 250 MS/s image at about -51 dBc), a 3-hour run with reloads, and
  a cold boot onto the built-in copy.
