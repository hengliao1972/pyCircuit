#include <cstdio>
#include "pyc_ops.hpp"

using namespace pyc::cpp;

static int failures = 0;

static void expect_words(const char *name, const Wire<128> &w,
                         std::uint64_t lo, std::uint64_t hi) {
  if (w.word(0) != lo || w.word(1) != hi) {
    std::printf("FAIL %s: got hi=%016llx lo=%016llx, exp hi=%016llx lo=%016llx\n",
                name, static_cast<unsigned long long>(w.word(1)),
                static_cast<unsigned long long>(w.word(0)),
                static_cast<unsigned long long>(hi),
                static_cast<unsigned long long>(lo));
    failures++;
  }
}

int main() {
  // sign bit at word top
  expect_words("sext<128,64>(INT64_MIN)", sext<128, 64>(Wire<64>{0x8000000000000000ull}),
               0x8000000000000000ull, 0xFFFFFFFFFFFFFFFFull);
  expect_words("sext<128,64>(INT64_MAX)", sext<128, 64>(Wire<64>{0x7FFFFFFFFFFFFFFFull}),
               0x7FFFFFFFFFFFFFFFull, 0x0ull);
  expect_words("sext<128,64>(-1)", sext<128, 64>(Wire<64>{0xFFFFFFFFFFFFFFFFull}),
               0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFFull);
  expect_words("sext<128,37>(-1)", sext<128, 37>(Wire<37>{(1ull << 37) - 1}),
               0xFFFFFFFFFFFFFFFFull, 0xFFFFFFFFFFFFFFFFull);
  expect_words("sext<128,37>(min)", sext<128, 37>(Wire<37>{1ull << 36}),
               0xFFFFFFF000000000ull, 0xFFFFFFFFFFFFFFFFull);
  Wire<64> v{0xDEADBEEFCAFEBABEull};
  if (sext<64, 64>(v).value() != v.value()) {
    std::printf("FAIL sext<64,64> identity\n");
    failures++;
  }
  if (extract<64, 128>(sext<128, 64>(v), 0u).value() != v.value()) {
    std::printf("FAIL extract round-trip\n");
    failures++;
  }
  if (failures == 0)
    std::printf("OK\n");
  return failures == 0 ? 0 : 1;
}
