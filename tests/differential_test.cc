#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "lsm/db.h"

namespace lsm {
namespace {

std::string MakeKey(size_t id) {
  std::ostringstream oss;
  oss << "k_" << std::setw(5) << std::setfill('0') << id;
  return oss.str();
}

size_t CountSstFiles(const std::filesystem::path& dir) {
  size_t count = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    if (entry.path().extension() == ".sst") {
      ++count;
    }
  }
  return count;
}

class DifferentialTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/lsm_diff_test_XXXXXX";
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

  std::filesystem::path DbDir(const std::string& name) const {
    return root_ / name;
  }

  void VerifyFullDbMatchesModel(
      DB* db,
      const std::map<std::string, std::string>& model) const {
    auto it = db->NewIterator();
    auto map_it = model.begin();
    for (it->SeekToFirst(); it->Valid() && map_it != model.end();
         it->Next(), ++map_it) {
      ASSERT_EQ(it->key(), map_it->first);
      ASSERT_EQ(it->value(), map_it->second);
    }
    EXPECT_TRUE(it->status().ok()) << it->status().ToString();
    EXPECT_FALSE(it->Valid());
    EXPECT_EQ(map_it, model.end());
  }

  std::filesystem::path root_;
};

TEST_F(DifferentialTest, HundredThousandOpDifferentialGate) {
  const auto dir = DbDir("diff_100k");
  constexpr size_t kTotalOps = 100000;
  constexpr size_t kKeySpace = 4000;

  std::map<std::string, std::string> model;
  std::mt19937_64 rng(0x20261221CAFEBABEULL);

  Options opts;
  opts.memtable_size_bytes = 64u * 1024u;  // Force dozens of SSTable flushes.
  opts.bloom_bits_per_key = 10;

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

  size_t puts = 0;
  size_t deletes = 0;
  size_t gets = 0;
  size_t scans = 0;
  size_t explicit_flushes = 0;
  size_t reopens = 0;
  uint64_t total_flushes = 0;
  uint64_t total_compactions = 0;

  for (size_t op = 1; op <= kTotalOps; ++op) {
    const uint64_t roll = rng() % 100u;
    const size_t key_id = static_cast<size_t>(rng() % kKeySpace);
    const std::string key = MakeKey(key_id);

    WriteOptions wopts;
    wopts.sync_mode = (op % 5000 == 0) ? SyncMode::kSync : SyncMode::kNone;

    if (roll < 42u) {
      const size_t val_len = 8u + static_cast<size_t>(rng() % 96u);
      const std::string val =
          "v_" + std::to_string(op) + "_" + std::string(val_len, static_cast<char>('a' + (op % 26)));
      ASSERT_TRUE(db->Put(wopts, key, val).ok());
      model[key] = val;
      ++puts;
    } else if (roll < 62u) {
      ASSERT_TRUE(db->Delete(wopts, key).ok());
      model.erase(key);
      ++deletes;
    } else if (roll < 92u) {
      std::string actual;
      const Status s = db->Get(ReadOptions{}, key, &actual);
      const auto it = model.find(key);
      if (it == model.end()) {
        ASSERT_TRUE(s.IsNotFound()) << "op=" << op << " key=" << key;
      } else {
        ASSERT_TRUE(s.ok()) << "op=" << op << " key=" << key << " err=" << s.ToString();
        ASSERT_EQ(actual, it->second) << "op=" << op << " key=" << key;
      }
      ++gets;
    } else {
      // Bounded range scan starting at `key`.
      const size_t limit = 1u + static_cast<size_t>(rng() % 25u);
      auto db_it = db->NewIterator();
      auto map_it = model.lower_bound(key);
      db_it->Seek(key);
      size_t checked = 0;
      while (checked < limit && db_it->Valid() && map_it != model.end()) {
        ASSERT_EQ(db_it->key(), map_it->first) << "op=" << op;
        ASSERT_EQ(db_it->value(), map_it->second) << "op=" << op;
        db_it->Next();
        ++map_it;
        ++checked;
      }
      ASSERT_TRUE(db_it->status().ok()) << db_it->status().ToString();
      if (checked < limit) {
        ASSERT_FALSE(db_it->Valid()) << "op=" << op;
        ASSERT_EQ(map_it, model.end()) << "op=" << op;
      }
      ++scans;
    }

    if (op % 25000 == 0 && op < kTotalOps) {
      // Periodic explicit Flush checkpoint + full scan check.
      ASSERT_TRUE(db->Flush().ok());
      ++explicit_flushes;
      VerifyFullDbMatchesModel(db.get(), model);
    }

    if (op % 33333 == 0 && op < kTotalOps) {
      // Periodic durable sync + Close + Reopen checkpoint.
      ASSERT_TRUE(db->Put(WriteOptions{SyncMode::kSync}, MakeKey(kKeySpace + op),
                          "ckpt_" + std::to_string(op))
                      .ok());
      model[MakeKey(kKeySpace + op)] = "ckpt_" + std::to_string(op);
      ASSERT_TRUE(db->WaitForBackgroundWork().ok());
      const DBStats before_reopen = db->GetLevelStats();
      total_flushes += before_reopen.flush_count;
      total_compactions += before_reopen.compaction_count;
      db.reset();
      opts.create_if_missing = false;
      ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
      ++reopens;
      VerifyFullDbMatchesModel(db.get(), model);
    }
  }

  ASSERT_TRUE(db->WaitForBackgroundWork().ok());
  const DBStats final_stats = db->GetLevelStats();
  total_flushes += final_stats.flush_count;
  total_compactions += final_stats.compaction_count;
  const size_t sst_count = CountSstFiles(dir);
  std::cout << "[METRIC] 100k Differential Gate: puts=" << puts
            << ", deletes=" << deletes << ", gets=" << gets
            << ", scans=" << scans << ", explicit_flushes=" << explicit_flushes
            << ", reopens=" << reopens << ", total_flushes=" << total_flushes
            << ", total_compactions=" << total_compactions
            << ", sst_files=" << sst_count
            << ", live_keys=" << model.size() << "\n";
  // With M3 leveled compaction enabled, 100+ L0 flushes compact down into far
  // fewer sorted L1+ SSTables, so verify total flush and compaction counts.
  EXPECT_GE(total_flushes, 20u);
  EXPECT_GE(total_compactions, 1u);
  EXPECT_GE(sst_count, 1u);

  // Full scan verification before reopen.
  VerifyFullDbMatchesModel(db.get(), model);

  // Close + Reopen and verify full DB equality + every model key.
  db.reset();
  opts.create_if_missing = false;
  ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
  VerifyFullDbMatchesModel(db.get(), model);
}

