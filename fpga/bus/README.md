# OpenScope bus analyser core for the FNIRSI 2C53T

A second FPGA design for the scope's GW1N-UV2 (QN48), loaded in place of the capture core (`../core`) when the
firmware enters a bus mode. It decodes serial buses from the two 8-bit converters in the FPGA and hands the
firmware records over SPI. Same pins, same PLL, same SPI framing as the capture core; written in SystemVerilog, built
with the open tools (Yosys, nextpnr-himbaechel, Apicula).

Status: tested in simulation against the firmware's C decoders (`bench/`) and checked on the unit by hand
(`tools/bus_unit.py`). In the firmware: the generated protocol header, the record parser (`src/dsp/bus_rec.c`, host-tested on
the bench's words), the register builder (`src/dsp/bus_cfg.c`, host-tested against the bench's case builders), the
levels of a line (`src/dsp/bus_level.c`), and the driver (`src/drivers/fpga_bus.c`): the bench shell's `bus` command
loads this core from the flash slot, measures a line's levels, configures a decoder, empties the FIFO every 1 ms and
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
| `rtl/top.sv` | Pins, the decoders, the record writer, the memories. |
| `pins.cst`, `clocks.sdc` | The capture core's, unchanged (every input with `PCI_CLAMP=OFF`). |
| `build.sh` | Synthesis, place and route, pack: `build/top.fs`. |
| `bench/` | The test bench: the RTL and the firmware's C decoders against a truth (see `bench/README.md`). |
| `tools/gen_c_header.py` | `firmware/src/drivers/fpga_bus_regs.h` from `rtl/bus_pkg.sv` (`make test-bus-regs-header` fails when they disagree). |
| `bench/c_fixture.py` | `firmware/tests/bus_rec_fixture.h`: FIFO words and their records from a bench run, for the firmware's record parser (`make test-bus-rec`). |
| `tools/io_same.py` | Compares the I/O of two placed designs: a design for this board must match the capture core's pins. |
| `tools/bus_unit.py` | The core on the unit through the shell's raw SPI commands: identity, a forced waveform, a UART test. |

The simulation models of the vendor cells are the capture core's (`../core/sim/cells_sim.sv`).

## Build

    sh build.sh

Tools as `../core/README.md` (nextpnr `deOliveira-R/nextpnr` `gw1n2-alusel` `52c8e5fb` with `--vopt ff_sel`, Apicula
`deOliveira-R/apicula` `gw1n2-dff6` `2bd7915`, Yosys 0.71). Build B3 (a CAN record's last byte the error flag may hold): seed 26 (build.sh's default), the largest
margin over seeds 1..32: clk 136.48 MHz against 125 (9.2 %), SCLK 80.29 against 62.5; 1933 LUT4, 518 ALU, 1524 DFF,
3 of 4 block RAMs. `build/top.fs` has sha256 `0f19cd771b55c4c3d23f4eb5ea6f0f5f8b5eff10f6bd51f03dda81d41d77ebb5`; a
rebuild is bit-identical. 23 of 32 seeds pass, then 13 (133.58) and 22 (131.75); B2's seed 29 misses (116.80); the
failing seeds reach 116.8-124.8 MHz. (B2, a CAN record's whole data bytes and the waveform's trigger position: seed 29
at 141.42 / 81.05, 1923 LUT4, 514 ALU, 1518 DFF, 24 of 32 seeds, sha256
`f3b8bb588262726363a0d4af9759ae6c51256ff796614f17bd44e3c9257ab7e1`. B1, the CAN match: seed 16 at 138.79 / 83.22, 1878 LUT4, 498 ALU, 1490 DFF, 28 of 32 seeds, sha256
`7b464101dea2cc39b45a46282153495f785d920173ff6e57ba4a1b30124f681f`.) The
build fails if either clock is missed. FIFO_BLOCKS=2 (measured before B3, not again since): 10 of seeds 1..16 pass, the best seed 7 (132.01 MHz). (B0,
before the match: 1606 LUT4, 31 of 32 seeds, seed 29 at 144.36 MHz.)

## On the unit

    python3 scripts/fpga_put.py fpga/bus/build/top.fs --name bus           # into the flash slot (boot off)
    # then in the firmware's shell (the Bus instrument, bus.* properties; describe bus.*):
    #   set bus.ch1 canl; set bus.rate 500000; set sys.instrument bus; bus level 1; bus read 50; bus stat
    #   set sys.instrument scope           (the capture core back)
    # or by hand, without the driver (fpga_put.py ... --load, then):
    uv run --quiet --with pyserial python fpga/bus/tools/bus_unit.py ident
    uv run --quiet --with pyserial python fpga/bus/tools/bus_unit.py wave
    uv run --quiet --with pyserial python fpga/bus/tools/bus_unit.py uart A 2000 160 176 edge

After a load the firmware sends any design its arm sequence (the capture core's ops 01, 02, 06, 07, 08 and an op 03
read), asks for its identity (E2) and puts the timebase back (op 01); none of those is one of this core's ops
(10-14, E0, E2: the others change nothing here and read zeros). It acquires only from a capture core, so after that
it sends this core nothing (checked: the acquisition and PC0 counters stand still with this core loaded). `fpga reload builtin` (or a power cycle, with the slot's boot flag off) returns to the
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
words, no resyncs; also when the core was loaded outside the driver (`fpga reload slot`, which the driver did not
take before: it now takes a bus core once per load, `fpga_boot`'s `core_loads`).

## Open

- A 5-baud address with bit 0 low gives no address record (see `bench/README.md`).
- The minimum sample-tick shift and CAN prescaler are not enforced (CAN needs a time quantum of
  `CAN_TQ_MIN_CLKS` clocks or more).
- The match fires at the frame's end: with `REG_WAVE_PRE` at 1008 samples a whole extended 8-byte frame at 500 kbit/s
  fits at a sample every 512 ns (4 a bit; bench wave_can_match_pre_sh6); a finer waveform still shows only the frame's
  end. A deeper waveform (a CAN family core) is the way to both.
- Timing margin: 24 of 32 seeds pass for B2 (83 % of the LUTs); the shipped seed 29 has 13 %.
