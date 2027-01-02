// KEEP-LABEL: func.func @rom_keep
// KEEP: pyc.async_mem_nm
// DROP-LABEL: func.func @rom_drop
// DROP-NOT: pyc.async_mem_nm
// Dead-state elimination must keep initialized ROMs even when their read is
// unused, and may drop an uninitialized never-written memory.
module {
  func.func @rom_keep(%clk: !pyc.clock) {
    %false = arith.constant false
    %zero5 = arith.constant 0 : i5
    %zero32 = arith.constant 0 : i32
    %zero4 = arith.constant 0 : i4
    %r = "pyc.async_mem_nm"(%false, %zero5, %false, %zero5, %zero32, %zero4, %clk) {depth = 32, name = "rom_keep", rd_ports = 1, wr_ports = 1, operandSegmentSizes = array<i32: 1, 1, 1, 1, 1, 1, 1>, init = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"} : (i1, i5, i1, i5, i32, i4, !pyc.clock) -> i32
    func.return
  }

  func.func @rom_drop(%clk: !pyc.clock) {
    %false = arith.constant false
    %zero5 = arith.constant 0 : i5
    %zero32 = arith.constant 0 : i32
    %zero4 = arith.constant 0 : i4
    %r = "pyc.async_mem_nm"(%false, %zero5, %false, %zero5, %zero32, %zero4, %clk) {depth = 32, name = "rom_drop", rd_ports = 1, wr_ports = 1, operandSegmentSizes = array<i32: 1, 1, 1, 1, 1, 1, 1>} : (i1, i5, i1, i5, i32, i4, !pyc.clock) -> i32
    func.return
  }
}