TEST_F(DifferentialTest, MultiSSTableSnapshotAndTombstoneMasking) {
  const auto dir = DbDir("tombstone_masking");
  Options opts;
  opts.memtable_size_bytes = 4u * 1024u * 1024u;  // Explicit flushes only.

  uint64_t seq_v1 = 0;
  uint64_t seq_v2 = 0;
  uint64_t seq_del = 0;

  auto check_all_snapshots = [&](DB* db) {
    std::string val;
    ReadOptions ropts;

    ropts.snapshot_seq = seq_v1;
    ASSERT_TRUE(db->Get(ropts, "k", &val).ok());
    EXPECT_EQ(val, "v1");

    ropts.snapshot_seq = seq_v2;
    ASSERT_TRUE(db->Get(ropts, "k", &val).ok());
    EXPECT_EQ(val, "v2");

    ropts.snapshot_seq = seq_del;
    EXPECT_TRUE(db->Get(ropts, "k", &val).IsNotFound());

    ropts.snapshot_seq = std::nullopt;
    EXPECT_TRUE(db->Get(ropts, "k", &val).IsNotFound());

    // Iterator checks across snapshots.
    auto it_latest = db->NewIterator();
    it_latest->Seek("k");
    ASSERT_TRUE(it_latest->Valid());
    EXPECT_EQ(it_latest->key(), "z_survivor");
    EXPECT_EQ(it_latest->value(), "alive");

    ReadOptions snap_v1;
    snap_v1.snapshot_seq = seq_v1;
    auto it_v1 = db->NewIterator(snap_v1);
    it_v1->Seek("k");
    ASSERT_TRUE(it_v1->Valid());
    EXPECT_EQ(it_v1->key(), "k");
    EXPECT_EQ(it_v1->value(), "v1");

    ReadOptions snap_v2;
    snap_v2.snapshot_seq = seq_v2;
    auto it_v2 = db->NewIterator(snap_v2);
    it_v2->Seek("k");
    ASSERT_TRUE(it_v2->Valid());
    EXPECT_EQ(it_v2->key(), "k");
    EXPECT_EQ(it_v2->value(), "v2");

    ReadOptions snap_del;
    snap_del.snapshot_seq = seq_del;
    auto it_del = db->NewIterator(snap_del);
    it_del->Seek("k");
    EXPECT_FALSE(it_del->Valid());  // z_survivor written after seq_del
  };

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    WriteOptions wopts{SyncMode::kSync};

    // SST #1
    ASSERT_TRUE(db->Put(wopts, "k", "v1").ok());
    seq_v1 = db->LatestSequence();
    ASSERT_TRUE(db->Flush().ok());

    // SST #2
    ASSERT_TRUE(db->Put(wopts, "k", "v2").ok());
    seq_v2 = db->LatestSequence();
    ASSERT_TRUE(db->Flush().ok());

    // SST #3 (tombstone)
    ASSERT_TRUE(db->Delete(wopts, "k").ok());
    seq_del = db->LatestSequence();
    ASSERT_TRUE(db->Flush().ok());

    // Live survivor in MemTable sorting after "k".
    ASSERT_TRUE(db->Put(wopts, "z_survivor", "alive").ok());

    EXPECT_EQ(CountSstFiles(dir), 3u);
    check_all_snapshots(db.get());
  }

  // Reopen and verify identical snapshot and tombstone masking behavior.
  {
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    EXPECT_EQ(CountSstFiles(dir), 3u);
    check_all_snapshots(db.get());
  }
}

