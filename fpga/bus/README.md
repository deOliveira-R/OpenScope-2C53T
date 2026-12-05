# OpenScope bus analyser core for the FNIRSI 2C53T

A second FPGA design for the scope's GW1N-UV2 (QN48), loaded in place of the capture core (`../core`) when the
firmware enters a bus mode. It decodes serial buses from the two 8-bit converters in the FPGA and hands the
firmware records over SPI. Same pins, same PLL, same SPI framing as the capture core; written in SystemVerilog, built
with the open tools (Yosys, nextpnr-himbaechel, Apicula).

Status: tested in simulation against the firmware's C decoders (`bench/`) and checked on the unit by hand
(`tools/bus_unit.py`). In the firmware: the generated protocol header, the record parser (`src/dsp/bus_rec.c`, host-tested on
the bench's words), the register builder (`src/dsp/bus_cfg.c`, host-tested against the bench's case builders), the
levels of a line (`src/dsp/bus_level.c`), and the driver (`src/drivers/fpga_bus.c`): the bench shell's `bus` command
loads this core from the flash core store (the newest valid core of its family), measures a line's levels, configures a decoder, empties the FIFO every 1 ms and
keeps the records in a ring (`bus read`, `bus stat`). No instrument or screen yet.

## What the core does

- Converts each converter's 8-bit code to a logic level: a threshold with hysteresis and a glitch filter, optional
  inversion (`rtl/bus_front.sv`).
- Decoders, each turned on and off on its own (`REG_EN`), each waiting for its bus's own boundary when turned on
  while the bus runs (the contract is in `rtl/bus_pkg.sv`, `REG_EN`):
  - two UARTs (8 or 7 data bits, no/even/odd parity, framing errors, breaks; wait for an idle frame or start at the
    next falling edge);
  - the K-line wake-up patterns on UART A's converter (ISO 14230-2 fast init; ISO 9141-2 5-baud init with its
    address byte read; the bytes themselves are UART A's);
  - SPI (mode 0-3, MSB or LSB first; a frame ends on an SCK gap, the scope has no chip-select input);
  - I2C (START, repeated START, STOP, ACK/NACK, clock stretching);
  - CAN, listen only (standard and extended frames, RTR, stuff, CRC, form and ACK errors, resynchronisation).
- Matches CAN frames (`rtl/can_match.sv`): the identifier with IDE and RTR under a mask, up to 8 data bytes under a
  per-bit mask, and the error kinds (any, one of stuff/CRC/form/ACK, or none at all). A frame that matches carries
  `F_CAN_MATCH` and can trigger the waveform at its end, malformed frames included (a frame that broke counts with
  what it carried). The registers are a staging copy committed by the last write and taken at the next start of frame,
  so the match can change while the bus runs (stepping through identifiers) without a frame seeing half of it.
- Timestamps every record with the 125 MHz clock (32 bits) and writes it to a 1024-word FIFO (2048 with
  `FIFO_BLOCKS=2`). When the FIFO is full, records are dropped and counted; one `REC_LOST` record with the count
  goes out once it is half empty again.
- Keeps a 1024-sample waveform of both converters, triggered by decoder events (a CAN match among them) or held on
  request (ops 13, 14), with the trigger where `REG_WAVE_PRE` puts it. Op E0 gives the time of its newest sample, so every sample has a time and a record's fields
  can be placed on the trace.
- Says what it is: op E2 returns 'O' 'B', the protocol version, the build tag, capability bits and the FIFO depth.
- Since B2: a CAN record says how many of its data bytes came whole (`CAN_W2_NWHOLE`: fewer than the DLC's when the
  frame broke in its data), and the waveform keeps a chosen number of samples before its trigger (`REG_WAVE_PRE`:
  0..1020 in steps of 4, 512 at reset), both under `CAP_WAVE_PRE_NWHOLE`.
