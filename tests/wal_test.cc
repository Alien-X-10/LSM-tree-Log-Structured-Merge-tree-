#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "lsm/coding.h"
#include "lsm/wal.h"

namespace lsm {
namespace {

bool RecordsEqual(const WalRecord& a, const WalRecord& b) {
  return a.op_type == b.op_type && a.seq_no == b.seq_no && a.key == b.key &&
         a.value == b.value;
}

std::string ReadWholeFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  EXPECT_TRUE(in.is_open());
  const std::streamsize size = in.tellg();
  EXPECT_GE(size, 0);
  std::string data(static_cast<size_t>(size), '\0');
  in.seekg(0, std::ios::beg);
  if (size > 0) {
    EXPECT_TRUE(in.read(data.data(), size).good());
  }
  return data;
}

void WriteWholeFile(const std::filesystem::path& path, const std::string& data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open());
  if (!data.empty()) {
    ASSERT_TRUE(
        out.write(data.data(), static_cast<std::streamsize>(data.size())).good());
  }
  ASSERT_TRUE(out.flush().good());
}

std::vector<WalRecord> MakeRecords(size_t count) {
  std::vector<WalRecord> records;
  records.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    WalRecord r;
    r.seq_no = static_cast<uint64_t>(i + 1);
    r.key = "key_" + std::to_string(i);
    if (i % 5 == 4 && i + 1 < count) {
      r.op_type = OpType::kDelete;
      r.value.clear();
    } else {
      r.op_type = OpType::kPut;
      r.value = "value_payload_" + std::to_string(i);
    }
    records.push_back(std::move(r));
  }
  return records;
}

std::string BuildForgedHeader(uint32_t payload_len,
                              uint8_t op_type,
                              uint64_t seq_no,
                              uint32_t key_len,
                              uint32_t val_len) {
  std::string hdr(kWalHeaderSize, '\0');
  EncodeFixed32(hdr.data() + 4, payload_len);
  hdr[8] = static_cast<char>(op_type);
  EncodeFixed64(hdr.data() + 9, seq_no);
  EncodeFixed32(hdr.data() + 17, key_len);
  EncodeFixed32(hdr.data() + 21, val_len);
  const uint32_t crc =
      Crc32c(hdr.data() + kWalChecksumOffset, kWalHeaderSize - kWalChecksumOffset);
  EncodeFixed32(hdr.data(), crc);
  return hdr;
}

class WalTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/lsm_wal_test_XXXXXX";
    char* created = ::mkdtemp(tmpl);
    ASSERT_NE(created, nullptr);
    dir_ = created;
  }

  void TearDown() override {
    if (!dir_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(dir_, ec);
    }
  }

  std::filesystem::path WalPath(const std::string& name = "test.wal") const {
    return dir_ / name;
  }

  std::vector<WalRecord> WriteBatch(const std::filesystem::path& path,
                                    const std::vector<WalRecord>& records,
                                    SyncMode mode = SyncMode::kSync) const {
    std::unique_ptr<WALWriter> writer;
    EXPECT_TRUE(WALWriter::Open(path, mode, &writer).ok());
    for (const WalRecord& rec : records) {
      EXPECT_TRUE(writer->Append(rec).ok());
    }
    EXPECT_TRUE(writer->Close().ok());
    return records;
  }

  std::filesystem::path dir_;
};

TEST_F(WalTest, EmptyWalReplayAndReadNext) {
  const auto path = WalPath("empty.wal");
  {
    std::unique_ptr<WALWriter> writer;
    ASSERT_TRUE(WALWriter::Open(path, SyncMode::kSync, &writer).ok());
    EXPECT_EQ(writer->FileSize(), 0u);
    EXPECT_EQ(writer->path(), path);
    ASSERT_TRUE(writer->Close().ok());
  }

  std::unique_ptr<WALReader> reader;
  ASSERT_TRUE(WALReader::Open(path, &reader).ok());
  EXPECT_EQ(reader->path(), path);

  uint64_t truncated = 99;
  size_t count = 0;
  ASSERT_TRUE(reader
                  ->Replay(
                      [&](const WalRecord&) {
                        ++count;
                        return Status::Ok();
                      },
                      &truncated)
                  .ok());
  EXPECT_EQ(count, 0u);
  EXPECT_EQ(truncated, 0u);
  EXPECT_EQ(reader->LastValidOffset(), 0u);

  WalRecord rec;
  bool eof = false;
  ASSERT_TRUE(reader->ReadNext(&rec, &eof).ok());
  EXPECT_TRUE(eof);
}

