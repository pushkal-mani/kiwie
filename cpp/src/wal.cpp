#include "db/wal.h"

#include <fcntl.h>   // open, O_CREAT, O_WRONLY, O_APPEND
#include <unistd.h>  // write, close, fdatasync/fsync

#include <cerrno>
#include <cstring>
#include <fstream>  // reading the file in RecoverWAL
#include <string>

#include "db/crc32c.h"

namespace db {
namespace {

// Sync a file descriptor for durability.
// Uses fdatasync on Linux/BSD to skip unnecessary metadata flushes (mtime,
// atime). Falls back to fsync on macOS where fdatasync is not in <unistd.h>.
// LevelDB and RocksDB use the same platform split.
#ifdef __APPLE__
inline int SyncToDisk(int fd) { return ::fsync(fd); }
#else
inline int SyncToDisk(int fd) { return ::fdatasync(fd); }
#endif

constexpr size_t kHeaderSize = 13;
// Fixed header size, in BYTES: magic(4) + crc(4) + length(4) + type(1) = 13

constexpr uint32_t kMaxRecordLength = 16u << 20;
// shifting left by n bits (x << n) multiplies x by 2^n : 16 * 2^20 = 16,777,216 bytes = 16 MiB

constexpr size_t kMaxClientIdLength = 64;
constexpr size_t kMaxKeyLength = 4096;
constexpr size_t kMaxValueLength = 1u << 20;  // 1 MiB
constexpr char kMagic[4] = {'W', 'P', 'L', '1'};
// First 4 bytes of every WAL record on disk. Identifies the file as a WAL record stream, detects
// misaligned reads, and carries a version ("1") so a future format bump reads "WPL2" and refuses
// "WPL1" files.

// Write `v` as 4 bytes, least-significant byte first, at the end of *dst.
// Example: v = 0x01020304  ->  bytes  04 03 02 01
//          v = 0x0000002A  ->  bytes  2A 00 00 00

// Write `v` as 2 bytes, low byte first.
void PutFixed16LE(std::string* dst, uint16_t v) {
  dst->push_back(static_cast<char>(v & 0xFF));  // keep the low 8 bits of v (& with 1111 1111 )
  dst->push_back(static_cast<char>((v >> 8) & 0xFF));
}

// Write `v` as 4 bytes, low byte first.
void PutFixed32LE(std::string* dst, uint32_t v) {
  dst->push_back(static_cast<char>(v & 0xFF));  // keep the low 8 bits of v (& with 1111 1111 )
  dst->push_back(static_cast<char>((v >> 8) & 0xFF));  // next 8 bits
  dst->push_back(static_cast<char>((v >> 16) & 0xFF));
  dst->push_back(static_cast<char>((v >> 24) & 0xFF));
}

// Write `v` as 8 bytes, low byte first.
void PutFixed64LE(std::string* dst, uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    dst->push_back(static_cast<char>((v >> (8 * i)) & 0xFF));
  }
}

// Little-endian readers =
//
// Convention for all Get*LE:
//   - *pos is a BYTE offset into `s`,
//   - On success: *out gets the assembled value, *pos advances by N bytes.
//   - The two-step cast static_cast<uint8_t>(s[...]) is required: `char`
//     is signed on most platforms; widening directly sign-extends bytes
//     >= 0x80 into the top of the integer. uint8_t first forces unsigned.

// Read 2 LE bytes -> uint16_t. Advance *pos by 2.
bool GetFixed16LE(const std::string& s, size_t* pos, uint16_t* out) {
  if (*pos + 2 > s.size()) return false;
  uint16_t r = 0;
  // byte 0 -> bits 0..7 (no shift)
  // take 1s and put them into r; leave the rest of r alone.
  r |= static_cast<uint16_t>(static_cast<uint8_t>(s[*pos + 0]));
  // byte 1 -> bits 8..15
  // take 1s and put them into r; leave the rest of r alone.
  r |= static_cast<uint16_t>(static_cast<uint8_t>(s[*pos + 1])) << 8;
  *pos += 2;
  *out = r;
  return true;
}

// Read 4 little-endian bytes from `s` starting at *pos, assemble into *out,
// and advance *pos by 4. Returns false (and leaves *out / *pos untouched)
// if fewer than 4 bytes remain.
bool GetFixed32LE(const std::string& s, size_t* pos, uint32_t* out) {
  if (*pos + 4 > s.size()) return false;  // bounds check first

  uint32_t r = 0;

  // For i in 0..3: extract byte i (unsigned), shift it to bit position 8*i,
  // Cast to uint32_t BEFORE the shift — otherwise `byte` is promoted to
  // `int` and the shift happens on 32-bit int (safe for i<4, but fragile;
  // always cast to the destination width first).
  for (int i = 0; i < 4; ++i) {
    uint8_t byte = static_cast<uint8_t>(s[*pos + i]);
    // take 1s and put them into r; leave the rest of r alone.
    r |= static_cast<uint32_t>(byte) << (8 * i);
  }

  *pos += 4;  // 4 bytes consumed -> advance the BYTE cursor by 4
  *out = r;
  return true;
}

// Read 8 LE bytes -> uint64_t. Advance *pos by 8.
bool GetFixed64LE(const std::string& s, size_t* pos, uint64_t* out) {
  if (*pos + 8 > s.size()) return false;  // bounds check first

  uint64_t r = 0;

  for (int i = 0; i < 8; ++i) {
    uint8_t byte = static_cast<uint8_t>(s[*pos + i]);
    // take 1s and put them into r; leave the rest of r alone.
    r |= static_cast<uint64_t>(byte) << (8 * i);
  }

  *pos += 8;
  *out = r;
  return true;
}

// raft_index      8 bytes   LE uint64
// client_id_len   2 bytes   LE uint16
// client_id       N bytes   raw
// client_seq      8 bytes   LE uint64
// command_type    1 byte    0x01 PUT, 0x02 DELETE
// key_len         4 bytes   LE uint32
// key             K bytes   raw
// value_len       4 bytes   LE uint32
// value           V bytes   raw
// kRaftApply: full layout
// kRaftNoop : 8-byte raft_index only

std::string EncodePayload(const WalRecord& record) {
  std::string payload;
  if (record.type == WalRecordType::kRaftNoop) {
    PutFixed64LE(&payload, record.raft_index);
    return payload;
  }

  // kRaftApply
  PutFixed64LE(&payload, record.raft_index);
  PutFixed16LE(&payload, static_cast<uint16_t>(record.client_id.size()));
  payload.append(record.client_id);
  PutFixed64LE(&payload, record.client_seq);
  payload.push_back(static_cast<char>(record.command_type));
  PutFixed32LE(&payload, static_cast<uint32_t>(record.key.size()));
  payload.append(record.key);
  PutFixed32LE(&payload, static_cast<uint32_t>(record.value.size()));
  payload.append(record.value);

  return payload;
}

bool DecodePayload(WalRecordType type, const std::string& payload, WalRecord* out) {
  size_t pos = 0;
  out->type = type;

  // kRaftNoop: payload is exactly 8 bytes — the raft_index.
  if (type == WalRecordType::kRaftNoop) {
    if (payload.size() != 8) return false;
    return GetFixed64LE(payload, &pos, &out->raft_index);
  }

  // kRaftApply: read every field in the same order EncodePayload wrote them.
  if (!GetFixed64LE(payload, &pos, &out->raft_index)) return false;

  uint16_t client_id_len = 0;
  if (!GetFixed16LE(payload, &pos, &client_id_len)) return false;

  // Bounds: cid_len must fit in the remaining payload and within the limit.
  if (client_id_len > kMaxClientIdLength || pos + client_id_len > payload.size()) return false;

  out->client_id.assign(payload, pos, client_id_len);
  pos += client_id_len;

  if (!GetFixed64LE(payload, &pos, &out->client_seq)) return false;

  if (pos >= payload.size()) return false;

  out->command_type = static_cast<uint8_t>(payload[pos]);
  pos += 1;

  uint32_t key_len = 0;
  if (!GetFixed32LE(payload, &pos, &key_len)) return false;
  if (key_len > kMaxKeyLength || pos + key_len > payload.size()) return false;

  out->key.assign(payload, pos, key_len);
  pos += key_len;

  uint32_t value_len = 0;
  if (!GetFixed32LE(payload, &pos, &value_len)) return false;
  if (value_len > kMaxValueLength || pos + value_len > payload.size()) return false;

  out->value.assign(payload, pos, value_len);
  pos += value_len;

  // Trailing bytes after all fields = corruption.
  return pos == payload.size();
}

// Parse the log number out of a path like "/db/wal-000042.log".
// Returns true and sets *out = 42 on success. Returns false if the
// filename does not match "wal-<6-digits>.log"

bool ParseLogNumber(const std::string& path, uint64_t* out) {
  // 1. Extract just the filename (strip directory prefix).
  size_t slash = path.find_last_of('/');
  std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);

