#pragma once

namespace pyc::cpp {

struct ClockDomain {
  bool clk = false;
  bool rst = false;
};

struct ChildAccess {
  template <typename T> static void tick(T &child) {
    child.tick_sample();
    child.tick_commit();
  }
  template <typename T> static void tick_fall(T &child) { child.tick_fall(); }
};

} // namespace pyc::cpp

