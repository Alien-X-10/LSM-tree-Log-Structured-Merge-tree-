#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "lsm/db.h"

namespace lsm {
namespace {

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  EXPECT_TRUE(in.is_open());
  const std::streamsize size = in.tellg();
  EXPECT_GE(size, 0);
  std::string out(static_cast<size_t>(size), '\0');
  in.seekg(0, std::ios::beg);
  if (size > 0) {
    EXPECT_TRUE(in.read(out.data(), size).good());
  }
  return out;
}

void WriteFile(const std::filesystem::path& path, const std::string& bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open());
  if (!bytes.empty()) {
    ASSERT_TRUE(
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()))
            .good());
  }
  ASSERT_TRUE(out.flush().good());
}

void AppendBytes(const std::filesystem::path& path, const std::string& extra) {
  std::ofstream out(path, std::ios::binary | std::ios::app);
  ASSERT_TRUE(out.is_open());
  ASSERT_TRUE(
      out.write(extra.data(), static_cast<std::streamsize>(extra.size()))
          .good());
  ASSERT_TRUE(out.flush().good());
}

class DbRecoveryTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/lsm_db_test_XXXXXX";
    char* created = ::mkdtemp(tmpl);
    ASSERT_NE(created, nullptr);
    root_ = created;
  }

  void TearDown() override {
    if (!root_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(root_, ec);
    }
  }

  std::filesystem::path DbDir(const std::string& name = "db") const {
    return root_ / name;
  }

  std::filesystem::path WalFile(const std::filesystem::path& dir) const {
    return dir / "000001.wal";
  }

  std::filesystem::path root_;
};

TEST_F(DbRecoveryTest, OpenMissingDirFailsWhenCreateIfMissingFalse) {
  Options opts;
  opts.create_if_missing = false;
  std::unique_ptr<DB> db;
  const Status s = DB::Open(opts, DbDir("does_not_exist"), &db);
  EXPECT_FALSE(s.ok());
  EXPECT_TRUE(s.IsNotFound());
  EXPECT_EQ(db, nullptr);
}

TEST_F(DbRecoveryTest, EndToEndPersistencePutDeleteOverwriteReopen) {
  const auto dir = DbDir("persist");
  std::string bin_key("bin\0key", 7);
  bin_key.push_back(static_cast<char>(0xFEu));
  std::string bin_val("bin\0val", 7);
  bin_val.push_back(static_cast<char>(0x81u));

  uint64_t expected_seq = 0;
  {
    Options opts;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    EXPECT_EQ(db->LatestSequence(), 0u);

    WriteOptions wopts;
    wopts.sync_mode = SyncMode::kSync;
    ASSERT_TRUE(db->Put(wopts, "a", "1").ok());
    ASSERT_TRUE(db->Put(wopts, "b", "2").ok());
    ASSERT_TRUE(db->Put(wopts, "a", "1_updated").ok());
    ASSERT_TRUE(db->Delete(wopts, "b").ok());
    ASSERT_TRUE(db->Put(wopts, bin_key, bin_val).ok());
    ASSERT_TRUE(db->Put(wopts, "empty", "").ok());
    expected_seq = db->LatestSequence();
    EXPECT_EQ(expected_seq, 6u);
  }

  {
    Options opts;
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    EXPECT_EQ(db->LatestSequence(), expected_seq);

    ReadOptions ropts;
    std::string val;
    ASSERT_TRUE(db->Get(ropts, "a", &val).ok());
    EXPECT_EQ(val, "1_updated");
    EXPECT_TRUE(db->Get(ropts, "b", &val).IsNotFound());
    ASSERT_TRUE(db->Get(ropts, bin_key, &val).ok());
    EXPECT_EQ(val, bin_val);
    ASSERT_TRUE(db->Get(ropts, "empty", &val).ok());
    EXPECT_TRUE(val.empty());
    EXPECT_TRUE(db->Get(ropts, "missing", &val).IsNotFound());
  }
}

