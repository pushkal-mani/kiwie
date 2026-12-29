#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "db/wal.h"

using namespace db;
namespace fs = std::filesystem;

// Unique temp dir per test; cleaned up on scope exit.
class TmpDir {
 public:
  TmpDir() {
    static std::mt19937 rng(
        static_cast<unsigned>(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    path_ = fs::temp_directory_path() / ("wal_test_" + std::to_string(rng()));
    fs::create_directories(path_);
  }
  ~TmpDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  std::string File(const std::string& name) const {
    return (path_ / name).string();
  }

 private:
  fs::path path_;
};

// A well-formed record with distinct values in every field.
WalRecord MakeSampleRecord(uint64_t raft_index = 42) {
  WalRecord rec;
  rec.type = WalRecordType::kRaftApply;
  rec.raft_index = raft_index;
  rec.client_id = "client-A";
  rec.client_seq = raft_index;
  rec.command_type = 1;  // PUT
  rec.key = "user:" + std::to_string(raft_index);
  rec.value = "value-" + std::to_string(raft_index);
  return rec;
}

// ---------------------------------------------------------------------------
// Open / filename parsing
// ---------------------------------------------------------------------------

TEST(Wal, OpenCreatesFileAndParsesLogNumber) {
  TmpDir dir;
  auto path = dir.File("wal-000042.log");
  {
    auto r = WALWriter::Open(path);
    ASSERT_TRUE(r.ok()) << r.error().message;
    EXPECT_EQ(r.value()->log_number(), 42u);
  }
  EXPECT_TRUE(fs::exists(path));
}

TEST(Wal, OpenRejectsInvalidFilename) {
  TmpDir dir;
  auto r = WALWriter::Open(dir.File("not-a-wal.log"));
  EXPECT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

// ---------------------------------------------------------------------------
// Round-trip: append and recover
// ---------------------------------------------------------------------------

TEST(Wal, AppendAndRecoverAllFields) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  WalRecord orig = MakeSampleRecord(42);
  {
    auto w = WALWriter::Open(path);
    ASSERT_TRUE(w.ok());
    ASSERT_TRUE(w.value()->Append(orig).ok());
  }

  std::vector<WalRecord> recovered;
  uint64_t last_offset = 0;
  auto r = RecoverWAL(path, &recovered, &last_offset);
  ASSERT_TRUE(r.ok()) << r.error().message;

  ASSERT_EQ(recovered.size(), 1u);
  const auto& rec = recovered[0];
  EXPECT_EQ(rec.type, WalRecordType::kRaftApply);
  EXPECT_EQ(rec.raft_index, 42u);
  EXPECT_EQ(rec.client_id, "client-A");
  EXPECT_EQ(rec.client_seq, 42u);
  EXPECT_EQ(rec.command_type, 1);
  EXPECT_EQ(rec.key, "user:42");
  EXPECT_EQ(rec.value, "value-42");
}

TEST(Wal, MultipleRecordsRecoverInOrder) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  {
    auto w = WALWriter::Open(path);
    ASSERT_TRUE(w.ok());
    for (uint64_t i = 1; i <= 10; ++i) {
      ASSERT_TRUE(w.value()->Append(MakeSampleRecord(i)).ok());
    }
  }

  std::vector<WalRecord> recovered;
  uint64_t last_offset = 0;
  ASSERT_TRUE(RecoverWAL(path, &recovered, &last_offset).ok());
  ASSERT_EQ(recovered.size(), 10u);
  for (uint64_t i = 1; i <= 10; ++i) {
    EXPECT_EQ(recovered[i - 1].raft_index, i);
  }
}

TEST(Wal, NoopRecordRoundTrip) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  WalRecord rec;
  rec.type = WalRecordType::kRaftNoop;
  rec.raft_index = 99;

  {
    auto w = WALWriter::Open(path);
    ASSERT_TRUE(w.ok());
    ASSERT_TRUE(w.value()->Append(rec).ok());
  }