  // 2. Must start with "wal-" and end with ".log".
  const std::string prefix = "wal-";
  const std::string suffix = ".log";

  if (name.size() != prefix.size() + 6 + suffix.size()) return false;
  if (!name.starts_with(prefix)) return false;
  if (!name.ends_with(suffix)) return false;

  // 3. Middle 6 chars must all be ASCII digits.
  uint64_t n = 0;
  for (size_t i = prefix.size(); i < prefix.size() + 6; ++i) {
    char c = name[i];
    if (c < '0' || c > '9') return false;
    n = n * 10 + static_cast<uint64_t>(c - '0');
  }

  *out = n;
  return true;
}
}  // namespace

WALWriter::~WALWriter() {
  if (fd_ >= 0) {
    ::close(fd_);
  }
}

Status WALWriter::Sync() {
  if (SyncToDisk(fd_) != 0) {
    return Error{ErrorCode::kIOError, std::strerror(errno)};
  }
  return {};
}

Result<std::unique_ptr<WALWriter>> WALWriter::Open(const std::string& path) {
  uint64_t log_number = 0;
  if (!ParseLogNumber(path, &log_number)) {
    return Error{ErrorCode::kInvalidArgument, "invalid WAL filename: " + path};
  }

  int fd = ::open(path.c_str(), O_CREAT | O_WRONLY | O_APPEND, 0644);
  if (fd < 0) {
    return Error{ErrorCode::kIOError, "open(" + path + ") failed: " + std::strerror(errno)};
  }

  // Private constructor — must use `new`, not `make_unique`.
  std::unique_ptr<WALWriter> w(new WALWriter());
  w->fd_ = fd;
  w->log_number_ = log_number;
  w->path_ = path;

  return w;
}

