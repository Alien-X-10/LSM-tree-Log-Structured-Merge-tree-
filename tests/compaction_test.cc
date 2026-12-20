#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "lsm/db.h"
#include "lsm/version_set.h"

namespace lsm {
namespace {

std::string MakeKey(size_t id) {
  std::ostringstream oss;
  oss << "key_" << std::setw(6) << std::setfill('0') << id;
  return oss.str();
}

std::string MakeValue(size_t id, size_t tag, size_t size = 400) {
  std::string out = "v" + std::to_string(tag) + "_" + std::to_string(id) + "_";
  if (out.size() < size) {
    out.append(size - out.size(), static_cast<char>('a' + ((id + tag) % 26)));
  }
  return out;
}

uint64_t TotalSstBytes(const DBStats& stats) {
  uint64_t total = 0;
  for (const auto& level : stats.levels) {
    total += level.total_bytes;
  }
  return total;
}

void PrintStats(const char* label, const DBStats& stats) {
  std::cout << "[METRIC] " << label << ": flushes=" << stats.flush_count
            << ", compactions=" << stats.compaction_count;
  for (const auto& l : stats.levels) {
    std::cout << ", L" << l.level << "=" << l.file_count << "(" << l.total_bytes
              << "B)";
  }
  std::cout << "\n";
}

class CompactionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/lsm_compact_test_XXXXXX";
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

  void VerifyMatchesModel(
      DB* db,
      const std::map<std::string, std::string>& model) const {
    std::string val;
    for (const auto& [k, expected] : model) {
      const Status s = db->Get(ReadOptions{}, k, &val);
      ASSERT_TRUE(s.ok()) << "missing key=" << k << " err=" << s.ToString();
      ASSERT_EQ(val, expected) << "mismatch key=" << k;
    }

    auto it = db->NewIterator();
    auto mit = model.begin();
    for (it->SeekToFirst(); it->Valid() && mit != model.end();
         it->Next(), ++mit) {
      ASSERT_EQ(it->key(), mit->first);
      ASSERT_EQ(it->value(), mit->second);
    }
    EXPECT_TRUE(it->status().ok()) << it->status().ToString();
    EXPECT_FALSE(it->Valid());
    EXPECT_EQ(mit, model.end());
  }

  std::filesystem::path root_;
};

TEST_F(CompactionTest, MultiLevelCascadeAndNonOverlappingInvariants) {
  const auto dir = DbDir("cascade");
  Options opts;
  opts.num_levels = 4;
  opts.memtable_size_bytes = 32u * 1024u;
  opts.l0_compaction_trigger = 4;
  opts.l1_max_bytes = 128u * 1024u;
  opts.level_size_multiplier = 4;
  opts.max_sstable_bytes = 32u * 1024u;

  std::map<std::string, std::string> model;
  constexpr size_t kNumKeys = 3000;

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    WriteOptions wopts{SyncMode::kNone};

    for (size_t i = 0; i < kNumKeys; ++i) {
      // Interleave keys so L0 SSTables overlap heavily and cascade into L1 & L2.
      const size_t idx = (i * 733) % kNumKeys;
      const std::string key = MakeKey(idx);
      const std::string val = MakeValue(idx, 1, 400);
      ASSERT_TRUE(db->Put(wopts, key, val).ok());
      model[key] = val;
    }
    ASSERT_TRUE(db->Flush().ok());

    const DBStats stats = db->GetLevelStats();
    PrintStats("MultiLevelCascade", stats);
    EXPECT_GE(stats.levels[1].file_count, 2u);
    EXPECT_GE(stats.levels[2].file_count, 2u);
    VerifyMatchesModel(db.get(), model);
  }

