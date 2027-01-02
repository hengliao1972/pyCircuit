module negedge_reg (
  input  wire       clk,
  input  wire       rst,
  input  wire [7:0] d,
  output reg  [7:0] q
);
  always @(negedge clk) begin
    if (rst) q <= 8'd0;
    else     q <= d;
  end
endmodule