TEST_F(WalTest, RoundTripPutDeleteBinaryAndReopenAppend) {
  const auto path = WalPath("roundtrip.wal");
  std::string binary_key("k\0bin", 5);
  binary_key.push_back(static_cast<char>(0x80u));
  binary_key.push_back(static_cast<char>(0xFFu));
  std::string binary_val("v\0payload", 9);
  binary_val.push_back(static_cast<char>(0xFFu));

  const std::vector<WalRecord> first = {
      {OpType::kPut, 1, "alpha", "one"},
      {OpType::kPut, 2, binary_key, binary_val},
      {OpType::kPut, 3, "empty_val", ""},
      {OpType::kDelete, 4, "alpha", ""},
  };
  const std::vector<WalRecord> second = {
      {OpType::kPut, 5, "beta", "two"},
      {OpType::kDelete, 6, binary_key, ""},
  };

  uint64_t expected_size = 0;
  {
    std::unique_ptr<WALWriter> writer;
    ASSERT_TRUE(WALWriter::Open(path, SyncMode::kSync, &writer).ok());
    for (const auto& rec : first) {
      ASSERT_TRUE(writer->Append(rec).ok());
    }
    expected_size = writer->FileSize();
    EXPECT_EQ(expected_size, std::filesystem::file_size(path));
    ASSERT_TRUE(writer->Close().ok());
    EXPECT_TRUE(writer->Append(second[0]).IsInvalidArgument());
  }

  {
    std::unique_ptr<WALWriter> writer;
    ASSERT_TRUE(WALWriter::Open(path, SyncMode::kNone, &writer).ok());
    EXPECT_EQ(writer->FileSize(), expected_size);
    for (const auto& rec : second) {
      ASSERT_TRUE(writer->Append(rec).ok());
    }
    ASSERT_TRUE(writer->Sync().ok());
    expected_size = writer->FileSize();
    EXPECT_EQ(expected_size, std::filesystem::file_size(path));
    ASSERT_TRUE(writer->Close().ok());
  }

  std::vector<WalRecord> expected = first;
  expected.insert(expected.end(), second.begin(), second.end());

  std::unique_ptr<WALReader> reader;
  ASSERT_TRUE(WALReader::Open(path, &reader).ok());
  std::vector<WalRecord> replayed;
  uint64_t truncated = 123;
  ASSERT_TRUE(reader
                  ->Replay(
                      [&](const WalRecord& rec) {
                        replayed.push_back(rec);
                        return Status::Ok();
                      },
                      &truncated)
                  .ok());
  EXPECT_EQ(truncated, 0u);
  EXPECT_EQ(reader->LastValidOffset(), expected_size);
  ASSERT_EQ(replayed.size(), expected.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_TRUE(RecordsEqual(replayed[i], expected[i])) << "index=" << i;
  }
}