- Since B3, in the same record format (the capability bits are B2's): a CAN record says when its last whole data byte
  may hold error-flag bits (`CAN_W2_LAST_UNSURE`: a stuff error came fewer than `CAN_FLAG_REACH` (5) bits on the line
  after that byte's last bit, so the flag may have begun inside it; a B2 record leaves the bit 0). The record's end
  field, its DLC as received and its length are checked on the bench for every frame, broken ones included.

The protocol is specified in the header of `rtl/bus_cmd.sv`; every number is in `rtl/bus_pkg.sv`.

## Files

| File | Job |
|---|---|
| `rtl/bus_pkg.sv` | Opcodes, registers, record formats, timing windows, the decoders' contracts: every protocol number. |
| `rtl/clkgen.sv` | PLL: 25 MHz -> 125 MHz, and the reset that holds the core until the PLL has locked. |
| `rtl/adc_in.sv` | The two converters: their clocks out (125 MHz, in antiphase), their data in. |
| `rtl/bus_front.sv` | One converter's code -> logic level: threshold with hysteresis, glitch filter, inversion. |
| `rtl/ts_tick.sv` | A tick every 2^n clocks from the timestamp (sample tick, waveform tick). |
| `rtl/bus_regs.sv` | The registers (125 MHz side). |
| `rtl/uart_rx.sv` | UART receiver (two instances). |
| `rtl/kline_wake.sv` | K-line wake-up patterns and the 5-baud address byte. |
| `rtl/spi_dec.sv` | SPI decoder, one data line. |
| `rtl/i2c_dec.sv` | I2C decoder, listen only. |
| `rtl/can_rx.sv` | CAN 2.0 receiver, listen only; its record in a block RAM of its own. |
| `rtl/can_match.sv` | Which CAN frames match: identifier, data and error kinds; staging and commit. |
| `rtl/rec_wr.sv` | Writes the decoders' records into the FIFO; drops and counts them when it is full. |
| `rtl/wave_cap.sv` | The waveform ring and its trigger states. |
| `rtl/spi_slave.sv` | SPI slave, mode 3 (SCLK side). |
| `rtl/bus_cmd.sv` | The commands (SCLK side); the protocol's specification is its header. |
| `rtl/bus_sync.sv` | Everything that crosses between the SPI clock and the core clock. |
| `rtl/top.sv` | The bus core: pins, the decoders, the record writer, the memories. |
| `rtl/top_can.sv` | The CAN core (module `top`, read through `rtl/files_can.f`): the CAN decoder, the differential front end, the deep capture, the memories. |
| `rtl/can_cmd.sv` | The CAN core's commands: the bus core's ops and its own (15-18, E3, E2's family bytes). |
| `rtl/files.f`, `rtl/files_can.f` | Each family's sources. |
| `rtl/can_pkg.sv` | The CAN core's numbers: identity bytes, ops 15-18 and E3, its registers, the log's and the windows' formats. |
| `rtl/can_regs.sv` | The CAN core's registers (125 MHz side). |
| `rtl/lvl_log.sv` | The CAN core's level log: an entry per level change of two lines, to the clock. |
| `rtl/edge_win.sv` | The CAN core's edge windows: both converters at every clock around chosen edges of a frame. |
| `rtl/can_sync.sv` | The CAN core's crossings: op 18, op E3's state byte. |
| `pins.cst`, `clocks.sdc` | The capture core's, unchanged (every input with `PCI_CLAMP=OFF`). |
| `build.sh` | Synthesis, place and route, pack: `build/top.fs`; `FAMILY=can`: `build/can.fs`. |
| `bench/` | The test bench: the RTL and the firmware's C decoders against a truth (see `bench/README.md`). |
| `tools/gen_c_header.py` | `firmware/src/drivers/fpga_bus_regs.h` from `rtl/bus_pkg.sv` (`make test-bus-regs-header` fails when they disagree); `--pkg can`: `fpga_can_regs.h` from `rtl/can_pkg.sv`. |
| `bench/c_deep_fixture.py` | `firmware/tests/can_deep_fixture.h`: a CAN core capture's raw replies and its truth, for the firmware's deep readers. |
| `bench/c_fixture.py` | `firmware/tests/bus_rec_fixture.h`: FIFO words and their records from a bench run, for the firmware's record parser (`make test-bus-rec`). |
| `tools/io_same.py` | Compares the I/O of two placed designs: a design for this board must match the capture core's pins. |
| `tools/bus_unit.py` | The core on the unit through the shell's raw SPI commands: identity, a forced waveform, a UART test. |

The simulation models of the vendor cells are the capture core's (`../core/sim/cells_sim.sv`).

## Build

    sh build.sh                  # the bus core: build/top.fs
    FAMILY=can sh build.sh       # the CAN core: build/can.fs

Two families, each from its own file list so that neither netlist holds the other's logic: the bus core reads
`rtl/files.f` (its top `top.sv`, its commands `bus_cmd.sv`), the CAN core `rtl/files_can.f` (its top
`top_can.sv`, also module `top`, and its commands `can_cmd.sv`, plus the CAN-only modules); the rest is shared.
Yosys maps a design differently for any change in what it reads (an unused port in a shared module, an extra file in
the list, a widened shared module: each was measured), so the shared modules carry nothing of the CAN core but
rec_wr's `ram_idx` port (measured: the bus build stays bit-identical with it), and the bus build is B3's, below.

Tools as `../core/README.md` (nextpnr `deOliveira-R/nextpnr` `gw1n2-alusel` `52c8e5fb` with `--vopt ff_sel`, Apicula
`deOliveira-R/apicula` `gw1n2-dff6` `2bd7915`, Yosys 0.71). Build B3 (a CAN record's last byte the error flag may hold), with the 5-baud
address sampler in it (2026-12-05): seed 31 (build.sh's default), the largest margin over seeds 1..32: clk 133.44 MHz
against 125 (6.7 %), SCLK 74.15 against 62.5; 2012 LUT4 (87 %), 544 ALU, 1568 DFF, 3 of 4 block RAMs. `build/top.fs`
has sha256 `a1e8a1b0913df496a661e76ff56698e2b301236e4aa1ae391557d5741671fcb8`; a rebuild is bit-identical. Only 5 of
32 seeds place and 3 pass (31, then 8 at 130.72 and 17 at 130.14; 9 and 32 miss at 124.77 and 119.60): the device is
full. (B3 as first released, seed 26, sha256 `0f19cd771b55c4c3d23f4eb5ea6f0f5f8b5eff10f6bd51f03dda81d41d77ebb5`,
1933 LUT4, 23 of 32 seeds, 136.48 / 80.29: `kline_wake`'s `adr` was written from two always blocks, which simulates
as meant but makes two flip-flops on one net; Yosys warned and dropped the address sampler, so on the chip a 5-baud
init gave no address record, found with a 12 V K-line source on the unit. build.sh now refuses that warning. B2, a CAN record's whole data bytes and the waveform's trigger position: seed 29
at 141.42 / 81.05, 1923 LUT4, 514 ALU, 1518 DFF, 24 of 32 seeds, sha256
`f3b8bb588262726363a0d4af9759ae6c51256ff796614f17bd44e3c9257ab7e1`. B1, the CAN match: seed 16 at 138.79 / 83.22, 1878 LUT4, 498 ALU, 1490 DFF, 28 of 32 seeds, sha256
`7b464101dea2cc39b45a46282153495f785d920173ff6e57ba4a1b30124f681f`.) The
build fails if either clock is missed. FIFO_BLOCKS=2 (measured before B3, not again since): 10 of seeds 1..16 pass, the best seed 7 (132.01 MHz). (B0,
before the match: 1606 LUT4, 31 of 32 seeds, seed 29 at 144.36 MHz.)

## The CAN core (build.sh FAMILY=can, rtl/files_can.f)

The bus core's modules with the CAN decoder alone, under its own top and commands (`FAMILY=can sh build.sh` ->
`build/can.fs`), for CAN probes: a
superset of the bus core for CAN (records, match, plain waveform, ops 10-14, E0, E2 bytes 0..8 unchanged; a firmware
that only knows the bus core runs it as a bus core with CAN), plus a deep capture of one frame, a differential front
end, addressed reads and its identity. The contract is `rtl/can_pkg.sv` (generated for the firmware:
`firmware/src/drivers/fpga_can_regs.h`, `gen_c_header.py --pkg can`). Every new part is off at reset.

- **The capture.** One trigger and one re-arm for three parts of the same frame: the plain waveform (1024 pairs as
  before, the trigger at `REG_WAVE_PRE`), the level log and the edge windows. The trigger is the waveform's
  (`REG_WAVE_TRIG`, e.g. `WTRIG_CAN_MATCH`), taken when the waveform takes it; op 14 holds all three. All three
  restart together (the waveform's settings, `REG_LOG_*`/`REG_WIN_*`, EN_WAVE on, op 13 of a held waveform, op 18).
- **Level log** (4th block RAM, 1024 entries): `{line A, line B, DT}` per level change of either front end's level
  (line A may be the CAN decoder's level, single-ended or differential: `LOG_A_IS_CAN`), DT the clocks since the
  entry before (14 bits; a saturation entry each 16383 clocks of quiet, so times chain exactly); entry 0 at a restart
  with DT 0. Kept `4 n` entries after the trigger (`REG_LOG_POST`, 32 at reset), or fewer if the bus goes quiet
  (a saturation entry ends it: at most 131 us after the trigger). E3 gives the newest entry's time and the write
  pointer. An entry's time is `LOG_LAG_CLKS` (7) after the clock that sampled the new level's first code (+ the
  glitch filter's count; +1 for the decoder's level, +1 more differential). A worst-case extended 8-byte frame is
  ~320 entries for both lines: 3 such frames in the ring.
- **Edge windows** (the CAN record's former block): 16 slots of 64 words, each 61 sample pairs at 125 MS/s (488 ns)
  + 3 info words (the edge's time, 32 bits; its number in the frame and the ring's seam). Each frame starts at slot 0
  (filling between frames, so the SOF edge has its samples before it); edges are numbered from the frame's SOF edge;
  an edge numbered `REG_WIN_FIRST` or more ends a window `REG_WIN_POST` samples later (40 at reset: ~12 samples
  before the analog edge, ~48 after). The first 16 are kept, or with `WIN_WRAP` the newest (the last edges before
  an error). E3's window byte says which slots hold the held frame's windows. Chosen 16 x 61 (the study's): at 500
  kbit/s a bit is 250 clocks, a dominant edge with its ringing fits in 488 ns, and 16 cover SOF, the ACK slot and a
  dozen more; 8 x 125 (slower bus, the recessive release) or 32 x 29 is a rebuild (`WIN_SW`): the size was a
  register first, cut for area (below). The size is a design study's (16 x 61) for the same reasons.
- **Differential front end** (`REG_DIFF_CFG`, `REG_DTH_HI/LO`): the CAN decoder takes `DCODE = 128 + (A - B) / 2`
  through a threshold front end of its own (hysteresis, glitch filter); `DIFF_H_ON_B` says which converter has
  CAN-H. A common-mode shift leaves DCODE where it was: the measured step of ~11 codes after the ACK slot (CAN-H alone
  reads a dominant EOF: form errors, bench `deep_h_only_cm`) and a node unpowered (both recessive levels 185 -> 161,
  dominants unchanged: CAN-L alone reads dominant for good) decode clean (`deep_diff_cm`, `deep_diff_low_rec`). The
  converters sample half a clock apart; a common-mode step one sees a sample before the other is a one-clock spike of
  DCODE, which the glitch filter (2 in the bench) takes out.
- **Reads and status.** Ops 15/16/17 read the log, the windows, the plain waveform from an address (`15 ah al xx`,
  words from byte 4, wrapping), in chunks of any size; no read re-arms (op 17's bytes 1-2 are op 13's seam bytes);
  op 18 re-arms. E3: a state byte (snapshot: waveform held/forced, log state, windows held, log wrapped), the log's
  write pointer and newest time, the windows' slot byte; the bytes after the state hold still from the moment their
  part holds (the state byte says so; E0's waveform time likewise in this core).
- **Identity.** E2 bytes 0..8 as the bus core (tag `0xC2`, CAPS = CAN | WAVE | CAN_MATCH | WAVE_PRE_NWHOLE: no UART,
  K-line, SPI, I2C), then the family (`0x01`), its capability bits (`CAP2_DEEP | CAP2_DIFF`) and their check
  (`FAMILY ^ CAPS2 ^ 0xA5`). Every bus core answers zeros there, which fail the check: no extension = the bus core.
- **Area and timing.** A sketch of the log, the windows and the record in registers on build B1 measured 1793 LUT4;
  the first full design here (variable window size, field mask, frame tags, a cleared valid bit, every E3 value
  snapshotted) was 2326 LUT4 and 1988 DFF and did not place. Measured cut by cut (Yosys counts): the window machinery to slot-pointer
  validity, fixed geometry, one-hot states with counts that reload outside their state (the windows' paths were the
  failing ones), the record read through a mux on rec_wr's registered index, E3 and E0's time without snapshots, the
  difference in offset binary (no saturation, the CAN-H side by inversion), a between-frames flag of its own (from
  can_rx's SOF and frame-end events), a registered restart decode and the register write's strobe a clock late (on
  failing paths; a register copy of the whole write, 15 DFF, cost more seeds than it saved: DFF placement is the
  limit). Build C2 (below): 1945 LUT4 (84 %), 556 ALU, 1608 DFF (79 %), 4 of 4 block RAMs; 17 of seeds 1..32 meet
  both clocks (6, 7, 24, 28 do not place; the other misses reach 112.31-123.17 MHz); default seed 4: clk 134.68 MHz
  (7.7 %), SCLK 74.55 MHz (19 %); then 8 (133.51: 6.8 %), 9 (132.98), 30 (132.73); `build/can.fs` sha256
  `baf95a37d7e5c2ad87a0c85441a7b941fda63d7e1dfe97d0d25da523fb6eb62d`, a rebuild is bit-identical. (C1: 1958 LUT4,
  19 of 32 seeds, seed 9 at 139.45 / 70.60, sha256 `9a2a1e7ae17abca8c95183eb362211e91dd0dd6bdf2549f9b224ec3c6f9f23a4`.)
  The failing seeds miss in logic the bus core has too (can_rx, can_match's commit,
  wave_cap) and in the log's time enable. The parts' costs in context, measured midway
  (Yosys LUT4, before the last cuts): the windows 255, the log ~60, E3 60, the record in registers 76 (and 112 DFF),
  the differential 39, the addressed reads 19.
- **Bench** (`bench/gen_can.py`, `bench/compare_can.py`, `FAMILY=can python3 run.py OUT`): the bus core's 43 CAN,
  CAN match and CAN waveform cases on the CAN core, and its own 17 (see `bench/README.md`); 32 mutations of its own.
  `bench/c_deep_fixture.py` makes `firmware/tests/can_deep_fixture.h` from case deep_fixture_diff: the raw replies
  of E2, E3, ops 17, 15 and 16 for one differential capture, with the bench's truth (the frame's edges, the windows'
  edges, the log's entries) to test the firmware's readers against.
- **No edges for a long time.** The core has no counter of its own: the log shows it (saturation entries: one per
  131 us of a quiet line, the levels in them say which level the line sits at), and the records stop (E0's FIFO
  count). A line stuck dominant reads as entries with that level and no change.

- **Build C2** (tag `0xC2`; C1 is the first release). From a review's hand traces, each made a bench case that failed
  on C1 first: (1) a restart dropped a level change that came on its own clock (`deep_log_restart_chg`), and with
  it the change a REG_LOG_CFG write makes of a line (`deep_log_mask_write`: a line turned on that sits high read 0
  until the next entry of either line); now that change is entry 1 at DT 1 (entry 0 has the lines as logged before the write).
  (2) A restart parked the windows but kept their slot and FULL until PARK ended between frames, so a hold before that
  (a restart within `DEEP_PARK_CLKS` of a trigger at a frame's end, `deep_win_restart_end`; op 18 then op 14
  inside one frame, `deep_win_restart_force`) reported the previous capture's windows as this one's; now a restart
  clears them: such a capture has none (slot 0, not FULL). (3) The log ran on with EN_WAVE off (entries written, a
  trigger held it: `deep_log_wave_off`); now it is off (LS_OFF, a held log too) until EN_WAVE turns on again, which restarts it, as
  `can_pkg` says. Also: `top_can.sv` lost its FIFO_BLOCKS parameter and second FIFO block (the windows have the
  fourth block RAM: it could not place), build.sh sets FIFO_BLOCKS for the bus core only, `can_pkg`'s unused
  FAM_BUS/FAM_CAN are gone, E0's unused snapshot of the waveform time is left unconnected here; the bus core's
  `build/top.fs` is unchanged (`0f19cd77...`).

### What the firmware driver does

- After a load: E2; a CAN core is `ID_I_XCHECK == FAMILY ^ CAPS2 ^ ID_XCHECK_SEED` with `FAMILY == ID_FAM_CAN`;
  pick by CAP2 bits, never by tag. Without the extension it is a bus core (as today).
- Setup: as the bus core's CAN (records, match, waveform with `REG_WAVE_TRIG`, `REG_WAVE_SH`, `REG_WAVE_PRE`),
  then `REG_LOG_CFG` (lines on; `LOG_A_IS_CAN` to log the decoder's level), `REG_LOG_POST`, `REG_WIN_CFG`
  (`WIN_ON`, `WIN_WRAP`), `REG_WIN_POST`, `REG_WIN_FIRST`; for both probes on CAN: `REG_DTH_HI/LO` from the
  measured levels (DCODE = 128 + (H - L) / 2 at dominant and at recessive, thresholds between, with hysteresis),
  `REG_DIFF_CFG` = DIFF_ON (| DIFF_H_ON_B) | glitch << 4. Then REG_EN with EN_CAN | EN_WAVE.
- Each service turn: the FIFO poll first (as now), then E3: when the waveform, the log (LS_HELD) and the windows hold,
  read in chunks of ~1 KB across turns: the log (entries 0..WP-1, or all from WP when wrapped), the windows (the
  slots E3's window byte names), the plain waveform (op 17 from its seam); never op 13 (it re-arms). Then op 18.
- Times: the log's entries back from E3's LOG_T by their DTs; a window's samples from its edge time (`can_pkg`:
  sample k at THI:TLO - (61 - 1 - post) + k, codes from 2 clocks before, as the waveform's); records and waveform as
  today. The two converters sample 4 ns apart, B after A at the same index (measured on unit #2: CH1 alone routed to
  both converters, B's crossings 0.47 / 0.55 samples before A's); the firmware moves B's times onto A's clock
  (firmware/src/dsp/can_edge.h CAN_EDGE_B_LAG_Q), so the CAN-H/CAN-L skew does not carry it.

## On the unit

The released builds are compiled into the firmware (firmware/src/drivers/fpga_builtin_cores.h: bus_b3_s31 and
can_c2_s4, regenerated from build/top.fs and build/can.fs with scripts/fs2header.py, as that header says): Bus works
with nothing uploaded. A core put in the store wins over the built-in one of its family (development); one that does
not load or does not identify falls through to the built-in one. `bus stat` and `fpga cores` name the core that is in;
`fpga reload bus|can [stored|builtin]` picks one.

    python3 scripts/fpga_put.py fpga/bus/build/top.fs --family bus --name bus   # a development build into the store
    python3 scripts/fpga_put.py fpga/bus/build/can.fs --family can --name can   # the CAN core, the same way
    # then in the firmware's shell (the Bus instrument, bus.* properties; describe bus.*):
    #   set bus.ch1 canl; set bus.rate 500000; set sys.instrument bus; bus level 1; bus read 50; bus stat
    #   set sys.instrument scope           (the capture core back)
    # or by hand, without the driver (fpga_put.py ... --load, or in the shell `fpga reload bus` / `fpga reload core N`, then):
    uv run --quiet --with pyserial python fpga/bus/tools/bus_unit.py ident
    uv run --quiet --with pyserial python fpga/bus/tools/bus_unit.py wave
    uv run --quiet --with pyserial python fpga/bus/tools/bus_unit.py uart A 2000 160 176 edge

After a load the firmware sends any design its arm sequence (the capture core's ops 01, 02, 06, 07, 08 and an op 03
read), asks for its identity (E2) and puts the timebase back (op 01); none of those is one of this core's ops
(10-14, E0, E2: the others change nothing here and read zeros). It acquires only from a capture core, so after that
it sends this core nothing (checked: the acquisition and PC0 counters stand still with this core loaded). `fpga reload builtin` (or a power cycle, with no stored core's boot flag on) returns to the
capture core. Checked on 2026-11-30: E2 and E0 as specified, both converters in the waveform, and the UART decoder on
a 1 kHz square at 2 bits a period (`edge`: a square never gives an idle frame): 204 and 203 bytes of 0x55, no flags;
and the default start mode on a counting UART at 9600 baud with idle gaps (`uart A 9600 160 176 count 0.3`): 253
bytes, each one more than the one before, no flags (with `inv`: none, as an idle-low line gives). A higher voltage
reads a higher code (idle high ~210, 0 V ~126). With the scope's interleave on and CH2 off, both converters sample CH1.
CAN at 500 kbit/s on a real bus (an STM32G431 sending a counting standard frame and a 3-byte extended frame every
10 ms, another node acknowledging and sending its own), `can A 500000 170 177` with CANL on CH1 and
`can B 500000 191 196 inv` with CANH on CH2: every frame right (identifiers, DLC, data, the count), no error flags,
the other node's frames as well. Levels (triggered on SOF, `trig`): CANL recessive ~185, dominant ~150; CANH
recessive ~185, dominant ~201 (a smaller swing: thresholds from a capture, not from nominal volts).
The CAN match on the same bus (build B1, `can ... match ID [ext] [dN=VV/MM]`): standard 0x123; 0x123 with data byte 0's
low nibble 0 (1 frame in 16); extended 0x18DAF110; and on CANH (`inv`) the other node's 0x4B0 with byte 0 = 0x80: each
time every record's F_CAN_MATCH agreed with the filter (0 of 106-107 frames wrong), the waveform was held by a match,
and the matching frame's SOF timestamp placed on the trace by E0's time fell on the line's recessive-to-dominant edge
(CANL 185 -> 152, CANH 185 -> 202). Measured at a waveform shift of 0 (`can ... trig sh=0`, 8 ns a sample): a SOF
timestamp is 10 clocks after the line's edge on CANL at thresholds 166-170 (the bench's 9 clocks of the decoder, + 3 of
`REG_GLITCH` 3, - the 2 the waveform stores a sample late) and 14 on CANH at 191-196 (its slower edge crosses
thresholds near the dominant level later than the mid level the measurement takes). Placing fields on the trace from
the records is therefore good to a few clocks plus the edge's slope through the thresholds.
The firmware driver (then `bus on; bus level A; bus can A 500000`, now the Bus instrument) on B1: 2546 records in 5 s, none lost, no bad
words, no resyncs; also when the core was loaded outside the driver (then `fpga reload slot`, now `fpga reload core N`, which the driver did not
take before: it now takes a bus core once per load, `fpga_boot`'s `core_loads`).

## Open

- A 5-baud address with bit 0 low gives no address record (see `bench/README.md`).
- The minimum sample-tick shift and CAN prescaler are not enforced (CAN needs a time quantum of
  `CAN_TQ_MIN_CLKS` clocks or more).
- The match fires at the frame's end: with `REG_WAVE_PRE` at 1008 samples a whole extended 8-byte frame at 500 kbit/s
  fits at a sample every 512 ns (4 a bit; bench wave_can_match_pre_sh6); a finer waveform still shows only the frame's
  end. A deeper waveform (a CAN family core) is the way to both.
- Room and timing margin: at 87 % of the LUTs 5 of 32 seeds place and 3 pass; the shipped seed 31 has 6.7 %. Nothing
  more fits without taking something out. `FIFO_BLOCKS=2` has not been built since.
- The bench runs the sources and each core's routed netlist (`NETLIST=routed`, bench/README.md): a difference between
  simulation and synthesis (as `kline_wake`'s two drivers were) fails its case there; the routed run of the core
  before that fix fails both 5-baud cases. build.sh ends with it (the default cases, about 2 minutes; `ROUTED_BENCH=0` leaves it
  out and says so); the slow cases, the two 5-baud ones among them, are run by hand with `--slow` before a core
  goes into the firmware. The bus core has no timed run and no `FIFO_BLOCKS=2` netlist.
- The CAN core: 19 of 32 seeds at 84 % of the LUTs and 80 % of the DFFs; one register more in a busy place costs
  seeds (DFF placement). No room is left for more in it without taking something out.
- The CAN core's bench does not cover yet: `LOG_A_IS_CAN` single-ended, `REG_GLITCH` above 0 on the single-ended
  lags, `REG_WIN_POST` of 61 or more, bit rates other than 500 kbit/s. (The bench puts B behind by the 4 ns, as the
  unit measured.)
- The CAN core on the unit: built into the firmware (C2 since its build; C1 before it), checked on unit #2.