  // Reopen: VersionSet::Recover validates non-overlapping invariants on L1/L2/L3.
  {
    VersionSet vs(dir, opts.num_levels);
    ASSERT_TRUE(vs.Recover().ok());
    const auto v = vs.current();
    ASSERT_TRUE(v->ValidateInvariants().ok());
    for (uint32_t level = 1; level < v->num_levels(); ++level) {
      const auto& files = v->levels[level];
      for (size_t i = 1; i < files.size(); ++i) {
        EXPECT_LT(files[i - 1]->max_user_key, files[i]->min_user_key)
            << "level=" << level << " index=" << i;
      }
    }
  }

  {
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    VerifyMatchesModel(db.get(), model);
  }
}

TEST_F(CompactionTest, ZeroGhostResurrectionAndSpaceReclamation) {
  const auto dir = DbDir("ghost_resurrection");
  Options opts;
  opts.num_levels = 3;  // L0, L1, L2 (bottommost)
  opts.memtable_size_bytes = 64u * 1024u;
  opts.l0_compaction_trigger = 100;  // Control L0->L1 manually in this test.
  opts.l1_max_bytes = 1024u * 1024u;
  opts.level_size_multiplier = 4;
  opts.max_sstable_bytes = 64u * 1024u;

  constexpr size_t kNumKeys = 1000;
  constexpr size_t kDeleteCount = 800;
  std::map<std::string, std::string> model;
  uint64_t bytes_with_data = 0;

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    WriteOptions wopts{SyncMode::kNone};

    for (size_t i = 0; i < kNumKeys; ++i) {
      const std::string key = MakeKey(i);
      const std::string val = MakeValue(i, 1, 450);
      ASSERT_TRUE(db->Put(wopts, key, val).ok());
      model[key] = val;
    }
    ASSERT_TRUE(db->CompactAll().ok());

    const DBStats base_stats = db->GetLevelStats();
    PrintStats("GhostGate_AfterSeedL2", base_stats);
    EXPECT_EQ(base_stats.levels[0].file_count, 0u);
    EXPECT_EQ(base_stats.levels[1].file_count, 0u);
    ASSERT_GT(base_stats.levels[2].file_count, 0u);
    bytes_with_data = TotalSstBytes(base_stats);

    // Delete 800 of the 1,000 L2 keys, flush tombstones to L0, compact L0->L1 ONLY.
    for (size_t i = 0; i < kDeleteCount; ++i) {
      const std::string key = MakeKey(i);
      ASSERT_TRUE(db->Delete(wopts, key).ok());
      model.erase(key);
    }
    ASSERT_TRUE(db->Flush().ok());
    ASSERT_TRUE(db->CompactLevel(0).ok());

    const DBStats mid_stats = db->GetLevelStats();
    PrintStats("GhostGate_AfterL0ToL1Only", mid_stats);
    EXPECT_EQ(mid_stats.levels[0].file_count, 0u);
    EXPECT_GT(mid_stats.levels[1].file_count, 0u);  // tombstones preserved in L1!
    EXPECT_GT(mid_stats.levels[2].file_count, 0u);

    std::string val;
    for (size_t i = 0; i < kDeleteCount; ++i) {
      EXPECT_TRUE(db->Get(ReadOptions{}, MakeKey(i), &val).IsNotFound())
          << "ghost resurrection for key=" << MakeKey(i);
    }
    VerifyMatchesModel(db.get(), model);
  }

  // Reopen and verify L1 tombstones still mask L2 keys.
  {
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    std::string val;
    for (size_t i = 0; i < kDeleteCount; ++i) {
      EXPECT_TRUE(db->Get(ReadOptions{}, MakeKey(i), &val).IsNotFound());
    }
    VerifyMatchesModel(db.get(), model);

    // Now compact down to bottommost level L2: tombstones must be reclaimed.
    ASSERT_TRUE(db->CompactAll().ok());
    const DBStats after_gc = db->GetLevelStats();
    PrintStats("GhostGate_AfterBottommostGC", after_gc);
    const uint64_t bytes_after_gc = TotalSstBytes(after_gc);
    EXPECT_EQ(after_gc.levels[0].file_count, 0u);
    EXPECT_EQ(after_gc.levels[1].file_count, 0u);
    EXPECT_LT(bytes_after_gc, bytes_with_data);
    std::cout << "[METRIC] SpaceReclamation: before=" << bytes_with_data
              << "B, after=" << bytes_after_gc << "B, reclaimed="
              << (bytes_with_data - bytes_after_gc) << "B\n";

    for (size_t i = 0; i < kDeleteCount; ++i) {
      EXPECT_TRUE(db->Get(ReadOptions{}, MakeKey(i), &val).IsNotFound());
    }
    VerifyMatchesModel(db.get(), model);
  }
}

