// Byte-addressed N-read x M-write memory with combinational reads.
//
// - `DEPTH` is in bytes.
// - Read port k returns `rens[k] ? mem[raddrs[k] ...] : 0`, assembled
//   little-endian from successive bytes.
// - Write ports apply in index order on posedge; a higher index wins a
//   same-address conflict. Writes use `wstrbs` byte enables.
// - Port groups are packed LSB-first: port k occupies bits [k*W +: W].
// - `INIT_LEN`/`INIT_DATA` hold optional address-ordered init bytes; time 0
//   contents are visible before the first edge and reset does not clear them.
module pyc_async_mem_nm #(
  parameter ADDR_WIDTH = 64,
  parameter DATA_WIDTH = 64,
  parameter DEPTH = 1024,
  parameter R_PORTS = 1,
  parameter W_PORTS = 1,
  parameter INIT_LEN = 0,
  parameter [((INIT_LEN > 0) ? INIT_LEN*8 : 8)-1:0] INIT_DATA = 0,
  // Optional external init file (simulation: $readmemh).
  parameter INIT_MEMH = ""
) (
  input                               clk,
  input  [R_PORTS-1:0]                rens,
  input  [R_PORTS*ADDR_WIDTH-1:0]     raddrs,
  output reg [R_PORTS*DATA_WIDTH-1:0] rdatas,
  input  [W_PORTS-1:0]                wvalids,
  input  [W_PORTS*ADDR_WIDTH-1:0]     waddrs,
  input  [W_PORTS*DATA_WIDTH-1:0]     wdatas,
  input  [W_PORTS*(DATA_WIDTH/8)-1:0] wstrbs
);
  localparam STRB_WIDTH = DATA_WIDTH / 8;

  // Byte storage.
  reg [7:0] mem [0:DEPTH-1];

  // Optional initialization.
  integer init_fd;
  integer init_i;
  initial begin
`ifndef SYNTHESIS
    // Deterministic simulation init: keep C++/Verilog equivalence stable.
    for (init_i = 0; init_i < DEPTH; init_i = init_i + 1)
      mem[init_i] = 8'h00;
`endif
    if (INIT_MEMH != "") begin
      init_fd = $fopen(INIT_MEMH, "r");
      if (init_fd != 0) begin
        $fclose(init_fd);
        $readmemh(INIT_MEMH, mem);
      end
    end
    if (INIT_LEN > 0) begin
      for (init_i = 0; init_i < DEPTH; init_i = init_i + 1)
        if (init_i < INIT_LEN)
          mem[init_i] = INIT_DATA[init_i*8 +: 8];
    end
  end

  // Combinational read: assemble DATA_WIDTH bits from successive bytes.
  integer rj;
  integer ri;
  reg [ADDR_WIDTH-1:0] ra;
  always @* begin
    rdatas = {R_PORTS*DATA_WIDTH{1'b0}};
    for (rj = 0; rj < R_PORTS; rj = rj + 1) begin
      ra = {ADDR_WIDTH{1'b0}};
      if (rens[rj]) begin
        ra = raddrs[rj*ADDR_WIDTH +: ADDR_WIDTH];
        for (ri = 0; ri < STRB_WIDTH; ri = ri + 1) begin
          if ((ra + ri) < DEPTH)
            rdatas[rj*DATA_WIDTH + 8*ri +: 8] = mem[ra + ri];
        end
      end
    end
  end

  // Byte-enable write (no reset gating: contents survive across reset).
  integer wk;
  integer wj;
  reg [ADDR_WIDTH-1:0] wa;
  always @(posedge clk) begin
    for (wk = 0; wk < W_PORTS; wk = wk + 1) begin
      if (wvalids[wk]) begin
        wa = waddrs[wk*ADDR_WIDTH +: ADDR_WIDTH];
        for (wj = 0; wj < STRB_WIDTH; wj = wj + 1) begin
          if (wstrbs[wk*STRB_WIDTH + wj] && ((wa + wj) < DEPTH))
            mem[wa + wj] <= wdatas[wk*DATA_WIDTH + 8*wj +: 8];
        end
      end
    end
  end
endmodule
