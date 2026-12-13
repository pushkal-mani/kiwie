#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace db {

// CRC-32C (Castagnoli polynomial, reflected form 0x82F63B78).
// Cycle Redundancy Check 
uint32_t Crc32c(const char* data, size_t n);
uint32_t Crc32c(const std::string& s);

}  // namespace db