// Eight FP16 products summed exactly. A sizing sketch with five register stages.
module fpmul(input clk, input [15:0] a, b, output reg signed [81:0] p);
  wire [4:0] ea=a[14:10], eb=b[14:10];
  reg [21:0] m; reg [5:0] sh; reg s;
  wire [80:0] mag = {59'b0,m} << sh;
  always @(posedge clk) begin
    m <= {|ea,a[9:0]} * {|eb,b[9:0]};
    sh <= (ea==0?5'd0:ea-5'd1) + (eb==0?6'd0:{1'b0,eb}-6'd1);
    s <= a[15]^b[15];
    p <= s ? -{1'b0,mag} : {1'b0,mag};
  end
endmodule
module lane(input clk, input [127:0] a, b, output reg signed [84:0] sum);
  reg [127:0] ra, rb;
  wire signed [81:0] p [7:0];
  reg signed [82:0] s2 [3:0]; reg signed [83:0] s4 [1:0];
  genvar g; generate for (g=0; g<8; g=g+1) fpmul u(clk,ra[16*g+:16],rb[16*g+:16],p[g]); endgenerate
  integer i;
  always @(posedge clk) begin
    ra <= a; rb <= b;
    for (i=0;i<4;i=i+1) s2[i] <= p[2*i]+p[2*i+1];
    for (i=0;i<2;i=i+1) s4[i] <= s2[2*i]+s2[2*i+1];
    sum <= s4[0]+s4[1];
  end
endmodule