  std::vector<WalRecord> recovered;
  uint64_t last_offset = 0;
  ASSERT_TRUE(RecoverWAL(path, &recovered, &last_offset).ok());
  ASSERT_EQ(recovered.size(), 1u);
  EXPECT_EQ(recovered[0].type, WalRecordType::kRaftNoop);
  EXPECT_EQ(recovered[0].raft_index, 99u);
}

// ---------------------------------------------------------------------------
// Recovery: empty file and incomplete tail
// ---------------------------------------------------------------------------

TEST(Wal, RecoverEmptyFile) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");
  { std::ofstream f(path, std::ios::binary); }

  std::vector<WalRecord> recovered;
  uint64_t last_offset = 999;
  auto r = RecoverWAL(path, &recovered, &last_offset);
  ASSERT_TRUE(r.ok());
  EXPECT_TRUE(recovered.empty());
  EXPECT_EQ(last_offset, 0u);
}

TEST(Wal, RecoverIncompleteTailAtEveryByteBoundary) {
  // Truncate a single valid record at every byte position from 0 up to
  // (but not including) the full size. Every truncation must be treated
  // as an incomplete tail: OK, zero records recovered. The full-size file
  // must recover the record.
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  WalRecord rec = MakeSampleRecord(1);
  {
    auto w = WALWriter::Open(path);
    ASSERT_TRUE(w.ok());
    ASSERT_TRUE(w.value()->Append(rec).ok());
  }

  std::string full;
  {
    std::ifstream f(path, std::ios::binary);
    full.assign((std::istreambuf_iterator<char>(f)),
                std::istreambuf_iterator<char>());
  }
  ASSERT_GT(full.size(), 13u);  // at least a header plus some payload

  for (size_t cut = 0; cut < full.size(); ++cut) {
    {
      std::ofstream f(path, std::ios::binary | std::ios::trunc);
      if (cut > 0) f.write(full.data(), static_cast<std::streamsize>(cut));
    }
    std::vector<WalRecord> recovered;
    uint64_t last_offset = 0;
    auto r = RecoverWAL(path, &recovered, &last_offset);
    EXPECT_TRUE(r.ok()) << "cut=" << cut << " err=" << r.error().message;
    EXPECT_TRUE(recovered.empty()) << "cut=" << cut;
    EXPECT_EQ(last_offset, 0u) << "cut=" << cut;
  }

  // Full file recovers one record.
  {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(full.data(), static_cast<std::streamsize>(full.size()));
  }
  std::vector<WalRecord> recovered;
  uint64_t last_offset = 0;
  ASSERT_TRUE(RecoverWAL(path, &recovered, &last_offset).ok());
  ASSERT_EQ(recovered.size(), 1u);
}

// ---------------------------------------------------------------------------
// Recovery: corruption (complete record with a bad field)
// ---------------------------------------------------------------------------

TEST(Wal, RecoverBadMagicIsCorruption) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  {
    auto w = WALWriter::Open(path);
    ASSERT_TRUE(w.ok());
    ASSERT_TRUE(w.value()->Append(MakeSampleRecord(1)).ok());
  }

  std::string full;
  {
    std::ifstream f(path, std::ios::binary);
    full.assign((std::istreambuf_iterator<char>(f)),
                std::istreambuf_iterator<char>());
  }
  full[0] = 'X';  // corrupt the magic byte
  {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(full.data(), static_cast<std::streamsize>(full.size()));
  }

  std::vector<WalRecord> recovered;
  uint64_t last_offset = 0;
  auto r = RecoverWAL(path, &recovered, &last_offset);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kCorruption);
}

TEST(Wal, RecoverBadCrcIsCorruption) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  {
    auto w = WALWriter::Open(path);
    ASSERT_TRUE(w.ok());
    ASSERT_TRUE(w.value()->Append(MakeSampleRecord(1)).ok());
  }

  std::string full;
  {
    std::ifstream f(path, std::ios::binary);
    full.assign((std::istreambuf_iterator<char>(f)),
                std::istreambuf_iterator<char>());
  }
  full[full.size() - 1] ^= 0x01;  // flip one bit in the payload
  {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(full.data(), static_cast<std::streamsize>(full.size()));
  }

  std::vector<WalRecord> recovered;
  uint64_t last_offset = 0;
  auto r = RecoverWAL(path, &recovered, &last_offset);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kCorruption);
}