Status WALWriter::Append(const WalRecord& record) {
  if (record.type != WalRecordType::kRaftApply && record.type != WalRecordType::kRaftNoop) {
    return Error{ErrorCode::kInvalidArgument, "invalid record type"};
  }

  if (record.type == WalRecordType::kRaftApply) {
    // check field limits
    if (record.client_id.size() > kMaxClientIdLength)
      return Error{ErrorCode::kInvalidArgument, "invalid clientid length"};
    if (record.key.size() > kMaxKeyLength)
      return Error{ErrorCode::kInvalidArgument, "invalid key length"};
    if (record.value.size() > kMaxValueLength)
      return Error{ErrorCode::kInvalidArgument, "invalid value length"};
  }

  std::string payload = EncodePayload(record);

  // Preparing buffer to write
  // offset 0..3    magic            (kMagic, 4 bytes)
  // offset 4..7    crc32c           (placeholder — filled in step 5)
  // offset 8..11   length           (payload size, LE uint32)
  // offset 12      type             (1 byte)
  // offset 13..    payload          (N bytes)

  std::string buffer;
  buffer.reserve(kHeaderSize + payload.size());  // pre allocate bytes before assigning.
  buffer.append(kMagic, 4);                      // bytes 0..3
  buffer.append(4, '\0');                        // bytes 4..7: CRC placeholder (4 zero bytes)

  PutFixed32LE(&buffer, static_cast<uint32_t>(payload.size()));  // bytes 8..11
  // safe: bounded by kMaxRecordLength

  buffer.push_back(static_cast<char>(record.type));
  buffer.append(payload);

  uint32_t crc = Crc32c(buffer.data() + 8, buffer.size() - 8);
  // crc doesn't need to be on magic number and itself.

  // setting up crc bytes.
  buffer[4] = static_cast<char>(crc & 0xFF);
  buffer[5] = static_cast<char>((crc >> 8) & 0xFF);
  buffer[6] = static_cast<char>((crc >> 16) & 0xFF);
  buffer[7] = static_cast<char>((crc >> 24) & 0xFF);

  const char* p = buffer.data();
  size_t remaining = buffer.size();

  while (remaining > 0) {
    ssize_t n = ::write(fd_, p, remaining);

    if (n < 0) {
      if (errno == EINTR) continue;  // signal - retry
      return Error{ErrorCode::kIOError, "write failed: " + std::string(std::strerror(errno))};
    }

    p += n;                               // advance pointer
    remaining -= static_cast<size_t>(n);  // shrink remaining
  }

  if (SyncToDisk(fd_) != 0) {
    return Error{ErrorCode::kIOError, "fdatasync failed: " + std::string(std::strerror(errno))};
  }

  offset_ += buffer.size();
  return {};
}