TEST_F(CompactionTest, SnapshotPinningPreservesVersionsUntilRelease) {
  const auto dir = DbDir("snapshot_pinning");
  Options opts;
  opts.num_levels = 3;
  opts.memtable_size_bytes = 256u * 1024u;
  opts.l0_compaction_trigger = 100;
  opts.l1_max_bytes = 1024u * 1024u;
  opts.level_size_multiplier = 4;
  opts.max_sstable_bytes = 128u * 1024u;

  constexpr size_t kBulkKeys = 400;

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
  WriteOptions wopts{SyncMode::kNone};

  // Version 1
  ASSERT_TRUE(db->Put(wopts, "k", "v1").ok());
  for (size_t i = 0; i < kBulkKeys; ++i) {
    ASSERT_TRUE(db->Put(wopts, MakeKey(i), MakeValue(i, 1, 512)).ok());
  }
  const Snapshot* snap1 = db->GetSnapshot();

  // Version 2
  ASSERT_TRUE(db->Put(wopts, "k", "v2").ok());
  for (size_t i = 0; i < kBulkKeys; ++i) {
    ASSERT_TRUE(db->Put(wopts, MakeKey(i), MakeValue(i, 2, 512)).ok());
  }
  const Snapshot* snap2 = db->GetSnapshot();

  // Delete all
  ASSERT_TRUE(db->Delete(wopts, "k").ok());
  for (size_t i = 0; i < kBulkKeys; ++i) {
    ASSERT_TRUE(db->Delete(wopts, MakeKey(i)).ok());
  }

  // Compact all the way to bottommost L2 while snap1 & snap2 are pinned.
  ASSERT_TRUE(db->CompactAll().ok());
  const DBStats pinned_stats = db->GetLevelStats();
  PrintStats("SnapshotPinning_Pinned", pinned_stats);
  const uint64_t bytes_while_pinned = TotalSstBytes(pinned_stats);
  EXPECT_GT(bytes_while_pinned, 0u);

  std::string val;
  ASSERT_TRUE(db->Get(ReadOptions{snap1->seq}, "k", &val).ok());
  EXPECT_EQ(val, "v1");
  ASSERT_TRUE(db->Get(ReadOptions{snap2->seq}, "k", &val).ok());
  EXPECT_EQ(val, "v2");
  EXPECT_TRUE(db->Get(ReadOptions{}, "k", &val).IsNotFound());
  ASSERT_TRUE(db->Get(ReadOptions{snap1->seq}, MakeKey(10), &val).ok());
  EXPECT_EQ(val, MakeValue(10, 1, 512));
  ASSERT_TRUE(db->Get(ReadOptions{snap2->seq}, MakeKey(10), &val).ok());
  EXPECT_EQ(val, MakeValue(10, 2, 512));
  EXPECT_TRUE(db->Get(ReadOptions{}, MakeKey(10), &val).IsNotFound());

  // Release snapshots and force a covering compaction pass through L2.
  db->ReleaseSnapshot(snap1);
  db->ReleaseSnapshot(snap2);
  ASSERT_TRUE(db->Put(wopts, "k", "final").ok());
  ASSERT_TRUE(db->Delete(wopts, "k").ok());
  ASSERT_TRUE(db->Put(wopts, MakeKey(0), "t0").ok());
  ASSERT_TRUE(db->Delete(wopts, MakeKey(0)).ok());
  ASSERT_TRUE(db->Put(wopts, MakeKey(kBulkKeys - 1), "tz").ok());
  ASSERT_TRUE(db->Delete(wopts, MakeKey(kBulkKeys - 1)).ok());
  ASSERT_TRUE(db->CompactAll().ok());

  const DBStats released_stats = db->GetLevelStats();
  PrintStats("SnapshotPinning_AfterRelease", released_stats);
  const uint64_t bytes_after_release = TotalSstBytes(released_stats);
  EXPECT_LT(bytes_after_release, bytes_while_pinned);
  std::cout << "[METRIC] SnapshotGC: pinned=" << bytes_while_pinned
            << "B, released=" << bytes_after_release << "B\n";

  EXPECT_TRUE(db->Get(ReadOptions{}, "k", &val).IsNotFound());
  EXPECT_TRUE(db->Get(ReadOptions{}, MakeKey(10), &val).IsNotFound());
}