TEST(Wal, RecoverBadCrcAfterValidRecordsIsCorruption) {
  // Corruption in the middle of the file must fail the whole recovery,
  // not just truncate at the corrupt record.
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  {
    auto w = WALWriter::Open(path);
    ASSERT_TRUE(w.ok());
    for (uint64_t i = 1; i <= 3; ++i) {
      ASSERT_TRUE(w.value()->Append(MakeSampleRecord(i)).ok());
    }
  }

  std::string full;
  {
    std::ifstream f(path, std::ios::binary);
    full.assign((std::istreambuf_iterator<char>(f)),
                std::istreambuf_iterator<char>());
  }
  full[full.size() - 1] ^= 0x01;  // flip last byte of the last record
  {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(full.data(), static_cast<std::streamsize>(full.size()));
  }

  std::vector<WalRecord> recovered;
  uint64_t last_offset = 0;
  auto r = RecoverWAL(path, &recovered, &last_offset);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kCorruption);
}

TEST(Wal, RecoverLengthTooLargeIsCorruption) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  {
    auto w = WALWriter::Open(path);
    ASSERT_TRUE(w.ok());
    ASSERT_TRUE(w.value()->Append(MakeSampleRecord(1)).ok());
  }

  std::string full;
  {
    std::ifstream f(path, std::ios::binary);
    full.assign((std::istreambuf_iterator<char>(f)),
                std::istreambuf_iterator<char>());
  }
  // Overwrite length field (bytes 8..11) with 0xFFFFFFFF (4 GiB).
  full[8] = '\xFF';
  full[9] = '\xFF';
  full[10] = '\xFF';
  full[11] = '\xFF';
  {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(full.data(), static_cast<std::streamsize>(full.size()));
  }

  std::vector<WalRecord> recovered;
  uint64_t last_offset = 0;
  auto r = RecoverWAL(path, &recovered, &last_offset);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kCorruption);
}

// ---------------------------------------------------------------------------
// Limits enforced at append
// ---------------------------------------------------------------------------

TEST(Wal, AppendRejectsClientIdOver64Bytes) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  WalRecord rec = MakeSampleRecord(1);
  rec.client_id = std::string(65, 'a');

  auto w = WALWriter::Open(path);
  ASSERT_TRUE(w.ok());
  auto r = w.value()->Append(rec);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

TEST(Wal, AppendRejectsKeyOver4KiB) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  WalRecord rec = MakeSampleRecord(1);
  rec.key = std::string(4097, 'k');

  auto w = WALWriter::Open(path);
  ASSERT_TRUE(w.ok());
  auto r = w.value()->Append(rec);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

TEST(Wal, AppendRejectsValueOver1MiB) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  WalRecord rec = MakeSampleRecord(1);
  rec.value = std::string((1u << 20) + 1, 'v');

  auto w = WALWriter::Open(path);
  ASSERT_TRUE(w.ok());
  auto r = w.value()->Append(rec);
  ASSERT_FALSE(r.ok());
  EXPECT_EQ(r.error().code, ErrorCode::kInvalidArgument);
}

// ---------------------------------------------------------------------------
// Reopen: append continues where the previous writer stopped
// ---------------------------------------------------------------------------

TEST(Wal, ReopenAndAppendContinuesSequence) {
  TmpDir dir;
  auto path = dir.File("wal-000001.log");

  {
    auto w = WALWriter::Open(path);
    ASSERT_TRUE(w.ok());
    ASSERT_TRUE(w.value()->Append(MakeSampleRecord(1)).ok());
  }
  {
    auto w = WALWriter::Open(path);
    ASSERT_TRUE(w.ok());
    ASSERT_TRUE(w.value()->Append(MakeSampleRecord(2)).ok());
  }

  std::vector<WalRecord> recovered;
  uint64_t last_offset = 0;
  ASSERT_TRUE(RecoverWAL(path, &recovered, &last_offset).ok());
  ASSERT_EQ(recovered.size(), 2u);
  EXPECT_EQ(recovered[0].raft_index, 1u);
  EXPECT_EQ(recovered[1].raft_index, 2u);
}