TEST_F(WalTest, ExhaustiveTornTailTruncation50Records) {
  const std::vector<WalRecord> records = MakeRecords(50);
  const auto prefix_path = WalPath("prefix49.wal");
  const auto full_path = WalPath("full50.wal");

  std::vector<WalRecord> prefix(records.begin(), records.end() - 1);
  WriteBatch(prefix_path, prefix);
  WriteBatch(full_path, records);

  const std::string full_bytes = ReadWholeFile(full_path);
  const size_t prefix_size = std::filesystem::file_size(prefix_path);
  ASSERT_GT(full_bytes.size(), prefix_size + kWalHeaderSize);
  const size_t last_record_size = full_bytes.size() - prefix_size;

  for (size_t tail_len = 1; tail_len < last_record_size; ++tail_len) {
    const auto case_path = WalPath("torn.wal");
    WriteWholeFile(case_path, full_bytes.substr(0, prefix_size + tail_len));

    std::unique_ptr<WALReader> reader;
    ASSERT_TRUE(WALReader::Open(case_path, &reader).ok());

    std::vector<WalRecord> replayed;
    uint64_t truncated = 0;
    const Status replay_status = reader->Replay(
        [&](const WalRecord& rec) {
          replayed.push_back(rec);
          return Status::Ok();
        },
        &truncated);
    ASSERT_TRUE(replay_status.ok())
        << "tail_len=" << tail_len << " err=" << replay_status.ToString();
    EXPECT_EQ(truncated, static_cast<uint64_t>(tail_len));
    EXPECT_EQ(reader->LastValidOffset(), static_cast<uint64_t>(prefix_size));
    EXPECT_EQ(std::filesystem::file_size(case_path),
              static_cast<uintmax_t>(prefix_size));
    ASSERT_EQ(replayed.size(), prefix.size()) << "tail_len=" << tail_len;
    for (size_t i = 0; i < prefix.size(); ++i) {
      EXPECT_TRUE(RecordsEqual(replayed[i], prefix[i]))
          << "tail_len=" << tail_len << " index=" << i;
    }

    // Confirm recovered WAL remains cleanly appendable on representative offsets.
    if (tail_len == 1 || tail_len == 12 || tail_len == kWalHeaderSize - 1 ||
        tail_len == kWalHeaderSize || tail_len == last_record_size - 1) {
      const WalRecord appended{OpType::kPut, 1000 + tail_len, "after_recover",
                               "durable"};
      {
        std::unique_ptr<WALWriter> writer;
        ASSERT_TRUE(WALWriter::Open(case_path, SyncMode::kSync, &writer).ok());
        EXPECT_EQ(writer->FileSize(), static_cast<uint64_t>(prefix_size));
        ASSERT_TRUE(writer->Append(appended).ok());
        ASSERT_TRUE(writer->Close().ok());
      }
      std::unique_ptr<WALReader> verify_reader;
      ASSERT_TRUE(WALReader::Open(case_path, &verify_reader).ok());
      std::vector<WalRecord> after;
      uint64_t verify_truncated = 99;
      ASSERT_TRUE(verify_reader
                      ->Replay(
                          [&](const WalRecord& rec) {
                            after.push_back(rec);
                            return Status::Ok();
                          },
                          &verify_truncated)
                      .ok());
      EXPECT_EQ(verify_truncated, 0u);
      ASSERT_EQ(after.size(), prefix.size() + 1);
      EXPECT_TRUE(RecordsEqual(after.back(), appended));
    }
  }
}

TEST_F(WalTest, CorruptFinalRecordTruncated50Records) {
  const std::vector<WalRecord> records = MakeRecords(50);
  const auto prefix_path = WalPath("final_prefix.wal");
  const auto full_path = WalPath("final_full.wal");

  std::vector<WalRecord> prefix(records.begin(), records.end() - 1);
  WriteBatch(prefix_path, prefix);
  WriteBatch(full_path, records);

  const std::string full_bytes = ReadWholeFile(full_path);
  const size_t prefix_size = std::filesystem::file_size(prefix_path);
  const size_t last_record_size = full_bytes.size() - prefix_size;

  // Flip a bit in crc32c, seq_no, key, and value of the final record.
  const std::array<size_t, 4> offsets = {
      prefix_size + 0,                      // crc32c
      prefix_size + 9,                      // seq_no
      prefix_size + kWalHeaderSize + 1,     // key
      full_bytes.size() - 1,                // value
  };

  for (size_t offset : offsets) {
    std::string mutated = full_bytes;
    mutated[offset] = static_cast<char>(static_cast<uint8_t>(mutated[offset]) ^ 0x01u);

    const auto case_path = WalPath("corrupt_tail.wal");
    WriteWholeFile(case_path, mutated);

    std::unique_ptr<WALReader> reader;
    ASSERT_TRUE(WALReader::Open(case_path, &reader).ok());
    std::vector<WalRecord> replayed;
    uint64_t truncated = 0;
    ASSERT_TRUE(reader
                    ->Replay(
                        [&](const WalRecord& rec) {
                          replayed.push_back(rec);
                          return Status::Ok();
                        },
                        &truncated)
                    .ok())
        << "offset=" << offset;
    EXPECT_EQ(truncated, static_cast<uint64_t>(last_record_size));
    EXPECT_EQ(reader->LastValidOffset(), static_cast<uint64_t>(prefix_size));
    EXPECT_EQ(std::filesystem::file_size(case_path),
              static_cast<uintmax_t>(prefix_size));
    ASSERT_EQ(replayed.size(), prefix.size());
  }
}