TEST_F(CompactionTest, OrphanFileGarbageCollectionOnCrashRestart) {
  const auto dir = DbDir("orphan_gc");
  {
    Options opts;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());
    WriteOptions wopts{SyncMode::kSync};
    ASSERT_TRUE(db->Put(wopts, "keep_1", "value_1").ok());
    ASSERT_TRUE(db->Put(wopts, "keep_2", "value_2").ok());
    ASSERT_TRUE(db->Flush().ok());
  }

  // Plant fake orphan SSTable, tmp files, and an obsolete WAL (000001.wal < log_number).
  const auto orphan_sst = dir / "999999.sst";
  const auto orphan_sst_tmp = dir / "999998.sst.tmp";
  const auto orphan_cur_tmp = dir / "CURRENT.tmp";
  const auto obsolete_wal = dir / "000001.wal";

  for (const auto& p :
       {orphan_sst, orphan_sst_tmp, orphan_cur_tmp, obsolete_wal}) {
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << "orphan_garbage";
    ASSERT_TRUE(out.flush().good());
    ASSERT_TRUE(std::filesystem::exists(p));
  }

  Options opts;
  opts.create_if_missing = false;
  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

  EXPECT_FALSE(std::filesystem::exists(orphan_sst));
  EXPECT_FALSE(std::filesystem::exists(orphan_sst_tmp));
  EXPECT_FALSE(std::filesystem::exists(orphan_cur_tmp));
  EXPECT_FALSE(std::filesystem::exists(obsolete_wal));

  std::string val;
  ASSERT_TRUE(db->Get(ReadOptions{}, "keep_1", &val).ok());
  EXPECT_EQ(val, "value_1");
  ASSERT_TRUE(db->Get(ReadOptions{}, "keep_2", &val).ok());
  EXPECT_EQ(val, "value_2");
}

