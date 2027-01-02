#include MODEL_HEADER

#include <cstdint>
#include <iostream>

// Independent reference for the same expressions, including the boundary
// shapes that must not be rewritten.
int main() {
  pyc::gen::expr_simplify_model model;
  std::uint64_t checksum = 0;
  for (unsigned a = 0; a < 16; ++a) {
    for (unsigned b = 0; b < 8; ++b) {
      for (unsigned x = 0; x < 256; ++x) {
        std::uint64_t expected = 0;
        auto put = [&](std::uint64_t v, unsigned w) {
          expected = (expected << w) | (v & ((std::uint64_t{1} << w) - 1));
        };
        const std::uint8_t xv = static_cast<std::uint8_t>(x);
        put(a == 0, 1);
        put(a == 5, 1);
        put(a == 15, 1);
        put(0, 1);
        put(a == 0, 1);
        put(a == 5, 1);
        put(b == 0, 1);
        put(b == 7, 1);
        put(0, 1);
        put((xv >> 3) & 7u, 3);
        put((xv >> 1) & 15u, 4);
        put((xv >> 1) & 3u, 2);
        put(0, 2);
        put((xv >> 4) & 3u, 2);
        put((xv >> 1) & 3u, 2);
        put(0, 2);
        put((xv >> 1) & 3u, 2);
        put((xv & 1u) << 1, 2);
        put(a == 2 || a == 3, 1);
        put(a == 5, 1);
        put((a == 3 ? 1u : 0u) | (a == 4 ? 2u : 0u), 2);
        const std::uint8_t shifted = static_cast<std::uint8_t>(x << a);
        put((shifted >> 2) & 1u, 1);
        put(((xv >> 7) & 1u) | ((xv & 1u) << 1), 2);
        put((xv >> 2) & 1u, 2);

        model.a = pyc::cpp::Wire<4>(a);
        model.b = pyc::cpp::Wire<3>(b);
        model.x = pyc::cpp::Wire<8>(x);
        model.eval();
        if (model.out.value() != expected) {
          std::cout << "mismatch a=" << a << " b=" << b << " x=" << x
                    << " got=0x" << std::hex << model.out.value()
                    << " expected=0x" << expected << "\n";
          return 1;
        }
        checksum = checksum * 131u + expected;
      }
    }
  }
  std::cout << "vectors=" << (16u * 8u * 256u) << " checksum=" << checksum << "\n";
  return 0;
}
