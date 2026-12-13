#include "db/crc32c.h"

namespace db {
namespace {

// 256-entry table, computed once at static-init.
struct Crc32cTable {
  uint32_t entries[256];

  Crc32cTable() {
    // Reflected Castagnoli polynomial. If you change this to 0x1EDC6F41
    // (the non-reflected form), every CRC becomes wrong.
    constexpr uint32_t kPoly = 0x82F63B78u;
    for (uint32_t i = 0; i < 256; ++i) {
      uint32_t c = i;
      for (int j = 0; j < 8; ++j) {
        c = (c & 1u) ? ((c >> 1) ^ kPoly) : (c >> 1);
      }
      entries[i] = c;
    }
  }
};

const Crc32cTable kTable;

}  // namespace

// Cycle Redundancy Check 
uint32_t Crc32c(const char* data, size_t n) {
  // XOR-in: standard CRC-32 family initialization.
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; ++i) {
    uint8_t b = static_cast<uint8_t>(data[i]);
    // Reflected form: shift right, XOR the byte in at the low end.
    crc = kTable.entries[(crc ^ b) & 0xFFu] ^ (crc >> 8);
  }
  // XOR-out: without this, Crc32c("123456789") returns 0x00000000.
  return crc ^ 0xFFFFFFFFu;
}

uint32_t Crc32c(const std::string& s) {
  return Crc32c(s.data(), s.size());
}

}  // namespace db