TEST_F(CompactionTest, ConcurrentBackgroundCompactionStress) {
  const auto dir = DbDir("concurrent_compaction");
  Options opts;
  opts.num_levels = 4;
  opts.memtable_size_bytes = 32u * 1024u;
  opts.l0_compaction_trigger = 4;
  opts.l1_max_bytes = 64u * 1024u;
  opts.level_size_multiplier = 4;
  opts.max_sstable_bytes = 32u * 1024u;

  constexpr size_t kWriters = 4;
  constexpr size_t kPointReaders = 4;
  constexpr size_t kScanReaders = 2;
  constexpr size_t kWritesPerWriter = 1000;
  constexpr size_t kKeysPerWriter = 200;

  std::vector<std::vector<bool>> expected_deleted(
      kWriters, std::vector<bool>(kKeysPerWriter, false));
  std::vector<std::vector<std::string>> expected_value(
      kWriters, std::vector<std::string>(kKeysPerWriter));

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

    std::atomic<bool> writers_done{false};
    std::vector<std::thread> writers;
    std::vector<std::thread> readers;
    std::vector<std::thread> scanners;

    for (size_t w = 0; w < kWriters; ++w) {
      writers.emplace_back([&, w]() {
        WriteOptions wopts{SyncMode::kNone};
        for (size_t i = 0; i < kWritesPerWriter; ++i) {
          const size_t slot = i % kKeysPerWriter;
          const std::string key = "w" + std::to_string(w) + "_" + MakeKey(slot);
          if ((i / kKeysPerWriter) == 3) {
            const Status s = db->Delete(wopts, key);
            ASSERT_TRUE(s.ok()) << s.ToString();
            expected_deleted[w][slot] = true;
            expected_value[w][slot].clear();
          } else {
            const std::string val =
                "val_" + std::to_string(w) + "_" + std::to_string(i) + "_" +
                std::string(180, static_cast<char>('a' + ((w + i) % 26)));
            const Status s = db->Put(wopts, key, val);
            ASSERT_TRUE(s.ok()) << s.ToString();
            expected_deleted[w][slot] = false;
            expected_value[w][slot] = val;
          }
        }
      });
    }

    for (size_t r = 0; r < kPointReaders; ++r) {
      readers.emplace_back([&, r]() {
        std::string val;
        size_t iter = 0;
        while (!writers_done.load(std::memory_order_acquire) || iter < 10) {
          const Snapshot* snap = (iter % 20 == 0) ? db->GetSnapshot() : nullptr;
          ReadOptions ropts;
          if (snap != nullptr) {
            ropts.snapshot_seq = snap->seq;
          }
          const std::string key =
              "w" + std::to_string((iter + r) % kWriters) + "_" +
              MakeKey((iter * 17 + r * 31) % kKeysPerWriter);
          const Status s = db->Get(ropts, key, &val);
          EXPECT_TRUE(s.ok() || s.IsNotFound()) << s.ToString();
          if (snap != nullptr) {
            db->ReleaseSnapshot(snap);
          }
          ++iter;
        }
      });
    }

    for (size_t sc = 0; sc < kScanReaders; ++sc) {
      scanners.emplace_back([&, sc]() {
        size_t round = 0;
        while (!writers_done.load(std::memory_order_acquire) || round < 3) {
          auto it = db->NewIterator();
          const std::string start =
              "w" + std::to_string((round + sc) % kWriters) + "_" +
              MakeKey((round * 23) % kKeysPerWriter);
          std::string prev;
          size_t count = 0;
          for (it->Seek(start); it->Valid() && count < 40; it->Next(), ++count) {
            if (count > 0) {
              EXPECT_LT(prev, it->key());
            }
            prev.assign(it->key().data(), it->key().size());
          }
          EXPECT_TRUE(it->status().ok()) << it->status().ToString();
          ++round;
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
    for (auto& th : scanners) {
      th.join();
    }

    ASSERT_TRUE(db->Flush().ok());
    const DBStats stats = db->GetLevelStats();
    PrintStats("ConcurrentCompactionStress", stats);
    EXPECT_GT(stats.flush_count, 0u);
    EXPECT_GT(stats.compaction_count, 0u);
  }

  // Reopen and verify every acknowledged mutation survived background compaction.
  {
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir, &db).ok());

    std::string val;
    for (size_t w = 0; w < kWriters; ++w) {
      for (size_t slot = 0; slot < kKeysPerWriter; ++slot) {
        const std::string key = "w" + std::to_string(w) + "_" + MakeKey(slot);
        const Status s = db->Get(ReadOptions{}, key, &val);
        if (expected_deleted[w][slot]) {
          EXPECT_TRUE(s.IsNotFound()) << "key=" << key;
        } else {
          ASSERT_TRUE(s.ok()) << "key=" << key << " err=" << s.ToString();
          EXPECT_EQ(val, expected_value[w][slot]) << "key=" << key;
        }
      }
    }
  }
}

}  // namespace
}  // namespace lsm
