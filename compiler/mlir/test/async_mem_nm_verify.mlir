// Positive/negative coverage for pyc.async_mem_nm / pyc.sync_mem_nm init.
module {
  func.func @async_valid(%clk: !pyc.clock, %rv: i1, %ra: i5, %wv: i1, %wa: i5, %wd: i32, %ws: i4) -> (i32, i32) {
    %r0, %r1 = "pyc.async_mem_nm"(%rv, %rv, %ra, %ra, %wv, %wa, %wd, %ws, %clk) {depth = 32, name = "m", rd_ports = 2, wr_ports = 1, operandSegmentSizes = array<i32: 2, 2, 1, 1, 1, 1, 1>, init = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"} : (i1, i1, i5, i5, i1, i5, i32, i4, !pyc.clock) -> (i32, i32)
    func.return %r0, %r1 : i32, i32
  }

  func.func @sync_valid(%clk: !pyc.clock, %rv: i1, %ra: i3, %wv: i1, %wa: i3, %wd: i32, %ws: i4) -> i32 {
    %r = "pyc.sync_mem_nm"(%rv, %ra, %wv, %wa, %wd, %ws, %clk) {depth = 8, name = "s", rd_ports = 1, wr_ports = 1, read_mode = "forward", operandSegmentSizes = array<i32: 1, 1, 1, 1, 1, 1, 1>, init = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"} : (i1, i3, i1, i3, i32, i4, !pyc.clock) -> i32
    func.return %r : i32
  }
}

// -----
module {
  func.func @async_bad_init_len(%clk: !pyc.clock, %rv: i1, %ra: i5, %wv: i1, %wa: i5, %wd: i32, %ws: i4) -> i32 {
    // expected-error@+1 {{init length must be 32 bytes}}
    %r = "pyc.async_mem_nm"(%rv, %ra, %wv, %wa, %wd, %ws, %clk) {depth = 32, name = "m", rd_ports = 1, wr_ports = 1, operandSegmentSizes = array<i32: 1, 1, 1, 1, 1, 1, 1>, init = "00"} : (i1, i5, i1, i5, i32, i4, !pyc.clock) -> i32
    func.return %r : i32
  }
}

// -----
module {
  func.func @async_bad_init_hex(%clk: !pyc.clock, %rv: i1, %ra: i5, %wv: i1, %wa: i5, %wd: i32, %ws: i4) -> i32 {
    // expected-error@+1 {{init must be a non-empty even-length hex string}}
    %r = "pyc.async_mem_nm"(%rv, %ra, %wv, %wa, %wd, %ws, %clk) {depth = 32, name = "m", rd_ports = 1, wr_ports = 1, operandSegmentSizes = array<i32: 1, 1, 1, 1, 1, 1, 1>, init = "0g"} : (i1, i5, i1, i5, i32, i4, !pyc.clock) -> i32
    func.return %r : i32
  }
}

// -----
module {
  func.func @async_zero_reads(%clk: !pyc.clock, %wv: i1, %wa: i5, %wd: i32, %ws: i4) {
    // expected-error@+1 {{attribute 'rd_ports' failed to satisfy constraint}}
    "pyc.async_mem_nm"(%wv, %wa, %wd, %ws, %clk) {depth = 32, name = "m", rd_ports = 0, wr_ports = 1, operandSegmentSizes = array<i32: 0, 0, 1, 1, 1, 1, 1>} : (i1, i5, i32, i4, !pyc.clock) -> ()
    func.return
  }
}

// -----
module {
  func.func @async_zero_writes(%clk: !pyc.clock, %rv: i1, %ra: i5) -> i32 {
    // expected-error@+1 {{attribute 'wr_ports' failed to satisfy constraint}}
    %r = "pyc.async_mem_nm"(%rv, %ra, %clk) {depth = 32, name = "m", rd_ports = 1, wr_ports = 0, operandSegmentSizes = array<i32: 1, 1, 0, 0, 0, 0, 1>} : (i1, i5, !pyc.clock) -> i32
    func.return %r : i32
  }
}

// -----
module {
  func.func @async_bad_width(%clk: !pyc.clock, %rv: i1, %ra: i5, %wv: i1, %wa: i5, %wd: i12, %ws: i2) -> i12 {
    // expected-error@+1 {{byte-addressed data width must be a multiple of 8}}
    %r = "pyc.async_mem_nm"(%rv, %ra, %wv, %wa, %wd, %ws, %clk) {depth = 32, name = "m", rd_ports = 1, wr_ports = 1, operandSegmentSizes = array<i32: 1, 1, 1, 1, 1, 1, 1>} : (i1, i5, i1, i5, i12, i2, !pyc.clock) -> i12
    func.return %r : i12
  }
}