TEST_F(DifferentialTest, OrphanTmpSstCleanupOnOpen) {
  const auto dir = DbDir("orphan_tmp");
  {
    Options opts;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    ASSERT_TRUE(db->Put(WriteOptions{SyncMode::kSync}, "live", "yes").ok());
  }

  const auto orphan = dir / "999999.sst.tmp";
  {
    std::ofstream out(orphan, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << "partial_garbage_from_crash";
  }
  ASSERT_TRUE(std::filesystem::exists(orphan));

  Options opts;
  opts.create_if_missing = false;
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
  EXPECT_FALSE(std::filesystem::exists(orphan));

  std::string val;
  ASSERT_TRUE(db->Get(ReadOptions{}, "live", &val).ok());
  EXPECT_EQ(val, "yes");
}

TEST_F(DifferentialTest, ConcurrentReadsScansAndFlushing) {
  const auto dir = DbDir("concurrent_flush");
  constexpr size_t kWriters = 4;
  constexpr size_t kReaders = 4;
  constexpr size_t kWritesPerWriter = 600;
  constexpr size_t kKeysPerWriter = 150;

  std::vector<std::vector<bool>> expected_deleted(
      kWriters, std::vector<bool>(kKeysPerWriter, false));
  std::vector<std::vector<std::string>> expected_value(
      kWriters, std::vector<std::string>(kKeysPerWriter));

  {
    Options opts;
    opts.memtable_size_bytes = 32u * 1024u;  // Trigger many flushes under load.
    opts.bloom_bits_per_key = 10;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

    std::atomic<bool> writers_done{false};
    std::vector<std::thread> writers;
    std::vector<std::thread> readers;

    for (size_t w = 0; w < kWriters; ++w) {
      writers.emplace_back([&, w]() {
        WriteOptions wopts{SyncMode::kNone};
        for (size_t i = 0; i < kWritesPerWriter; ++i) {
          const size_t slot = i % kKeysPerWriter;
          const std::string key = "w" + std::to_string(w) + "_" + MakeKey(slot);
          if ((i / kKeysPerWriter) == 2) {
            ASSERT_TRUE(db->Delete(wopts, key).ok());
            expected_deleted[w][slot] = true;
            expected_value[w][slot].clear();
          } else {
            const std::string val =
                "val_" + std::to_string(w) + "_" + std::to_string(i) + "_" +
                std::string(64, 'x');
            ASSERT_TRUE(db->Put(wopts, key, val).ok());
            expected_deleted[w][slot] = false;
            expected_value[w][slot] = val;
          }
        }
      });
    }

    for (size_t r = 0; r < kReaders; ++r) {
      readers.emplace_back([&, r]() {
        std::string val;
        size_t rounds = 0;
        while (!writers_done.load(std::memory_order_acquire) || rounds < 5) {
          const std::string key =
              "w" + std::to_string((rounds + r) % kWriters) + "_" +
              MakeKey((rounds * 13 + r * 7) % kKeysPerWriter);
          const Status s = db->Get(ReadOptions{}, key, &val);
          EXPECT_TRUE(s.ok() || s.IsNotFound()) << s.ToString();

          auto it = db->NewIterator();
          it->Seek(key);
          std::string prev;
          size_t scanned = 0;
          while (it->Valid() && scanned < 20) {
            if (scanned > 0) {
              EXPECT_LT(prev, it->key());
            }
            prev.assign(it->key().data(), it->key().size());
            it->Next();
            ++scanned;
          }
          EXPECT_TRUE(it->status().ok()) << it->status().ToString();
          ++rounds;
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

    ASSERT_TRUE(db->Flush().ok());
    EXPECT_GT(db->GetLevelStats().flush_count, 3u);
    EXPECT_GE(CountSstFiles(dir), 1u);
  }

  // Reopen and verify final state matches every writer's last mutation.
  {
    Options opts;
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

    std::string val;
    for (size_t w = 0; w < kWriters; ++w) {
      for (size_t slot = 0; slot < kKeysPerWriter; ++slot) {
        const std::string key = "w" + std::to_string(w) + "_" + MakeKey(slot);
        const Status s = db->Get(ReadOptions{}, key, &val);
        if (expected_deleted[w][slot]) {
          EXPECT_TRUE(s.IsNotFound()) << key;
        } else {
          ASSERT_TRUE(s.ok()) << key << ": " << s.ToString();
          EXPECT_EQ(val, expected_value[w][slot]) << key;
        }
      }
    }
  }
}

}  // namespace
}  // namespace lsm
