// UART receiver: 8 data bits (7 with d7, UART_CFG_DATA7), least significant first, optional parity, one stop bit.
// Idle = 1.
// Turned on, it first waits for the line to be high for a whole frame (U_SYNC: start, data, parity and stop bits), so
// a receiver turned on inside a byte does not take a data bit's edge for a start edge (bus_pkg, REG_EN). With at_edge
// (UART_CFG_AT_EDGE) it skips that wait and takes the next falling edge as a start: rx_d follows the line while off,
// so that edge is one that came after the enable.
// A falling edge starts a byte; half a bit later the start bit must still be 0 (else it was noise), then every bit
// is taken one bit time later. Steps once per sample tick (sen).
//   ferr: the stop bit was 0; perr: the parity was wrong; brk: data and stop bit all 0 (a break).
// Bits come in at the top of the shift register: 7 of them end in sh[7:1] over a bit of the byte before, so with d7
// the stop bit shifts them down once (sh[7] = 0), and the break test looks at the 7 only.
// The outputs stay still from ev until the next byte's first data bit (1.5 bit times after its start edge), far
// longer than the record writer needs to read them: data is the shift register itself.
// The record's timestamp is the writer's (end of the stop bit, see rec_wr.sv).
`default_nettype none
module uart_rx #(parameter int BW = 16) (
  input  wire          clk,
  input  wire          en_in,        // decoder enable (registered here, next to its loads)
  input  wire          sen_in,       // sample tick (registered here as well)
  input  wire          rx,
  input  wire [BW-1:0] bit_t,        // bit time in sample ticks - TIMER_OFS
  input  wire          par_en,
  input  wire          par_odd,
  input  wire          at_edge,      // turned on: start at the next falling edge (no wait for idle)
  input  wire          d7,           // 7 data bits
  output logic         ev,           // one cycle: a byte is complete
  output wire  [7:0]   data,
  output logic         ferr,
  output logic         perr,
  output logic         brk
);
  (* keep *) logic en = 1'b0;                         // local copies: kept apart from the other decoders'
  (* keep *) logic sen = 1'b0;
  logic skip = 1'b0;                                  // at_edge, registered: the off state stays a constant (a reset
                                                       // value that depends on a register costs the state flops timing)
  localparam int FRAME_BITS = 1 + bus_pkg::UART_DATA_BITS + 1;   // start, data, stop (+ 1 with parity, - 1 with d7)
  logic seven = 1'b0;                                 // d7, registered, and the counts it sets (still while a decoder
  logic [3:0] d_last = 4'd0, sync_last = 4'd0;        // runs: written only with it off, bus_pkg REG_EN)
  always_ff @(posedge clk) begin
    en <= en_in; sen <= sen_in; skip <= at_edge; seven <= d7;
    d_last <= 4'(bus_pkg::UART_DATA_BITS - 1) - {3'd0, seven};
    sync_last <= 4'(FRAME_BITS - 1) + {3'd0, par_en} - {3'd0, seven};
  end
  typedef enum logic [2:0] { U_SYNC, U_IDLE, U_START, U_DATA, U_PAR, U_STOP } st_e;
  st_e st = U_SYNC;
  logic [BW:0]   cnt = '1;                             // count-down; its top bit is set once it has run out
  wire           zero = cnt[BW];                       // this tick is the one to act on (a flop, no compare)
  logic [3:0]    nb = 4'd0;                            // data bits taken; in U_SYNC, high bit times seen
  logic [7:0]    sh = 8'd0;
  logic          par = 1'b0, rx_d = 1'b1;
  wire           fall = rx_d && !rx;
  wire           load = (st == U_IDLE) ? fall : (st == U_SYNC) ? (zero || !rx) : zero;   // (re)start the count: a new bit
                                                       // begins (U_SYNC: a low restarts the frame's wait)
  assign data = sh;
  initial begin ev = 1'b0; ferr = 1'b0; perr = 1'b0; brk = 1'b0; end
  always_ff @(posedge clk) begin
    ev <= 1'b0;
    if (sen) begin
      rx_d <= rx;
      if (load) cnt <= {1'b0, (st == U_IDLE) ? (bit_t >> 1) : bit_t};
      else if (!zero) cnt <= cnt - 1'b1;
      case (st)
        U_SYNC:  if (skip) st <= U_IDLE;                 // at_edge: no wait (one sample tick after the on)
                 else if (!rx) nb <= 4'd0;
                 else if (zero) begin if (nb == sync_last) st <= U_IDLE; else nb <= nb + 4'd1; end
        U_IDLE:  if (fall) st <= U_START;
        U_START: if (zero) begin if (rx) st <= U_IDLE; else st <= U_DATA; nb <= 4'd0; par <= par_odd; end
        U_DATA:  if (zero) begin
            sh <= {rx, sh[7:1]}; par <= par ^ rx; nb <= nb + 4'd1;
            if (nb == d_last) begin if (par_en) st <= U_PAR; else st <= U_STOP; end
          end
        U_PAR:   if (zero) begin par <= par ^ rx; st <= U_STOP; end
        U_STOP:  if (zero) begin
            st <= U_IDLE; ev <= 1'b1;
            ferr <= !rx; perr <= par_en && par; brk <= !rx && (sh[7:1] == 7'd0) && (seven || !sh[0]);
            if (seven) sh <= {1'b0, sh[7:1]};
          end
        default: st <= U_IDLE;
      endcase
    end
    if (!en) begin st <= U_SYNC; nb <= 4'd0; cnt <= {1'b0, bit_t}; end   // (last: off the per-tick enables)
  end
endmodule
`default_nettype wire