TEST_F(WalTest, MidFileBitFlipCorruption50Records) {
  const std::vector<WalRecord> records = MakeRecords(50);
  const auto before_path = WalPath("before24.wal");
  const auto through_path = WalPath("through25.wal");
  const auto full_path = WalPath("mid_full50.wal");

  std::vector<WalRecord> before(records.begin(), records.begin() + 23);
  std::vector<WalRecord> through(records.begin(), records.begin() + 24);
  WriteBatch(before_path, before);
  WriteBatch(through_path, through);
  WriteBatch(full_path, records);

  const std::string full_bytes = ReadWholeFile(full_path);
  const size_t rec24_start = std::filesystem::file_size(before_path);
  const size_t rec24_end = std::filesystem::file_size(through_path);
  ASSERT_LT(rec24_start + kWalHeaderSize, rec24_end);
  ASSERT_LT(rec24_end, full_bytes.size());
  ASSERT_EQ(records[23].op_type, OpType::kPut);
  ASSERT_FALSE(records[23].value.empty());

  // Flip a bit in every single byte of record #24 (header + key + value).
  for (size_t offset = rec24_start; offset < rec24_end; ++offset) {
    std::string mutated = full_bytes;
    mutated[offset] = static_cast<char>(static_cast<uint8_t>(mutated[offset]) ^ 0x04u);

    const auto case_path = WalPath("mid_corrupt.wal");
    WriteWholeFile(case_path, mutated);

    std::unique_ptr<WALReader> reader;
    ASSERT_TRUE(WALReader::Open(case_path, &reader).ok());
    size_t count = 0;
    const Status replay_status = reader->Replay([&](const WalRecord&) {
      ++count;
      return Status::Ok();
    });
    EXPECT_TRUE(replay_status.IsCorruption())
        << "offset=" << offset << " status=" << replay_status.ToString();
    EXPECT_EQ(count, 23u) << "offset=" << offset;
    EXPECT_EQ(std::filesystem::file_size(case_path),
              static_cast<uintmax_t>(full_bytes.size()))
        << "mid-file corruption must not truncate, offset=" << offset;
  }
}

TEST_F(WalTest, AppendRejectsInvalidAndOversizedRecords) {
  const auto path = WalPath("invalid_append.wal");
  std::unique_ptr<WALWriter> writer;
  ASSERT_TRUE(WALWriter::Open(path, SyncMode::kSync, &writer).ok());

  WalRecord oversized;
  oversized.op_type = OpType::kPut;
  oversized.seq_no = 1;
  oversized.key = "k";
  oversized.value.assign(kWalMaxRecordSize - kWalHeaderSize, 'x');  // +1 byte over 64 MiB
  EXPECT_TRUE(writer->Append(oversized).IsInvalidArgument());
  EXPECT_EQ(writer->FileSize(), 0u);

  WalRecord bad_delete;
  bad_delete.op_type = OpType::kDelete;
  bad_delete.seq_no = 2;
  bad_delete.key = "k";
  bad_delete.value = "must_be_empty";
  EXPECT_TRUE(writer->Append(bad_delete).IsInvalidArgument());
  EXPECT_EQ(writer->FileSize(), 0u);

  WalRecord bad_op;
  bad_op.op_type = static_cast<OpType>(99);
  bad_op.seq_no = 3;
  bad_op.key = "k";
  EXPECT_TRUE(writer->Append(bad_op).IsInvalidArgument());
  EXPECT_EQ(writer->FileSize(), 0u);

  ASSERT_TRUE(writer->Close().ok());
}