TEST_F(DbRecoveryTest, MvccAndTombstoneCrashReplay) {
  const auto dir = DbDir("mvcc_replay");
  uint64_t s1 = 0;
  uint64_t s2 = 0;
  uint64_t s3 = 0;
  uint64_t s4 = 0;

  auto verify_snapshots = [&](DB* db) {
    std::string value;
    ReadOptions ropts;

    ropts.snapshot_seq = 0;
    EXPECT_TRUE(db->Get(ropts, "k", &value).IsNotFound());

    ropts.snapshot_seq = s1;
    ASSERT_TRUE(db->Get(ropts, "k", &value).ok());
    EXPECT_EQ(value, "v1");

    ropts.snapshot_seq = s2;
    ASSERT_TRUE(db->Get(ropts, "k", &value).ok());
    EXPECT_EQ(value, "v2");

    ropts.snapshot_seq = s3;
    EXPECT_TRUE(db->Get(ropts, "k", &value).IsNotFound());

    ropts.snapshot_seq = s4;
    ASSERT_TRUE(db->Get(ropts, "k", &value).ok());
    EXPECT_EQ(value, "v3");

    ropts.snapshot_seq = std::nullopt;
    ASSERT_TRUE(db->Get(ropts, "k", &value).ok());
    EXPECT_EQ(value, "v3");
  };

  {
    Options opts;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    WriteOptions wopts;
    wopts.sync_mode = SyncMode::kSync;

    ASSERT_TRUE(db->Put(wopts, "k", "v1").ok());
    s1 = db->LatestSequence();
    ASSERT_TRUE(db->Put(wopts, "k", "v2").ok());
    s2 = db->LatestSequence();
    ASSERT_TRUE(db->Delete(wopts, "k").ok());
    s3 = db->LatestSequence();
    ASSERT_TRUE(db->Put(wopts, "k", "v3").ok());
    s4 = db->LatestSequence();

    verify_snapshots(db.get());
  }

  // Reopen from WAL and verify every historical snapshot and tombstone.
  {
    Options opts;
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    EXPECT_EQ(db->LatestSequence(), s4);
    verify_snapshots(db.get());
  }
}

TEST_F(DbRecoveryTest, TornWalTailRecoveryAndSubsequentWrites) {
  const auto dir = DbDir("torn_tail");
  const auto wal_path = WalFile(dir);

  uint64_t valid_wal_size = 0;
  {
    Options opts;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    WriteOptions wopts;
    wopts.sync_mode = SyncMode::kSync;
    for (int i = 0; i < 50; ++i) {
      ASSERT_TRUE(
          db->Put(wopts, "k" + std::to_string(i), "v" + std::to_string(i))
              .ok());
    }
    // Append a 51st record then chop it mid-payload to simulate crash torn tail.
    valid_wal_size = std::filesystem::file_size(wal_path);
    ASSERT_TRUE(db->Put(wopts, "crashed_key", "partial_payload_value").ok());
  }

  const std::string with_51 = ReadFile(wal_path);
  ASSERT_GT(with_51.size(), valid_wal_size + kWalHeaderSize + 5);
  WriteFile(wal_path, with_51.substr(0, valid_wal_size + kWalHeaderSize + 5));

  // First recovery: torn payload truncated, 50 records intact, new write accepted.
  {
    Options opts;
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    EXPECT_EQ(db->LatestSequence(), 50u);
    EXPECT_EQ(std::filesystem::file_size(wal_path),
              static_cast<uintmax_t>(valid_wal_size));

    ReadOptions ropts;
    std::string val;
    for (int i = 0; i < 50; ++i) {
      ASSERT_TRUE(db->Get(ropts, "k" + std::to_string(i), &val).ok());
      EXPECT_EQ(val, "v" + std::to_string(i));
    }
    EXPECT_TRUE(db->Get(ropts, "crashed_key", &val).IsNotFound());

    WriteOptions wopts;
    wopts.sync_mode = SyncMode::kSync;
    ASSERT_TRUE(db->Put(wopts, "after_recovery", "ok").ok());
    EXPECT_EQ(db->LatestSequence(), 51u);
  }

  // Second simulated crash: trailing torn header (< 25 bytes).
  const auto size_before_junk = std::filesystem::file_size(wal_path);
  AppendBytes(wal_path, std::string(11, '\xAB'));

  {
    Options opts;
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    EXPECT_EQ(db->LatestSequence(), 51u);
    EXPECT_EQ(std::filesystem::file_size(wal_path), size_before_junk);

    ReadOptions ropts;
    std::string val;
    ASSERT_TRUE(db->Get(ropts, "after_recovery", &val).ok());
    EXPECT_EQ(val, "ok");
  }
}

TEST_F(DbRecoveryTest, MidFileCorruptionFailsOpenLoudly) {
  const auto dir = DbDir("mid_corrupt");
  const auto wal_path = WalFile(dir);

  size_t mid_offset = 0;
  {
    Options opts;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    WriteOptions wopts;
    wopts.sync_mode = SyncMode::kSync;
    for (int i = 0; i < 50; ++i) {
      ASSERT_TRUE(
          db->Put(wopts, "k" + std::to_string(i), "value_" + std::to_string(i))
              .ok());
      if (i == 20) {
        mid_offset = std::filesystem::file_size(wal_path) + kWalHeaderSize + 1;
      }
    }
  }

  std::string bytes = ReadFile(wal_path);
  ASSERT_LT(mid_offset, bytes.size());
  bytes[mid_offset] =
      static_cast<char>(static_cast<uint8_t>(bytes[mid_offset]) ^ 0x08u);
  WriteFile(wal_path, bytes);
  const auto corrupt_size = std::filesystem::file_size(wal_path);

  Options opts;
  opts.create_if_missing = false;
  std::unique_ptr<DB> db;
  const Status open_status = DB::Open(opts, dir, &db);
  EXPECT_TRUE(open_status.IsCorruption()) << open_status.ToString();
  EXPECT_EQ(db, nullptr);
  EXPECT_EQ(std::filesystem::file_size(wal_path), corrupt_size);
}

