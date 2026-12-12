#include "db/internal_key.h"

// Byte-format helpers for InternalKey::Encode/Decode.
// Format spec and rationale: docs/components/InternalKey.md

namespace db {
namespace {

// LEB128-style varint: 7 data bits per byte, continuation flag in bit 7.
void PutVarint(std::string* dst, uint64_t value) {
  // 0x80 = 128 = 2^7: the smallest value that does not fit in 7 bits.
  // Condition = "value needs more than 7 bits".
  while (value >= 0x80) {
    // 0x7F = 0b0111_1111: mask to keep the low 7 data bits.
    // 0x80 = 0b1000_0000: set the continuation flag ("more bytes follow").
    dst->push_back(static_cast<char>((value & 0x7F) | 0x80));
    // Drop the 7 bits just written; next 7 bits become the low bits.
    value >>= 7;
  }
  // Final byte: value < 128, fits in 7 bits, high bit already 0 (no flag).
  dst->push_back(static_cast<char>(value));
}

// Fixed 8-byte little-endian encoding: least-significant BYTE first
// (byte order, not bit order — a byte is 8 bits).
// Explicit LE so the on-disk format is identical on any CPU.
void PutFixed64LE(std::string* dst, uint64_t value) {
  for (int i = 0; i < 8; ++i) {
    // Shift byte i to the bottom (8 * i bits, because 1 byte = 8 bits),
    // then mask with 0xFF to keep only that byte.
    // i=0 → no shift, low byte.  i=7 → shift 56 bits, top byte.
    dst->push_back(static_cast<char>((value >> (8 * i)) & 0xFF));
  }
}

// Decode a varint starting at *pos, advancing *pos on success.
bool GetVarint(const std::string& bytes, size_t* pos, uint64_t* out) {
  uint64_t result = 0;
  int shift = 0;
  // shift <= 63: a uint64_t varint is at most 10 bytes; more is corruption.
  while (*pos < bytes.size() && shift <= 63) {
    // uint8_t first: char may be signed; force unsigned 0..255.
    uint8_t byte = static_cast<uint8_t>(bytes[*pos]);
    (*pos)++;
    // Keep 7 data bits, place them at the current bit offset.
    result |= static_cast<uint64_t>(byte & 0x7F) << shift;
    // 0x80 = continuation flag. Clear means "this was the last byte".
    if ((byte & 0x80) == 0) {
      *out = result;
      return true;
    }
    shift += 7;
  }
  return false;
}

bool GetFixed64LE(const std::string& bytes, size_t* pos, uint64_t* out) {
  // Bounds check BEFORE reading: never leave *out partially written on error.
  if (*pos + 8 > bytes.size()) return false;
  uint64_t result = 0;
  for (int i = 0; i < 8; ++i) {
    // Two-step cast: char is signed on most platforms; uint8_t forces
    // unsigned interpretation before widening, preventing sign extension.
    uint8_t b = static_cast<uint8_t>(bytes[*pos + i]);
    result |= static_cast<uint64_t>(b) << (8 * i);
  }
  *pos += 8;
  *out = result;
  return true;
}

}  // namespace

bool InternalKey::operator<(const InternalKey& other) const {
  if (user_key != other.user_key) return user_key < other.user_key;
  // Descending sequence: read path needs newest version first.
  // Rationale: docs/components/InternalKey.md ("Why descending").
  return sequence > other.sequence;
}

std::string InternalKey::Encode() const {
  std::string result;
  PutVarint(&result, user_key.size());        // short keys cost 1 byte
  result.append(user_key);                     // .append handles embedded nulls
  PutFixed64LE(&result, sequence);             // 8-byte LE
  result.push_back(static_cast<char>(type));   // enum class → 1 byte
  return result;
}

bool InternalKey::Decode(const std::string& bytes, InternalKey* out) {
  size_t pos = 0;
  uint64_t key_length = 0;
  if (!GetVarint(bytes, &pos, &key_length)) return false;

  // Bounds check before reading key_length bytes: a corrupt length must
  // not pull the read past the buffer.
  if (key_length > bytes.size() - pos) return false;

  out->user_key.assign(bytes, pos, key_length);
  pos += key_length;

  if (!GetFixed64LE(bytes, &pos, &out->sequence)) return false;
  if (pos >= bytes.size()) return false;

  // Reject unknown type bytes: corruption, not a valid enum.
  uint8_t raw_type = static_cast<uint8_t>(bytes[pos]);
  if (raw_type != static_cast<uint8_t>(ValueType::kTypeValue) &&
      raw_type != static_cast<uint8_t>(ValueType::kTypeDeletion)) {
    return false;
  }
  out->type = static_cast<ValueType>(raw_type);
  pos++;

  return pos == bytes.size();  // trailing bytes = corruption
}

}  // namespace db