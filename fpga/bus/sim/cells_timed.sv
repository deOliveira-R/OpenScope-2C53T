`timescale 1ps/1ps
// The routed netlist's delays, for bench/run.py's timed run (SDF=max|typ|min): tools/routed_netlist.py --sdf reads
// nextpnr's SDF itself and puts each delay into the netlist as one of these elements, in picoseconds (the SDF's unit,
// which routed_sdf.py checks). Icarus's own $sdf_annotate is not used: its module-path and interconnect delays deliver
// the newest value at the oldest pending event (vvp/delay.cc, vvp_fun_modpath::run_run and vvp_fun_intermodpath::
// run_run send cur_vec4_), so an edge that follows another within the delay arrives early (bench/README.md, "The
// timed run"); these are transport delays instead: every edge arrives exactly D_PS later.

// A transport delay on one wire. The labels say which SDF entries it carries (tools/routed_sdf.py audits them):
// PIN the cell pin it drives or is driven by, IC the INTERCONNECT's source pin and its delay, IO the IOPATH and its
// delay, EXTRA the part an asynchronous clear or preset adds (ROUTED_ASYNC_WIN). D_PS = IC_PS + IO_PS + EXTRA_PS.
module ROUTED_DLY (input A, output Y);
  parameter integer D_PS = 0;
  parameter PIN = "";
  parameter IC = "";
  parameter integer IC_PS = 0;
  parameter IO = "";
  parameter integer IO_PS = 0;
  parameter integer EXTRA_PS = 0;
  reg y;
  assign Y = y;
  // sample, then wait for the next change: a value settled at time 0 (a constant) is not missed, whichever runs first
  initial forever begin y <= #(D_PS) A; @(A); end
endmodule

// An asynchronous clear or preset whose path to Q (CLEAR->Q) is longer than the clock's (CLK->Q): its pin is
// delayed by the difference (EXTRA_PS) so that both paths come out right at Q. The cost: during that difference the
// flip-flop sees the clear later than it is, so a clock edge inside it is counted here (the run reports and fails on it).
module ROUTED_ASYNC_WIN (input CLK, input AT_PIN, input SEEN);
  parameter CELL = "";
  integer hits = 0;
  always @(posedge CLK) if (AT_PIN !== SEEN) begin
    hits = hits + 1;
    $display("TIMED ASYNC WINDOW: %0s: clock edge at %0t ps while its clear/preset is changing", CELL, $time);
  end
endmodule