TEST_F(DbRecoveryTest, ConcurrentGroupCommitWritersAndReaders20kOps) {
  const auto dir = DbDir("concurrency_20k");
  constexpr size_t kWriters = 8;
  constexpr size_t kReaders = 8;
  constexpr size_t kWritesPerWriter = 1250;  // 10,000 writes
  constexpr size_t kReadsPerReader = 1250;   // 10,000 reads -> 20,000 total ops
  constexpr size_t kKeysPerWriter = 250;

  // Deterministic expected final state per (writer, key_slot).
  std::vector<std::vector<bool>> expected_deleted(
      kWriters, std::vector<bool>(kKeysPerWriter, false));
  std::vector<std::vector<std::string>> expected_value(
      kWriters, std::vector<std::string>(kKeysPerWriter));

  {
    Options opts;
    opts.wal_sync_mode = SyncMode::kGroupCommit;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

    std::atomic<bool> writers_done{false};
    std::vector<std::thread> writers;
    std::vector<std::thread> readers;
    writers.reserve(kWriters);
    readers.reserve(kReaders);

    for (size_t w = 0; w < kWriters; ++w) {
      writers.emplace_back([&, w]() {
        WriteOptions wopts;
        wopts.sync_mode = SyncMode::kGroupCommit;
        for (size_t i = 0; i < kWritesPerWriter; ++i) {
          const size_t slot = i % kKeysPerWriter;
          const std::string key =
              "w" + std::to_string(w) + "_k" + std::to_string(slot);
          if ((i / kKeysPerWriter) % 3 == 2) {
            const Status s = db->Delete(wopts, key);
            ASSERT_TRUE(s.ok()) << s.ToString();
            expected_deleted[w][slot] = true;
            expected_value[w][slot].clear();
          } else {
            const std::string val =
                "val_" + std::to_string(w) + "_" + std::to_string(i);
            const Status s = db->Put(wopts, key, val);
            ASSERT_TRUE(s.ok()) << s.ToString();
            expected_deleted[w][slot] = false;
            expected_value[w][slot] = val;
          }
        }
      });
    }

    for (size_t r = 0; r < kReaders; ++r) {
      readers.emplace_back([&, r]() {
        ReadOptions ropts;
        std::string val;
        size_t ops = 0;
        while (ops < kReadsPerReader ||
               !writers_done.load(std::memory_order_acquire)) {
          const size_t target_w = (ops + r) % kWriters;
          const size_t target_slot = (ops * 17 + r * 31) % kKeysPerWriter;
          const std::string key = "w" + std::to_string(target_w) + "_k" +
                                  std::to_string(target_slot);
          const Status s = db->Get(ropts, key, &val);
          EXPECT_TRUE(s.ok() || s.IsNotFound()) << s.ToString();
          ++ops;
        }
      });
    }

    for (auto& th : writers) {
      th.join();
    }
    writers_done.store(true, std::memory_order_release);
    for (auto& th : readers) {
      th.join();
    }

    EXPECT_EQ(db->LatestSequence(), kWriters * kWritesPerWriter);

    // Verify live state matches every writer's final acknowledged mutation.
    ReadOptions ropts;
    std::string val;
    for (size_t w = 0; w < kWriters; ++w) {
      for (size_t slot = 0; slot < kKeysPerWriter; ++slot) {
        const std::string key =
            "w" + std::to_string(w) + "_k" + std::to_string(slot);
        const Status s = db->Get(ropts, key, &val);
        if (expected_deleted[w][slot]) {
          EXPECT_TRUE(s.IsNotFound()) << "live key=" << key;
        } else {
          ASSERT_TRUE(s.ok()) << "live key=" << key << " err=" << s.ToString();
          EXPECT_EQ(val, expected_value[w][slot]) << "live key=" << key;
        }
      }
    }
  }

  // Reopen and verify every acknowledged key/value and tombstone survived replay.
  {
    Options opts;
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    EXPECT_EQ(db->LatestSequence(), kWriters * kWritesPerWriter);

    ReadOptions ropts;
    std::string val;
    for (size_t w = 0; w < kWriters; ++w) {
      for (size_t slot = 0; slot < kKeysPerWriter; ++slot) {
        const std::string key =
            "w" + std::to_string(w) + "_k" + std::to_string(slot);
        const Status s = db->Get(ropts, key, &val);
        if (expected_deleted[w][slot]) {
          EXPECT_TRUE(s.IsNotFound()) << "replayed key=" << key;
        } else {
          ASSERT_TRUE(s.ok())
              << "replayed key=" << key << " err=" << s.ToString();
          EXPECT_EQ(val, expected_value[w][slot]) << "replayed key=" << key;
        }
      }
    }
  }
}

}  // namespace
}  // namespace lsm
