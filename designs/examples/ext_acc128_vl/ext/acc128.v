// 128-bit registered accumulator step: q <= q + d (sync reset).
module acc128 (
  input  wire         clk,
  input  wire         rst,
  input  wire [127:0] d,
  output reg  [127:0] q
);
  always @(posedge clk) begin
    if (rst) q <= 128'd0;
    else     q <= d;
  end
endmodule
