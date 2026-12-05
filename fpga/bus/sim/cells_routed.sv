`timescale 1ns/1ps
// Simulation models of the cells of a PLACED AND ROUTED netlist of nextpnr-himbaechel (Gowin), as its --write JSON
// gives them (build/can_pnr.json): the bel-level conventions after nextpnr's packer, not the synthesis primitives.
// tools/routed_netlist.py turns that JSON into Verilog on these models (bench/README.md, "The routed netlist").
// Sources the models follow (line numbers at these commits, as the flow pins them in build.sh):
//   nextpnr  ~/git/tools/nextpnr  52c8e5fb  himbaechel/uarch/gowin/*.cc
//   Apicula  ~/git/tools/apicula  2bd7915   apycula/*.py, doc/alu.md
// What is the same cell as at synthesis is not here: LUT1..LUT4, DFF*, GSR come from Yosys's gowin/cells_sim.v
// (routed_netlist.py copies them out); IDDRC, ODDRC, SDP and PLLO wrap our own models of the synthesis cells
// (../core/sim/cells_sim.sv, compiled with CELL_PREFIX_OUR: our_IDDRC, ...), so that their behaviour (and the PLL's
// clock) is by construction the one the RTL run uses. Only the conventions the CAN core's netlist uses are modelled;
// anything else stops the simulation (or routed_netlist.py) instead of guessing.
// Module and port names are the JSON's cell types and port names: an SDF from nextpnr's --sdf addresses them.

// ALU: one slice LUT in ALU mode with the hard carry (Apicula doc/alu.md; its executable form gowin_unpack.py:1186-1200):
//   P = LUT4(INIT; I0, I1, I2, I3), G = LUT2(INIT[3:0]; I0, I1), SUM = P ^ CIN, COUT = P ? CIN : G.
// Pins: I0 = A, I1 = B, I3 = D (chipdb.py:679-686), I2 = C (gowin_unpack.py:1209; nextpnr pack_luts.cc:401-404 ties it
// to VCC on every ALU, as it does on the chain's helper cells: pack_luts.cc:209-221, 245-246).
// INIT: RAW_ALU_LUT when the cell has one (gowin_pack.py:1598-1612: its last 16 bits, bit n = LUT bit n), else the
// bits of the named ALU_MODE (gowin_pack.py:1614-1618: a numeric mode by its value) from chipdb.py's table below.
// Who sets what in nextpnr: RAW_ALU_LUT on a mode-2 ALU with a constant input, that input and I3 disconnected
// (pack_luts.cc:273-326); C2L at a chain's head with CIN = 0 (pack_luts.cc:207-211), at its tail where COUT leaves the
// chain through SUM (pack_luts.cc:229-250), and as a filler with no ports (pack_luts.cc:252-261); ONE2C at a head with
// CIN = 1 (pack_luts.cc:213-217). routed_netlist.py reads the table below (the lines "localparam [15:0] LUT_<mode>").
module ALU (output SUM, output COUT, input I0, input I1, input I2, input I3, input CIN);
  // ALU_MODE -> the 16 LUT bits, MSB first (Apicula chipdb.py add_alu_mode, 598-602: string bit i is LUT bit 15-i)
  localparam [15:0] LUT_2     = 16'b0110000010011010;  // ADDSUB, chipdb.py:653 (I3 = 1 add, 0 subtract)
  localparam [15:0] LUT_C2L   = 16'b0000000000000000;  // carry to logic, chipdb.py:675 (P = 0: SUM = CIN, COUT = 0)
  localparam [15:0] LUT_ONE2C = 16'b0000000000001111;  // one to carry, chipdb.py:678 (with I2 = 1: P = 0, COUT = 1)
  localparam integer RAW_NONE = -1;                    // no RAW_ALU_LUT on the cell (a LUT value is 0..65535)
  parameter ALU_MODE = "";
  parameter integer RAW_ALU_LUT = RAW_NONE;
  localparam MODE_KNOWN = (ALU_MODE == 2) || (ALU_MODE == "C2L") || (ALU_MODE == "ONE2C");
  localparam [15:0] MODE_LUT = (ALU_MODE == "C2L") ? LUT_C2L : (ALU_MODE == "ONE2C") ? LUT_ONE2C : LUT_2;
  localparam [15:0] INIT = (RAW_ALU_LUT != RAW_NONE) ? 16'(RAW_ALU_LUT) : MODE_LUT;
  initial if (RAW_ALU_LUT == RAW_NONE && !MODE_KNOWN) begin
    $display("ALU model: ALU_MODE %0s is not modelled (only 2, C2L, ONE2C or a RAW_ALU_LUT)", ALU_MODE); $finish;
  end
  wire P = INIT[{I3, I2, I1, I0}];
  wire G = INIT[{I1, I0}];
  assign SUM = P ^ CIN;
  assign COUT = P ? CIN : G;
endmodule

// IDDRC as placed in an input IOLOGIC (INMODE IDDRX1, pack_iologic.cc:340-343, 357): the packer renames Q1 -> Q9 and
// Q0 -> Q8 (reconnect_ides_outs, pack_iologic.cc:274-287: base 6 off GW5A), and Apicula reads them back the same way
// (gowin_unpack.py:997: IDDRC Q8 = Q0, Q9 = Q1). D is wired to the pad inside the tile, its net removed
// (pack_iologic.cc:358-361): routed_netlist.py connects it again from the IBUF on the same IOB.
// Q8 is thus our IDDRC's Q0: the sample taken on the rising edge, out on the next rising edge (../core/sim/cells_sim.sv).
module IDDRC (output Q8, output Q9, input D, input CLK, input CLEAR);
  parameter INMODE = "IDDRX1";
  initial if (INMODE != "IDDRX1") begin $display("IDDRC model: INMODE %0s is not modelled", INMODE); $finish; end
  our_IDDRC u (.Q0(Q8), .Q1(Q9), .D(D), .CLK(CLK), .CLEAR(CLEAR));
endmodule

// ODDRC as placed in an output IOLOGIC (OUTMODE ODDRX1, pack_iologic.cc:129-141): Q0 is wired to the pad inside the
// tile, its net removed (pack_iologic.cc:143-146): routed_netlist.py connects it again to the OBUF on the same IOB.
// TX (the tri-state, our Q1) is disconnected when Q1 is unused (pack_iologic.cc:160-173). Otherwise our ODDRC.
module ODDRC (output Q0, input D0, input D1, input TX, input CLK, input CLEAR);
  parameter OUTMODE = "ODDRX1";
  initial if (OUTMODE != "ODDRX1") begin $display("ODDRC model: OUTMODE %0s is not modelled", OUTMODE); $finish; end
  our_ODDRC u (.Q0(Q0), .Q1(), .D0(D0), .D1(D1), .TX(TX), .CLK(CLK), .CLEAR(CLEAR));
endmodule

// SDP: the semi-dual-port block RAM after pack_SDPB (pack_bsram.cc:401-458; the type renamed SDPB -> SDP at :665-667).
// The buses become single-bit ports. The memory is 36 bits of 9-bit bytes; a 16- or 32-bit port skips every 9th bit
// (bsram_rename_ports, pack_bsram.cc:20-33): bus bit i is port bit OFS + i + i / 8 (mod 36 when OFS is not 0).
// DI and DO are renamed at the read port's width BIT_WIDTH_1 (pack_bsram.cc:447, 456), DO at offset 18 unless that
// width is 32 or 36 (pack_bsram.cc:449-455). ADA, ADB, BLKSEL keep their bit numbers. Added: WREA = 1 (port A writes),
// WREB = 0 at a read width below 32 (pack_bsram.cc:441-455), OCEB a copy of OCE (pack_bsram.cc:434).
// Otherwise our SDPB (16-bit words, READ_MODE 0, SYNC reset; it stops on anything else).
module SDP (
    input ADA0, input ADA1, input ADA2, input ADA3, input ADA4, input ADA5, input ADA6, input ADA7, input ADA8,
    input ADA9, input ADA10, input ADA11, input ADA12, input ADA13, input ADB0, input ADB1, input ADB2, input ADB3,
    input ADB4, input ADB5, input ADB6, input ADB7, input ADB8, input ADB9, input ADB10, input ADB11, input ADB12,
    input ADB13, input BLKSELA0, input BLKSELA1, input BLKSELA2, input BLKSELB0, input BLKSELB1, input BLKSELB2,
    input CEA, input CEB, input CLKA, input CLKB, input DI0, input DI1, input DI2, input DI3, input DI4, input DI5,
    input DI6, input DI7, input DI8, input DI9, input DI10, input DI11, input DI12, input DI13, input DI14,
    input DI15, input DI16, input DI17, input DI18, input DI19, input DI20, input DI21, input DI22, input DI23,
    input DI24, input DI25, input DI26, input DI27, input DI28, input DI29, input DI30, input DI31, input DI32,
    input DI33, input DI34, input DI35, input OCE, input OCEB, input RESETA, input RESETB, input WREA, input WREB,
    output DO0, output DO1, output DO2, output DO3, output DO4, output DO5, output DO6, output DO7, output DO8,
    output DO9, output DO10, output DO11, output DO12, output DO13, output DO14, output DO15, output DO16,
    output DO17, output DO18, output DO19, output DO20, output DO21, output DO22, output DO23, output DO24,
    output DO25, output DO26, output DO27, output DO28, output DO29, output DO30, output DO31, output DO32,
    output DO33, output DO34, output DO35);
  parameter READ_MODE = 1'b0;
  parameter BIT_WIDTH_0 = 32;
  parameter BIT_WIDTH_1 = 32;
  parameter BLK_SEL_0 = 3'b000;
  parameter BLK_SEL_1 = 3'b000;
  parameter RESET_MODE = "SYNC";
  localparam integer MEM_BITS = 36;                    // the memory's word (bsram_rename_ports: num = 36)
  localparam integer BUS_BITS = 32;                    // a 16- or 32-bit primitive's bus (num = 32)
  localparam integer BYTE_BITS = 8;                    // every 9th bit skipped after each 8
  localparam integer DO_OFS_NARROW = 18;               // DO's first port bit below a 32-bit read port (pack_bsram.cc:454)
  localparam integer DO_OFS = (BIT_WIDTH_1 == 32 || BIT_WIDTH_1 == 36) ? 0 : DO_OFS_NARROW;   // pack_bsram.cc:449-455
  function automatic integer port_bit(input integer i, input integer ofs);   // bsram_rename_ports, 16 or 32 bits
    port_bit = ofs ? (ofs + i + i / BYTE_BITS) % MEM_BITS : i + i / BYTE_BITS;
  endfunction
  wire [MEM_BITS-1:0] di_p = {DI35, DI34, DI33, DI32, DI31, DI30, DI29, DI28, DI27, DI26, DI25, DI24, DI23, DI22, DI21, DI20, DI19, DI18, DI17, DI16, DI15, DI14, DI13, DI12, DI11, DI10, DI9, DI8, DI7, DI6, DI5, DI4, DI3, DI2, DI1, DI0};
  wire [MEM_BITS-1:0] do_p;
  wire [BUS_BITS-1:0] di, dout;
  genvar k;
  generate for (k = 0; k < BUS_BITS; k = k + 1) begin : g_map
    assign di[k] = di_p[port_bit(k, 0)];
    assign do_p[port_bit(k, DO_OFS)] = dout[k];
  end endgenerate
  assign {DO35, DO34, DO33, DO32, DO31, DO30, DO29, DO28, DO27, DO26, DO25, DO24, DO23, DO22, DO21, DO20, DO19, DO18, DO17, DO16, DO15, DO14, DO13, DO12, DO11, DO10, DO9, DO8, DO7, DO6, DO5, DO4, DO3, DO2, DO1, DO0} = do_p;
  initial if (!(BIT_WIDTH_1 == 16 || BIT_WIDTH_1 == 32)) begin
    $display("SDP model: BIT_WIDTH_1 %0d is not modelled (the 9-bit-byte widths)", BIT_WIDTH_1); $finish;
  end
  // port A only writes and port B only reads: the constants pack_SDPB ties on (a 16-bit read port)
  // (=== on the wrong value: in the timed run a constant reaches the pin a few ns after time 0, x until then)
  always @(posedge CLKA) if (WREA === 1'b0) begin $display("SDP model: WREA is 0"); $finish; end
  always @(posedge CLKB) if (WREB === 1'b1) begin $display("SDP model: WREB is 1"); $finish; end
  our_SDPB #(.READ_MODE(READ_MODE), .BIT_WIDTH_0(BIT_WIDTH_0), .BIT_WIDTH_1(BIT_WIDTH_1), .BLK_SEL_0(BLK_SEL_0),
             .BLK_SEL_1(BLK_SEL_1), .RESET_MODE(RESET_MODE)) u (
    .DO(dout), .DI(di), .BLKSELA({BLKSELA2, BLKSELA1, BLKSELA0}), .BLKSELB({BLKSELB2, BLKSELB1, BLKSELB0}),
    .ADA({ADA13, ADA12, ADA11, ADA10, ADA9, ADA8, ADA7, ADA6, ADA5, ADA4, ADA3, ADA2, ADA1, ADA0}),
    .ADB({ADB13, ADB12, ADB11, ADB10, ADB9, ADB8, ADB7, ADB6, ADB5, ADB4, ADB3, ADB2, ADB1, ADB0}),
    .CLKA(CLKA), .CLKB(CLKB), .CEA(CEA), .CEB(CEB), .OCE(OCE), .RESETA(RESETA), .RESETB(RESETB));
endmodule

// PLLO after pack_plls (pack.cc:163-205): the buses as single-bit ports (gwu.remove_brackets, pack.cc:164); CLKFB
// disconnected with the internal feedback (pack.cc:169-173), IDSEL / FBDSEL with the static dividers (pack.cc:174-181);
// CLKIN disconnected when the PLL sits at its input pin's dedicated bel, INSEL = CLKIN0 (pack.cc:184-201):
// routed_netlist.py connects it again to the pin's IBUF. The dividers, phase and lock are our PLLO's (the same clock
// as the RTL run). Our model ignores the reset, enable and dynamic inputs: it stops if they are not in its state.
module PLLO (
    input CLKIN, input CLKFB, input RESET, input RESET_P, input RESET_I, input RESET_S, input FBDSEL0,
    input FBDSEL1, input FBDSEL2, input FBDSEL3, input FBDSEL4, input FBDSEL5, input IDSEL0, input IDSEL1,
    input IDSEL2, input IDSEL3, input IDSEL4, input IDSEL5, input ODSELA0, input ODSELA1, input ODSELA2,
    input ODSELA3, input ODSELA4, input ODSELA5, input ODSELA6, input ODSELB0, input ODSELB1, input ODSELB2,
    input ODSELB3, input ODSELB4, input ODSELB5, input ODSELB6, input ODSELC0, input ODSELC1, input ODSELC2,
    input ODSELC3, input ODSELC4, input ODSELC5, input ODSELC6, input ODSELD0, input ODSELD1, input ODSELD2,
    input ODSELD3, input ODSELD4, input ODSELD5, input ODSELD6, input DTA0, input DTA1, input DTA2, input DTA3,
    input DTB0, input DTB1, input DTB2, input DTB3, input ICPSEL0, input ICPSEL1, input ICPSEL2, input ICPSEL3,
    input ICPSEL4, input LPFRES0, input LPFRES1, input LPFRES2, input PSSEL0, input PSSEL1, input PSDIR,
    input PSPULSE, input ENCLKA, input ENCLKB, input ENCLKC, input ENCLKD,
    output LOCK, output CLKOUTA, output CLKOUTB, output CLKOUTC, output CLKOUTD);
  parameter FCLKIN = "100.0";
  parameter INSEL = "CLKIN0";
  parameter IDIV_SEL = 0;
  parameter FBDIV_SEL = 0;
  parameter ODIVA_SEL = 6;
  parameter ODIVB_SEL = 6;
  parameter ODIVC_SEL = 6;
  parameter ODIVD_SEL = 6;
  parameter PSB_COARSE = 1;
  parameter PSC_COARSE = 1;
  parameter PSD_COARSE = 1;
  initial if (INSEL != "CLKIN0") begin $display("PLLO model: INSEL %0s is not modelled", INSEL); $finish; end
  always @(posedge CLKIN)
    if (RESET === 1'b1 || RESET_P === 1'b1 || RESET_I === 1'b1 || RESET_S === 1'b1 ||   // === the wrong value: x
        ENCLKA === 1'b0 || ENCLKB === 1'b0 || ENCLKC === 1'b0 || ENCLKD === 1'b0) begin   // until a timed constant arrives
      $display("PLLO model: a reset is on or an output disabled: not modelled"); $finish;
    end
  our_PLLO #(.FCLKIN(FCLKIN), .IDIV_SEL(IDIV_SEL), .FBDIV_SEL(FBDIV_SEL), .ODIVA_SEL(ODIVA_SEL), .ODIVB_SEL(ODIVB_SEL),
             .ODIVC_SEL(ODIVC_SEL), .ODIVD_SEL(ODIVD_SEL), .PSB_COARSE(PSB_COARSE), .PSC_COARSE(PSC_COARSE),
             .PSD_COARSE(PSD_COARSE)) u (
    .CLKIN(CLKIN), .CLKFB(CLKFB), .RESET(RESET), .RESET_P(RESET_P), .RESET_I(RESET_I), .RESET_S(RESET_S),
    .FBDSEL({FBDSEL5, FBDSEL4, FBDSEL3, FBDSEL2, FBDSEL1, FBDSEL0}), .IDSEL({IDSEL5, IDSEL4, IDSEL3, IDSEL2, IDSEL1, IDSEL0}),
    .ODSELA({ODSELA6, ODSELA5, ODSELA4, ODSELA3, ODSELA2, ODSELA1, ODSELA0}), .ODSELB({ODSELB6, ODSELB5, ODSELB4, ODSELB3, ODSELB2, ODSELB1, ODSELB0}),
    .ODSELC({ODSELC6, ODSELC5, ODSELC4, ODSELC3, ODSELC2, ODSELC1, ODSELC0}), .ODSELD({ODSELD6, ODSELD5, ODSELD4, ODSELD3, ODSELD2, ODSELD1, ODSELD0}),
    .DTA({DTA3, DTA2, DTA1, DTA0}), .DTB({DTB3, DTB2, DTB1, DTB0}), .ICPSEL({ICPSEL4, ICPSEL3, ICPSEL2, ICPSEL1, ICPSEL0}),
    .LPFRES({LPFRES2, LPFRES1, LPFRES0}), .PSSEL({PSSEL1, PSSEL0}), .PSDIR(PSDIR), .PSPULSE(PSPULSE),
    .ENCLKA(ENCLKA), .ENCLKB(ENCLKB), .ENCLKC(ENCLKC), .ENCLKD(ENCLKD),
    .LOCK(LOCK), .CLKOUTA(CLKOUTA), .CLKOUTB(CLKOUTB), .CLKOUTC(CLKOUTC), .CLKOUTD(CLKOUTD));
endmodule

// IBUF and OBUF: Yosys's (O = I), with the packer's parameters for gowin_pack, which change no logic: NET_<port>
// says whether a port's net is a signal or a constant (make_iob_nets, pack_io.cc:20-39), IOLOGIC_IOB that an IOLOGIC
// cell uses the pad (pack_iologic.cc:119, 191, 326); with it the IOLOGIC side of the buffer is disconnected
// (pack_iologic.cc:145, 215, 360) and routed_netlist.py connects it again.
module IBUF (output O, input I);
  parameter NET_I = "NET";
  parameter NET_O = "NET";
  parameter IOLOGIC_IOB = 0;
  assign O = I;
endmodule
module OBUF (output O, input I);
  parameter NET_I = "NET";
  parameter NET_O = "NET";
  parameter IOLOGIC_IOB = 0;
  assign O = I;
endmodule

// BUFG: the packer's clock buffer (pack_buffered_nets, pack.cc:320-374). The router routes the net after it on the
// global wires and gives that net to the true driver: the BUFG's O is disconnected, its I left on a net with no driver
// (route_buffered_net, globals.cc:617-665, :661-662). In the netlist it is a buffer with nothing on its output.
module BUFG (output O, input I);
  assign O = I;
endmodule

// The packer's constant drivers: GOWIN_VCC drives $PACKER_VCC, GOWIN_GND $PACKER_GND (pack_luts.cc:27,
// replace_constants with GOWIN_VCC.V and GOWIN_GND.G; gowin.cc:1108-1112 places them on the VCC / GND bels).
module GOWIN_VCC (output V);
  assign V = 1'b1;
endmodule
module GOWIN_GND (output G);
  assign G = 1'b0;
endmodule
