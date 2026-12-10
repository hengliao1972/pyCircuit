// The Verilog memory models must elaborate with iverilog, keep the entries
// outside INIT_DATA at zero, and apply byte-lane writes.
module test_mem_verilog;
  reg clk = 0;
  always #5 clk = ~clk;

  // 4 entries x 32 bits, 3 init bytes: one partial entry and three empty ones.
  reg sren = 1;
  reg [1:0] sraddr = 0;
  wire [31:0] srdata;
  reg swvalid = 0;
  reg [1:0] swaddr = 0;
  reg [31:0] swdata = 0;
  reg [3:0] swstrb = 0;
  pyc_sync_mem_nm #(.ADDR_WIDTH(2), .DATA_WIDTH(32), .DEPTH(4), .INIT_LEN(3), .INIT_DATA(24'hABCDEF))
    s (clk, sren, sraddr, srdata, swvalid, swaddr, swdata, swstrb);

  // 8 bytes, 5 init bytes.
  reg aren = 1;
  reg [2:0] araddr = 0;
  wire [31:0] ardata;
  reg awvalid = 0;
  reg [2:0] awaddr = 0;
  reg [31:0] awdata = 0;
  reg [3:0] awstrb = 0;
  pyc_async_mem_nm #(.ADDR_WIDTH(3), .DATA_WIDTH(32), .DEPTH(8), .INIT_LEN(5), .INIT_DATA(40'h1122334455))
    a (clk, aren, araddr, ardata, awvalid, awaddr, awdata, awstrb);

  initial begin
    #1;
    if (s.mem[0] !== 32'h00abcdef || s.mem[1] !== 32'h0 || s.mem[2] !== 32'h0 || s.mem[3] !== 32'h0)
      $fatal(1, "sync init: %h %h %h %h", s.mem[0], s.mem[1], s.mem[2], s.mem[3]);
    if (a.mem[0] !== 8'h55 || a.mem[4] !== 8'h11 || a.mem[5] !== 8'h00 || a.mem[7] !== 8'h00)
      $fatal(1, "async init: %h %h %h %h", a.mem[0], a.mem[4], a.mem[5], a.mem[7]);

    swvalid = 1; swaddr = 2; swdata = 32'h11223344; swstrb = 4'b1111; sraddr = 2;
    @(posedge clk); #1;
    if (s.mem[2] !== 32'h11223344 || srdata !== 32'h11223344)
      $fatal(1, "sync full write: %h %h", s.mem[2], srdata);
    swdata = 32'hAABBCCDD; swstrb = 4'b0010;
    @(posedge clk); #1;
    if (s.mem[2] !== 32'h1122cc44) $fatal(1, "sync byte write: %h", s.mem[2]);

    awvalid = 1; awaddr = 2; awdata = 32'hAABBCCDD; awstrb = 4'b0010;
    @(posedge clk); #1;
    araddr = 2; #1;
    if (a.mem[3] !== 8'hCC || ardata !== 32'h0011cc33) $fatal(1, "async byte write: %h %h", a.mem[3], ardata);

    $display("MEM_VERILOG_TEST_OK");
    $finish;
  end
endmodule
