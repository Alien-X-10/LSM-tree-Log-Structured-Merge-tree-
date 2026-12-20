#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

#include "lsm/db.h"

namespace lsm {
namespace {

class MetricsTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/lsm_metrics_test_XXXXXX";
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

  std::filesystem::path dir_;
};

void ExpectMonotonic(const EngineStats& prev, const EngineStats& cur) {
  EXPECT_GE(cur.flush_count, prev.flush_count);
  EXPECT_GE(cur.compaction_count, prev.compaction_count);
  EXPECT_GE(cur.user_bytes_written, prev.user_bytes_written);
  EXPECT_GE(cur.wal_bytes_written, prev.wal_bytes_written);
  EXPECT_GE(cur.flush_bytes_written, prev.flush_bytes_written);
  EXPECT_GE(cur.compaction_bytes_read, prev.compaction_bytes_read);
  EXPECT_GE(cur.compaction_bytes_written, prev.compaction_bytes_written);
  EXPECT_GE(cur.bloom_checks, prev.bloom_checks);
  EXPECT_GE(cur.bloom_negatives, prev.bloom_negatives);
  EXPECT_GE(cur.data_block_reads, prev.data_block_reads);
}

TEST_F(MetricsTest, CumulativeCountersStayMonotonicAcrossFlushesAndCompactions) {
  Options opts;
  opts.wal_sync_mode = SyncMode::kNone;
  opts.memtable_size_bytes = 32u * 1024u;
  opts.l0_compaction_trigger = 4u;
  opts.l1_max_bytes = 64u * 1024u;
  opts.level_size_multiplier = 4u;
  opts.max_sstable_bytes = 32u * 1024u;
  opts.bloom_bits_per_key = 10u;

  std::unique_ptr<DB> db;
  ASSERT_TRUE(DB::Open(opts, dir_, &db).ok());

  WriteOptions wopts;
  wopts.sync_mode = SyncMode::kNone;
  ReadOptions ropts;
  std::string val;

  EngineStats prev = db->GetStats();
  uint64_t expected_user_bytes = 0;
  uint64_t expected_wal_bytes = 0;
  const std::string payload(256, 'M');

  // Force multiple flushes and compactions while interleaving positive and
  // negative lookups to exercise live + retired SSTableReader telemetry sinks.
  for (int i = 0; i < 1200; ++i) {
    const std::string key = "key_" + std::to_string(i);
    ASSERT_TRUE(db->Put(wopts, key, payload).ok());
    expected_user_bytes += key.size() + payload.size();
    expected_wal_bytes += kWalHeaderSize + key.size() + payload.size();

    if (i % 15 == 0) {
      const Status missing = db->Get(ropts, "absent_" + std::to_string(i), &val);
      EXPECT_TRUE(missing.IsNotFound());
      const Status hit = db->Get(ropts, "key_" + std::to_string(i / 2), &val);
      EXPECT_TRUE(hit.ok());
    }
    if (i % 150 == 149) {
      const EngineStats snap = db->GetStats();
      ExpectMonotonic(prev, snap);
      prev = snap;
    }
  }

  ASSERT_TRUE(db->Flush().ok());
  ASSERT_TRUE(db->CompactAll().ok());

  // Issue additional lookups across the compacted readers.
  for (int i = 0; i < 100; ++i) {
    EXPECT_TRUE(db->Get(ropts, "never_existed_" + std::to_string(i), &val).IsNotFound());
    EXPECT_TRUE(db->Get(ropts, "key_" + std::to_string(i), &val).ok());
  }

  const EngineStats final_stats = db->GetStats();
  ExpectMonotonic(prev, final_stats);
  EXPECT_EQ(final_stats.user_bytes_written, expected_user_bytes);
  EXPECT_EQ(final_stats.wal_bytes_written, expected_wal_bytes);
  EXPECT_GT(final_stats.flush_count, 0u);
  EXPECT_GT(final_stats.flush_bytes_written, 0u);
  EXPECT_GT(final_stats.compaction_count, 0u);
  EXPECT_GT(final_stats.compaction_bytes_read, 0u);
  EXPECT_GT(final_stats.compaction_bytes_written, 0u);
  EXPECT_GT(final_stats.bloom_checks, 0u);
  EXPECT_GT(final_stats.bloom_negatives, 0u);
  EXPECT_GT(final_stats.data_block_reads, 0u);
  EXPECT_GT(final_stats.on_disk_sst_bytes, 0u);
  EXPECT_GE(final_stats.total_dir_bytes, final_stats.on_disk_sst_bytes);

  // Verify existing GetLevelStats() still agrees with GetStats().
  const DBStats level_stats = db->GetLevelStats();
  EXPECT_EQ(level_stats.flush_count, final_stats.flush_count);
  EXPECT_EQ(level_stats.compaction_count, final_stats.compaction_count);
  ASSERT_EQ(level_stats.levels.size(), final_stats.levels.size());

  // Reopen attaches stats sinks to recovered SSTableReaders.
  db.reset();
  opts.create_if_missing = false;
  ASSERT_TRUE(DB::Open(opts, dir_, &db).ok());
  const EngineStats after_reopen_0 = db->GetStats();
  EXPECT_GT(after_reopen_0.on_disk_sst_bytes, 0u);
  // Query an absent key that falls inside the live [min_user_key, max_user_key]
  // range so sorted-level binary search routes it to an SSTable Bloom filter.
  EXPECT_TRUE(db->Get(ropts, "key_500_missing", &val).IsNotFound());
  const EngineStats after_reopen_1 = db->GetStats();
  EXPECT_GT(after_reopen_1.bloom_checks, after_reopen_0.bloom_checks);
  EXPECT_GT(after_reopen_1.bloom_negatives, after_reopen_0.bloom_negatives);
}

}  // namespace
}  // namespace lsm