Status RecoverWAL(const std::string& path, std::vector<WalRecord>* out_records,
                  uint64_t* out_last_valid_offset) {
  // 1. Read the whole file into memory.
  // Why whole file: recovery files are bounded by kMaxRecordLength × N
  // records; for this scope, the file fits in memory.

  std::ifstream in(path, std::ios::binary);

  if (!in) {
    return Error{ErrorCode::kIOError, "open(" + path + ") failed: " + std::strerror(errno)};
  }

  // istreambuf_iterator reads the entire file into the string in one go.
  // Equivalent to: in.read(...) with a size — but the iterator form does
  // not require knowing the size in advance.

  std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

  // 2. Loop over records. pos is the byte offset of the record being parsed (0 on the first
  // record).

  size_t pos = 0;

  while (pos < data.size()) {
    if (data.size() - pos < kHeaderSize) break;  // incomplete record , discard.
    if (data.compare(pos, 4, kMagic) != 0)       // this is not wal record (magic bytes)
      return Error{ErrorCode::kCorruption, "bad magic at offset " + std::to_string(pos)};

    uint32_t length = 0;
    size_t length_pos = pos + 8;
    GetFixed32LE(data, &length_pos, &length);

    if (length > kMaxRecordLength) {
      return Error{ErrorCode::kCorruption,
                   "length > kMaxRecordLength at offset " + std::to_string(pos)};
    }

    // data left should be payload + header .
    if (data.size() - pos < kHeaderSize + length) break;

    uint32_t stored_crc = 0;
    size_t crc_pos = pos + 4;
    GetFixed32LE(data, &crc_pos, &stored_crc);
    uint32_t computed_crc = Crc32c(data.data() + pos + 8, 5 + length);

    if (stored_crc != computed_crc) {
      return Error{ErrorCode::kCorruption, "crc mismatch at offset " + std::to_string(pos)};
    }

    // Type byte at pos + 12. Must be 0x01 (kRaftApply) or 0x02 (kRaftNoop)

    uint8_t raw_type = static_cast<uint8_t>(data[pos + 12]);
    WalRecordType type;

    if (raw_type == static_cast<uint8_t>(WalRecordType::kRaftApply)) {
      type = WalRecordType::kRaftApply;
    } else if (raw_type == static_cast<uint8_t>(WalRecordType::kRaftNoop)) {
      type = WalRecordType::kRaftNoop;
    } else {
      return Error{ErrorCode::kCorruption, "unknown type byte at offset " + std::to_string(pos)};
    }

    // Decode the payload. substr copies length bytes starting at pos + 13 (right after the 13-byte
    // header). DecodePayload checks field order and bounds; false = corruption.
    WalRecord recovered_record;
    std::string payload = data.substr(pos + 13, length);
    if (!DecodePayload(type, payload, &recovered_record)) {
      return Error{ErrorCode::kCorruption,
                   "payload decode failed at offset " + std::to_string(pos)};
    }

    // Record is valid — append to result and advance.
    out_records->push_back(std::move(recovered_record));

    // Advance by the full record: header (13) + payload (length).
    pos += kHeaderSize + length;
  }

  *out_last_valid_offset = pos;
  return {};
}
}  // namespace db
