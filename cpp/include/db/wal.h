#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "db/status.h"

namespace db {
enum class WalRecordType : uint8_t {
  kRaftApply = 0x01,
  kRaftNoop = 0x02,
};

//   One WAL record. Field meanings depend on `type`:
//   kRaftApply : all fields populated; payload = the committed Raft command
//   kRaftNoop  : raft_index only; payload = just raft_index (8 bytes LE)

struct WalRecord {
  WalRecordType type;
  uint64_t raft_index = 0;
  std::string client_id;
  uint64_t client_seq = 0;
  uint8_t command_type = 0;  // 0x01 PUT, 0x02 DELETE
  std::string key;
  std::string value;
};

class WALWriter {
 public:
  // Opens (creating if absent) the WAL at `path`. The filename must be
  // "wal-<6-digit-zero-padded-log_number>.log"; the number is parsed and
  // returned by log_number(). A path that does not match the pattern
  // returns kInvalidArgument.
  static Result<std::unique_ptr<WALWriter>> Open(const std::string& path);
  ~WALWriter();

  WALWriter(const WALWriter&) = delete;
  WALWriter& operator=(const WALWriter&) = delete;

  // Encode the record, write it in one logical unit (looping on partial
  // write(2) returns), then fdatasync(fd). Returns:
  //   kOk              on success — record is durable
  //   kInvalidArgument if a field exceeds its limit
  //                    (client_id > 64 B, key > 4 KiB, value > 1 MiB)
  //   kIOError         if write(2) or fdatasync(2) fails
  Status Append(const WalRecord&);

  // fdatasync without appending. Used for batching if added later.
  Status Sync();

  uint64_t log_number() const { return log_number_; }

 private:
  WALWriter() = default;
  int fd_ = -1;
  uint64_t log_number_ = 0;
  std::string path_;
  uint64_t offset_ = 0;
};

// Recovery for a single WAL file. Reads records sequentially until
// either the file ends or a record boundary cannot be completed.
//
// Return contract:
//   kOk        — every complete record was decoded; *out_last_valid_offset
//                is the offset just past the last complete record (== file
//                size when there is no incomplete tail).
//   kCorruption — a complete record failed validation (bad magic, bad CRC,
//                 length > 16 MiB, unknown type, decode failure). Caller
//                 must refuse to open — silent skipping is forbidden.
Status RecoverWAL(const std::string& path, std::vector<WalRecord>* out_records,
                  uint64_t* out_last_valid_offset);

}  // namespace db