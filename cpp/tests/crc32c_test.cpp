#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "db/crc32c.h"

using namespace db;

// Standard check value from the CRC catalogue.
TEST(Crc32c, StandardCheckValue) {
  EXPECT_EQ(Crc32c("123456789", 9), 0xE3069283u);
}

TEST(Crc32c, QuickBrownFox) {
  constexpr char kInput[] = "The quick brown fox jumps over the lazy dog";
  EXPECT_EQ(Crc32c(kInput, sizeof(kInput) - 1), 0x22620404u);
}

TEST(Crc32c, EmptyInput) {
  EXPECT_EQ(Crc32c("", 0), 0x00000000u);
}

TEST(Crc32c, SingleZeroByte) {
  EXPECT_NE(Crc32c("\0", 1), 0u);
  EXPECT_NE(Crc32c("\0", 1), Crc32c("", 0));
}

TEST(Crc32c, StringOverloadMatchesBuffer) {
  const std::string s = "user:42";
  EXPECT_EQ(Crc32c(s), Crc32c(s.data(), s.size()));
}

TEST(Crc32c, HandlesEmbeddedNulls) {
  std::string s;
  s.push_back('a');
  s.push_back('\0');
  s.push_back('b');
  EXPECT_EQ(Crc32c(s), Crc32c(s.data(), s.size()));
  EXPECT_NE(Crc32c(s), Crc32c("ab", 2));
}

TEST(Crc32c, DifferentInputsDifferentCrc) {
  EXPECT_NE(Crc32c("abc", 3), Crc32c("abd", 3));
  EXPECT_NE(Crc32c("ab", 2), Crc32c("ba", 2));
}

TEST(Crc32c, SingleBitFlipChangesCrc) {
  const std::string original = "wal record payload";
  const uint32_t baseline = Crc32c(original);
  for (size_t i = 0; i < original.size(); ++i) {
    for (int bit = 0; bit < 8; ++bit) {
      std::string mutated = original;
      mutated[i] ^= static_cast<char>(1 << bit);
      EXPECT_NE(Crc32c(mutated), baseline)
          << "byte " << i << " bit " << bit;
    }
  }
}