TEST_F(WalTest, ForgedHeaderInvariantsReturnCorruptionWithoutTruncating) {
  struct Case {
    const char* name;
    std::string bytes;
  };

  const std::vector<Case> cases = {
      {"payload_too_small",
       BuildForgedHeader(kWalPayloadFixedSize - 1, 1, 1, 0, 0)},
      {"record_over_64mib",
       BuildForgedHeader(static_cast<uint32_t>(kWalMaxRecordSize), 1, 1, 1,
                         static_cast<uint32_t>(kWalMaxRecordSize - 18))},
      {"length_mismatch", BuildForgedHeader(kWalPayloadFixedSize + 5, 1, 1, 2, 2)},
      {"invalid_op_type", BuildForgedHeader(kWalPayloadFixedSize, 3, 1, 0, 0)},
      {"delete_with_value", BuildForgedHeader(kWalPayloadFixedSize + 1, 2, 1, 0, 1)},
  };

  for (const auto& tc : cases) {
    const auto path = WalPath(std::string(tc.name) + ".wal");
    WriteWholeFile(path, tc.bytes);

    std::unique_ptr<WALReader> reader;
    ASSERT_TRUE(WALReader::Open(path, &reader).ok());
    uint64_t truncated = 99;
    const Status s = reader->Replay([](const WalRecord&) { return Status::Ok(); },
                                    &truncated);
    EXPECT_TRUE(s.IsCorruption()) << tc.name << ": " << s.ToString();
    EXPECT_EQ(truncated, 0u) << tc.name;
    EXPECT_EQ(std::filesystem::file_size(path),
              static_cast<uintmax_t>(tc.bytes.size()))
        << tc.name;
  }
}

TEST_F(WalTest, ReadNextAndExplicitTruncateToValidOffset) {
  const auto path = WalPath("readnext_trunc.wal");
  const std::vector<WalRecord> records = {
      {OpType::kPut, 1, "k1", "v1"},
      {OpType::kPut, 2, "k2", "v2"},
      {OpType::kPut, 3, "k3", "v3_to_be_truncated"},
  };
  WriteBatch(path, records);

  std::string bytes = ReadWholeFile(path);
  bytes.resize(bytes.size() - 5);
  WriteWholeFile(path, bytes);

  std::unique_ptr<WALReader> reader;
  ASSERT_TRUE(WALReader::Open(path, &reader).ok());

  WalRecord out;
  bool eof = false;
  ASSERT_TRUE(reader->ReadNext(&out, &eof).ok());
  EXPECT_FALSE(eof);
  EXPECT_TRUE(RecordsEqual(out, records[0]));

  ASSERT_TRUE(reader->ReadNext(&out, &eof).ok());
  EXPECT_FALSE(eof);
  EXPECT_TRUE(RecordsEqual(out, records[1]));
  const uint64_t valid_offset = reader->LastValidOffset();

  // ReadNext must not mutate the file on torn tail.
  EXPECT_TRUE(reader->ReadNext(&out, &eof).IsCorruption());
  EXPECT_EQ(reader->LastValidOffset(), valid_offset);
  EXPECT_EQ(std::filesystem::file_size(path),
            static_cast<uintmax_t>(bytes.size()));

  ASSERT_TRUE(reader->TruncateToValidOffset().ok());
  EXPECT_EQ(std::filesystem::file_size(path),
            static_cast<uintmax_t>(valid_offset));
  ASSERT_TRUE(reader->ReadNext(&out, &eof).ok());
  EXPECT_TRUE(eof);
}

