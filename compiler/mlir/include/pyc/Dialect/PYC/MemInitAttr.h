// Optional static-initialization payload shared by pyc memory ops.
//
// The attribute value is a lowercase/uppercase hex byte string in address
// order: byte 0 is the first two characters and lives at address 0.  Emitters
// reverse the byte pairs when they need a packed Verilog literal.
#pragma once

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <optional>
#include <string>

namespace pyc {

inline std::optional<llvm::SmallVector<std::uint8_t, 32>>
decodeMemInitBytes(llvm::StringRef hex) {
  if (hex.empty() || (hex.size() % 2) != 0)
    return std::nullopt;
  llvm::SmallVector<std::uint8_t, 32> bytes;
  bytes.reserve(hex.size() / 2);
  for (std::size_t i = 0; i < hex.size(); i += 2) {
    int hi = llvm::hexDigitValue(hex[i]);
    int lo = llvm::hexDigitValue(hex[i + 1]);
    if (hi < 0 || lo < 0)
      return std::nullopt;
    bytes.push_back(static_cast<std::uint8_t>((hi << 4) | lo));
  }
  return bytes;
}

// Reverse the byte pairs so the result can be pasted into a packed Verilog
// literal: the last address byte becomes the most-significant byte.
inline std::string reverseHexBytePairs(llvm::StringRef hex) {
  std::string out;
  out.reserve(hex.size());
  for (std::size_t i = hex.size(); i >= 2; i -= 2) {
    out.push_back(hex[i - 2]);
    out.push_back(hex[i - 1]);
  }
  return out;
}

} // namespace pyc