TEST_F(WalTest, CallbackErrorStopsReplayWithoutTruncating) {
  const auto path = WalPath("callback_stop.wal");
  const std::vector<WalRecord> records = MakeRecords(5);
  WriteBatch(path, records);
  const auto original_size = std::filesystem::file_size(path);

  std::unique_ptr<WALReader> reader;
  ASSERT_TRUE(WALReader::Open(path, &reader).ok());

  size_t seen = 0;
  const Status s = reader->Replay([&](const WalRecord&) {
    ++seen;
    if (seen == 3) {
      return Status::InvalidArgument("stop replay");
    }
    return Status::Ok();
  });
  EXPECT_TRUE(s.IsInvalidArgument());
  EXPECT_EQ(seen, 3u);
  EXPECT_EQ(std::filesystem::file_size(path), original_size);
}

TEST_F(WalTest, GroupCommitConcurrentWriters8ThreadsAndLargeRecord) {
  const auto path = WalPath("group_commit.wal");
  constexpr size_t kThreads = 8;
  constexpr size_t kPerThread = 100;

  std::unique_ptr<WALWriter> writer;
  ASSERT_TRUE(WALWriter::Open(path, SyncMode::kGroupCommit, &writer).ok());

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (size_t t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      for (size_t i = 0; i < kPerThread; ++i) {
        WalRecord rec;
        rec.seq_no = static_cast<uint64_t>(t * kPerThread + i + 1);
        rec.key = "t" + std::to_string(t) + "_k" + std::to_string(i);
        if (t == 0 && i == 50) {
          // Exceeds 1 MiB group-commit batch cap to verify single-record progress.
          rec.op_type = OpType::kPut;
          rec.value.assign(1024u * 1024u + 128u, 'L');
        } else if (i % 10 == 9) {
          rec.op_type = OpType::kDelete;
          rec.value.clear();
        } else {
          rec.op_type = OpType::kPut;
          rec.value = "val_" + std::to_string(rec.seq_no);
        }
        EXPECT_TRUE(writer->Append(rec).ok());
      }
    });
  }

  for (auto& th : threads) {
    th.join();
  }

  const uint64_t logged_size = writer->FileSize();
  EXPECT_EQ(logged_size, std::filesystem::file_size(path));
  ASSERT_TRUE(writer->Close().ok());

  std::unique_ptr<WALReader> reader;
  ASSERT_TRUE(WALReader::Open(path, &reader).ok());

  std::set<uint64_t> seen_seqs;
  uint64_t truncated = 99;
  ASSERT_TRUE(reader
                  ->Replay(
                      [&](const WalRecord& rec) {
                        EXPECT_TRUE(seen_seqs.insert(rec.seq_no).second)
                            << "duplicate seq=" << rec.seq_no;
                        const size_t t = static_cast<size_t>((rec.seq_no - 1) / kPerThread);
                        const size_t i = static_cast<size_t>((rec.seq_no - 1) % kPerThread);
                        EXPECT_EQ(rec.key, "t" + std::to_string(t) + "_k" + std::to_string(i));
                        if (t == 0 && i == 50) {
                          EXPECT_EQ(rec.op_type, OpType::kPut);
                          EXPECT_EQ(rec.value.size(), 1024u * 1024u + 128u);
                        } else if (i % 10 == 9) {
                          EXPECT_EQ(rec.op_type, OpType::kDelete);
                          EXPECT_TRUE(rec.value.empty());
                        } else {
                          EXPECT_EQ(rec.op_type, OpType::kPut);
                          EXPECT_EQ(rec.value, "val_" + std::to_string(rec.seq_no));
                        }
                        return Status::Ok();
                      },
                      &truncated)
                  .ok());

  EXPECT_EQ(truncated, 0u);
  EXPECT_EQ(reader->LastValidOffset(), logged_size);
  EXPECT_EQ(seen_seqs.size(), kThreads * kPerThread);
}

}  // namespace
}  // namespace lsm
