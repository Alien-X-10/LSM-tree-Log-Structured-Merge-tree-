#include <gtest/gtest.h>

#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "lsm/db.h"
#include "lsm/fault_injection.h"
#include "lsm/version_set.h"
#include "lsm/wal.h"

namespace lsm {
namespace {

class ScopedFaultCallback {
 public:
  explicit ScopedFaultCallback(FaultInjectionCallback cb) {
    SetFaultInjectionCallback(cb);
  }
  ScopedFaultCallback(const ScopedFaultCallback&) = delete;
  ScopedFaultCallback& operator=(const ScopedFaultCallback&) = delete;
  ~ScopedFaultCallback() { SetFaultInjectionCallback(nullptr); }
};

std::atomic<int> g_target_point{0};
std::atomic<int> g_hit_count{0};
std::mutex g_hit_mu;
std::string g_last_context;

bool SingleShotFaultHook(FaultPoint point, std::string_view context) {
  if (static_cast<int>(point) !=
      g_target_point.load(std::memory_order_acquire)) {
    return false;
  }
  const int prev = g_hit_count.fetch_add(1, std::memory_order_acq_rel);
  if (prev == 0) {
    std::lock_guard<std::mutex> lock(g_hit_mu);
    g_last_context.assign(context.data(), context.size());
    return true;
  }
  return false;
}

void ResetFaultState(FaultPoint point) {
  g_hit_count.store(0, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(g_hit_mu);
    g_last_context.clear();
  }
  g_target_point.store(static_cast<int>(point), std::memory_order_release);
}

std::string LastFaultContext() {
  std::lock_guard<std::mutex> lock(g_hit_mu);
  return g_last_context;
}

std::string ReadWholeFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  EXPECT_TRUE(in.is_open()) << path;
  const std::streamsize size = in.tellg();
  EXPECT_GE(size, 0);
  std::string out(static_cast<size_t>(size), '\0');
  in.seekg(0, std::ios::beg);
  if (size > 0) {
    EXPECT_TRUE(in.read(out.data(), size).good());
  }
  return out;
}

void WriteWholeFile(const std::filesystem::path& path, const std::string& data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open()) << path;
  if (!data.empty()) {
    ASSERT_TRUE(
        out.write(data.data(), static_cast<std::streamsize>(data.size()))
            .good());
  }
  ASSERT_TRUE(out.flush().good());
}

std::vector<std::string> ListTmpFiles(const std::filesystem::path& dir) {
  std::vector<std::string> out;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    const std::string name = entry.path().filename().string();
    if (name.size() >= 4 && name.compare(name.size() - 4, 4, ".tmp") == 0) {
      out.push_back(name);
    }
  }
  return out;
}

std::vector<std::string> ListManifestFiles(const std::filesystem::path& dir) {
  std::vector<std::string> out;
  for (const auto& entry : std::filesystem::directory_iterator(dir)) {
    const std::string name = entry.path().filename().string();
    uint64_t id = 0;
    if (VersionSet::ParseManifestFileName(name, &id)) {
      out.push_back(name);
    }
  }
  return out;
}

std::string TrimNewline(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
    s.pop_back();
  }
  return s;
}

void VerifyExactState(DB* db,
                      const std::map<std::string, std::string>& live_model,
                      const std::vector<std::string>& deleted_keys) {
  ReadOptions ropts;
  std::string val;
  for (const auto& [k, expected] : live_model) {
    const Status s = db->Get(ropts, k, &val);
    ASSERT_TRUE(s.ok()) << "key=" << k << " status=" << s.ToString();
    EXPECT_EQ(val, expected) << "key=" << k;
  }
  for (const auto& dk : deleted_keys) {
    if (live_model.count(dk) != 0) {
      continue;
    }
    const Status s = db->Get(ropts, dk, &val);
    EXPECT_TRUE(s.IsNotFound())
        << "ghost resurrection for key=" << dk << " val=" << val
        << " status=" << s.ToString();
  }

  std::map<std::string, std::string> scanned;
  auto it = db->NewIterator(ropts);
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    scanned.emplace(std::string(it->key()), std::string(it->value()));
  }
  ASSERT_TRUE(it->status().ok()) << it->status().ToString();
  EXPECT_EQ(scanned, live_model);
}

class CrashFaultInjectionTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/lsm_crash_fi_XXXXXX";
    char* created = ::mkdtemp(tmpl);
    ASSERT_NE(created, nullptr);
    dir_ = created;
  }

  void TearDown() override {
    SetFaultInjectionCallback(nullptr);
    if (!dir_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(dir_, ec);
    }
  }

  Options BaseOptions() const {
    Options opts;
    opts.memtable_size_bytes = 64u * 1024u;
    opts.l0_compaction_trigger = 4;
    opts.l1_max_bytes = 128u * 1024u;
    opts.level_size_multiplier = 4;
    opts.max_sstable_bytes = 32u * 1024u;
    return opts;
  }

  std::filesystem::path dir_;
};

TEST_F(CrashFaultInjectionTest, FaultAfterSstTmpWriteLeavesTmpCleanedOnReopen) {
  std::map<std::string, std::string> model;
  std::vector<std::string> deleted_keys;
  WriteOptions wopts;
  wopts.sync_mode = SyncMode::kSync;

  std::string injected_tmp_path;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(BaseOptions(), dir_, &db).ok());

    for (int i = 0; i < 40; ++i) {
      const std::string k = "k" + std::to_string(i);
      const std::string v = "base_" + std::string(128, 'A' + (i % 26));
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
    }
    ASSERT_TRUE(db->Flush().ok());

    for (int i = 0; i < 15; ++i) {
      const std::string k = "k" + std::to_string(i);
      ASSERT_TRUE(db->Delete(wopts, k).ok());
      model.erase(k);
      deleted_keys.push_back(k);
    }
    for (int i = 40; i < 70; ++i) {
      const std::string k = "k" + std::to_string(i);
      const std::string v = "wal_" + std::string(128, 'a' + (i % 26));
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
    }

    ResetFaultState(FaultPoint::kAfterSstTmpWrite);
    ScopedFaultCallback guard(SingleShotFaultHook);
    const Status fs = db->Flush();
    EXPECT_TRUE(fs.IsIOError()) << fs.ToString();
    EXPECT_EQ(g_hit_count.load(), 1);
    injected_tmp_path = LastFaultContext();
    ASSERT_FALSE(injected_tmp_path.empty());
    EXPECT_TRUE(std::filesystem::exists(injected_tmp_path))
        << "expected leftover tmp file: " << injected_tmp_path;
  }

  // Reopen cleans up *.sst.tmp and recovers exact state from baseline SST + WAL.
  {
    Options opts = BaseOptions();
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir_, &db).ok());
    EXPECT_FALSE(std::filesystem::exists(injected_tmp_path));
    EXPECT_TRUE(ListTmpFiles(dir_).empty());
    VerifyExactState(db.get(), model, deleted_keys);

    // Subsequent writes and flush succeed cleanly.
    ASSERT_TRUE(db->Put(wopts, "post_recovery", "ok_tmp").ok());
    model["post_recovery"] = "ok_tmp";
    ASSERT_TRUE(db->Flush().ok());
    VerifyExactState(db.get(), model, deleted_keys);
  }
}

TEST_F(CrashFaultInjectionTest, FaultAfterSstRenameLeavesOrphanSstCleanedOnReopen) {
  std::map<std::string, std::string> model;
  std::vector<std::string> deleted_keys;
  WriteOptions wopts;
  wopts.sync_mode = SyncMode::kSync;

  std::string orphan_sst_path;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(BaseOptions(), dir_, &db).ok());

    for (int i = 0; i < 40; ++i) {
      const std::string k = "k" + std::to_string(i);
      const std::string v = "base_" + std::string(128, 'B' + (i % 20));
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
    }
    ASSERT_TRUE(db->Flush().ok());

    for (int i = 5; i < 20; ++i) {
      const std::string k = "k" + std::to_string(i);
      ASSERT_TRUE(db->Delete(wopts, k).ok());
      model.erase(k);
      deleted_keys.push_back(k);
    }
    for (int i = 40; i < 65; ++i) {
      const std::string k = "k" + std::to_string(i);
      const std::string v = "after_" + std::string(128, 'c' + (i % 20));
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
    }

    ResetFaultState(FaultPoint::kAfterSstRename);
    ScopedFaultCallback guard(SingleShotFaultHook);
    const Status fs = db->Flush();
    EXPECT_TRUE(fs.IsIOError()) << fs.ToString();
    EXPECT_EQ(g_hit_count.load(), 1);
    orphan_sst_path = LastFaultContext();
    ASSERT_FALSE(orphan_sst_path.empty());
    EXPECT_TRUE(std::filesystem::exists(orphan_sst_path))
        << "expected orphan renamed sst: " << orphan_sst_path;
  }

  {
    Options opts = BaseOptions();
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir_, &db).ok());
    EXPECT_FALSE(std::filesystem::exists(orphan_sst_path));
    EXPECT_TRUE(ListTmpFiles(dir_).empty());
    VerifyExactState(db.get(), model, deleted_keys);

    ASSERT_TRUE(db->Put(wopts, "post_recovery", "ok_rename").ok());
    model["post_recovery"] = "ok_rename";
    ASSERT_TRUE(db->Flush().ok());
    VerifyExactState(db.get(), model, deleted_keys);
  }
}

TEST_F(CrashFaultInjectionTest,
       FaultAfterManifestSyncLeavesUnreferencedManifestCleanedOnReopen) {
  std::map<std::string, std::string> model;
  std::vector<std::string> deleted_keys;
  WriteOptions wopts;
  wopts.sync_mode = SyncMode::kSync;

  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(BaseOptions(), dir_, &db).ok());
    for (int i = 0; i < 60; ++i) {
      const std::string k = "k" + std::to_string(i);
      const std::string v = "m_" + std::string(96, 'D' + (i % 18));
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
    }
    ASSERT_TRUE(db->Flush().ok());
    for (int i = 10; i < 25; ++i) {
      const std::string k = "k" + std::to_string(i);
      ASSERT_TRUE(db->Delete(wopts, k).ok());
      model.erase(k);
      deleted_keys.push_back(k);
    }
    ASSERT_TRUE(db->Flush().ok());
  }

  const std::string current_before = TrimNewline(ReadWholeFile(dir_ / "CURRENT"));
  std::string unreferenced_manifest_path;
  {
    Options opts = BaseOptions();
    opts.create_if_missing = false;
    ResetFaultState(FaultPoint::kAfterManifestSync);
    ScopedFaultCallback guard(SingleShotFaultHook);
    std::unique_ptr<DB> db;
    const Status os = DB::Open(opts, dir_, &db);
    EXPECT_TRUE(os.IsIOError()) << os.ToString();
    EXPECT_EQ(db, nullptr);
    EXPECT_EQ(g_hit_count.load(), 1);
    unreferenced_manifest_path = LastFaultContext();
    ASSERT_FALSE(unreferenced_manifest_path.empty());
    EXPECT_TRUE(std::filesystem::exists(unreferenced_manifest_path));
    EXPECT_EQ(TrimNewline(ReadWholeFile(dir_ / "CURRENT")), current_before);
  }

  {
    Options opts = BaseOptions();
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir_, &db).ok());

    const std::string active_after = TrimNewline(ReadWholeFile(dir_ / "CURRENT"));
    EXPECT_NE(active_after, current_before);
    EXPECT_FALSE(std::filesystem::exists(dir_ / current_before));
    EXPECT_EQ(ListManifestFiles(dir_), (std::vector<std::string>{active_after}));
    EXPECT_TRUE(ListTmpFiles(dir_).empty());
    VerifyExactState(db.get(), model, deleted_keys);

    ASSERT_TRUE(db->Put(wopts, "post_manifest", "ok").ok());
    model["post_manifest"] = "ok";
    ASSERT_TRUE(db->Flush().ok());
    VerifyExactState(db.get(), model, deleted_keys);
  }
}

TEST_F(CrashFaultInjectionTest,
       FaultAfterFlushManifestCommitRetainsOldWalWithoutGhostResurrection) {
  std::map<std::string, std::string> model;
  std::vector<std::string> deleted_keys;
  WriteOptions wopts;
  wopts.sync_mode = SyncMode::kSync;

  std::string retained_wal_path;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(BaseOptions(), dir_, &db).ok());

    // Batch 1: base keys flushed cleanly.
    for (int i = 0; i < 40; ++i) {
      const std::string k = "k" + std::to_string(i);
      const std::string v = "v1_" + std::string(64, 'E' + (i % 15));
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
    }
    ASSERT_TRUE(db->Flush().ok());

    // Batch 2: overwrite and delete older keys, then fault right after MANIFEST
    // commits this flush and BEFORE old WAL is unlinked.
    for (int i = 0; i < 15; ++i) {
      const std::string k = "k" + std::to_string(i);
      ASSERT_TRUE(db->Delete(wopts, k).ok());
      model.erase(k);
      deleted_keys.push_back(k);
    }
    for (int i = 15; i < 30; ++i) {
      const std::string k = "k" + std::to_string(i);
      const std::string v = "v2_" + std::string(64, 'f' + (i % 15));
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
    }

    ResetFaultState(FaultPoint::kAfterFlushManifestCommit);
    ScopedFaultCallback guard(SingleShotFaultHook);
    const Status fs = db->Flush();
    EXPECT_TRUE(fs.IsIOError()) << fs.ToString();
    EXPECT_EQ(g_hit_count.load(), 1);
    retained_wal_path = LastFaultContext();
    ASSERT_FALSE(retained_wal_path.empty());
    EXPECT_TRUE(std::filesystem::exists(retained_wal_path));
  }

  // Reopen removes obsolete WAL (id < log_number), keeps all newer overwrites
  // and deletes intact with zero ghost resurrections.
  {
    Options opts = BaseOptions();
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir_, &db).ok());
    EXPECT_FALSE(std::filesystem::exists(retained_wal_path));
    EXPECT_TRUE(ListTmpFiles(dir_).empty());
    VerifyExactState(db.get(), model, deleted_keys);

    ASSERT_TRUE(db->Put(wopts, "post_wal", "ok").ok());
    model["post_wal"] = "ok";
    ASSERT_TRUE(db->Flush().ok());
    VerifyExactState(db.get(), model, deleted_keys);
  }
}

TEST_F(CrashFaultInjectionTest,
       CombinedOrphansAndTruncatedWalTailAlongsideCommittedSstables) {
  std::map<std::string, std::string> model;
  std::vector<std::string> deleted_keys;
  WriteOptions wopts;
  wopts.sync_mode = SyncMode::kSync;

  std::filesystem::path live_wal_path;
  uint64_t valid_wal_size = 0;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(BaseOptions(), dir_, &db).ok());
    for (int i = 0; i < 60; ++i) {
      const std::string k = "k" + std::to_string(i);
      const std::string v = "sst_" + std::string(128, 'G' + (i % 16));
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
    }
    ASSERT_TRUE(db->Flush().ok());

    for (int i = 0; i < 20; ++i) {
      const std::string k = "k" + std::to_string(i);
      ASSERT_TRUE(db->Delete(wopts, k).ok());
      model.erase(k);
      deleted_keys.push_back(k);
    }
    for (int i = 60; i < 80; ++i) {
      const std::string k = "k" + std::to_string(i);
      const std::string v = "live_wal_" + std::to_string(i);
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
    }

    // Find the newest live WAL path and append one more record to truncate.
    uint64_t max_wal_id = 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir_)) {
      const std::string name = entry.path().filename().string();
      if (name.size() > 4 && name.compare(name.size() - 4, 4, ".wal") == 0) {
        const uint64_t id = std::stoull(name.substr(0, name.size() - 4));
        if (id >= max_wal_id) {
          max_wal_id = id;
          live_wal_path = entry.path();
        }
      }
    }
    ASSERT_FALSE(live_wal_path.empty());
    valid_wal_size = std::filesystem::file_size(live_wal_path);
    ASSERT_TRUE(db->Put(wopts, "torn_key", "torn_payload_value_123456").ok());
  }

  // Chop the final WAL record mid-payload.
  const std::string wal_bytes = ReadWholeFile(live_wal_path);
  ASSERT_GT(wal_bytes.size(), valid_wal_size + kWalHeaderSize + 4);
  WriteWholeFile(live_wal_path,
                 wal_bytes.substr(0, valid_wal_size + kWalHeaderSize + 4));

  // Plant leftover temp files and orphan SSTable/MANIFEST artifacts.
  WriteWholeFile(dir_ / "CURRENT.tmp", "MANIFEST-999999\n");
  WriteWholeFile(dir_ / "MANIFEST-999999.tmp", "partial_manifest_bytes");
  WriteWholeFile(dir_ / "999998.sst.tmp", "partial_sst_bytes");
  WriteWholeFile(dir_ / "999999.sst", "orphan_complete_sst");
  WriteWholeFile(dir_ / "MANIFEST-999999", "orphan_unreferenced_manifest");

  {
    Options opts = BaseOptions();
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir_, &db).ok());

    EXPECT_FALSE(std::filesystem::exists(dir_ / "CURRENT.tmp"));
    EXPECT_FALSE(std::filesystem::exists(dir_ / "MANIFEST-999999.tmp"));
    EXPECT_FALSE(std::filesystem::exists(dir_ / "999998.sst.tmp"));
    EXPECT_FALSE(std::filesystem::exists(dir_ / "999999.sst"));
    EXPECT_FALSE(std::filesystem::exists(dir_ / "MANIFEST-999999"));
    EXPECT_TRUE(ListTmpFiles(dir_).empty());
    EXPECT_EQ(ListManifestFiles(dir_).size(), 1u);
    EXPECT_EQ(std::filesystem::file_size(live_wal_path), valid_wal_size);

    deleted_keys.push_back("torn_key");
    VerifyExactState(db.get(), model, deleted_keys);

    ASSERT_TRUE(db->Put(wopts, "after_all_orphans", "ok").ok());
    model["after_all_orphans"] = "ok";
    ASSERT_TRUE(db->Flush().ok());
    VerifyExactState(db.get(), model, deleted_keys);
  }
}

TEST_F(CrashFaultInjectionTest,
       RecoveryAdvancesNextFileIdPastLiveWalHigherThanManifest) {
  std::map<std::string, std::string> model;
  WriteOptions wopts;
  wopts.sync_mode = SyncMode::kSync;

  uint64_t seq_after_flush = 0;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(BaseOptions(), dir_, &db).ok());
    for (int i = 0; i < 20; ++i) {
      const std::string k = "base_" + std::to_string(i);
      const std::string v = "val_" + std::to_string(i);
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
    }
    ASSERT_TRUE(db->Flush().ok());
    seq_after_flush = db->LatestSequence();
  }

  // Simulate a live WAL with an ID higher than MANIFEST's persisted next_file_id
  // (as happens when compaction allocates SSTable IDs concurrently with
  // FreezeMemTableLocked allocating a WAL ID and SIGKILL lands before commit).
  const std::filesystem::path high_wal = dir_ / "000010.wal";
  {
    std::unique_ptr<WALWriter> writer;
    ASSERT_TRUE(WALWriter::Open(high_wal, SyncMode::kSync, &writer).ok());
    for (int i = 0; i < 5; ++i) {
      WalRecord rec;
      rec.op_type = OpType::kPut;
      rec.seq_no = seq_after_flush + 1 + static_cast<uint64_t>(i);
      rec.key = "high_wal_" + std::to_string(i);
      rec.value = "durable_high_" + std::to_string(i);
      ASSERT_TRUE(writer->Append(rec).ok());
      model[rec.key] = rec.value;
    }
    ASSERT_TRUE(writer->Close().ok());
  }

  // Reopen and allocate > 15 file IDs across flushes; active WAL must never
  // collide with a newly allocated WAL ID and get unlinked prematurely.
  {
    Options opts = BaseOptions();
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir_, &db).ok());
    VerifyExactState(db.get(), model, {});

    for (int round = 0; round < 10; ++round) {
      const std::string k = "round_" + std::to_string(round);
      const std::string v = "rval_" + std::string(64, 'H' + round);
      ASSERT_TRUE(db->Put(wopts, k, v).ok());
      model[k] = v;
      ASSERT_TRUE(db->Flush().ok());
    }
  }

  {
    Options opts = BaseOptions();
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir_, &db).ok());
    VerifyExactState(db.get(), model, {});
  }
}

TEST_F(CrashFaultInjectionTest,
       IdempotentReplaySkipsStaleRecordsAlreadyCommitted) {
  std::map<std::string, std::string> model;
  std::vector<std::string> deleted_keys;
  WriteOptions wopts;
  wopts.sync_mode = SyncMode::kSync;

  uint64_t flushed_seq = 0;
  {
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(BaseOptions(), dir_, &db).ok());
    ASSERT_TRUE(db->Put(wopts, "k_over", "v1_stale").ok());
    ASSERT_TRUE(db->Put(wopts, "k_del", "alive_before").ok());
    ASSERT_TRUE(db->Put(wopts, "k_over", "v2_final").ok());
    ASSERT_TRUE(db->Delete(wopts, "k_del").ok());
    ASSERT_TRUE(db->Flush().ok());
    flushed_seq = db->LatestSequence();
    model["k_over"] = "v2_final";
    deleted_keys.push_back("k_del");
  }

  // Inject stale duplicate WAL records (seq_no <= flushed_seq) plus one newer
  // valid record (seq_no > flushed_seq) into the live WAL.
  std::filesystem::path live_wal_path;
  uint64_t max_wal_id = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir_)) {
    const std::string name = entry.path().filename().string();
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".wal") == 0) {
      const uint64_t id = std::stoull(name.substr(0, name.size() - 4));
      if (id >= max_wal_id) {
        max_wal_id = id;
        live_wal_path = entry.path();
      }
    }
  }
  ASSERT_FALSE(live_wal_path.empty());
  {
    std::unique_ptr<WALWriter> writer;
    ASSERT_TRUE(WALWriter::Open(live_wal_path, SyncMode::kSync, &writer).ok());

    WalRecord stale_put;
    stale_put.op_type = OpType::kPut;
    stale_put.seq_no = 1;
    stale_put.key = "k_over";
    stale_put.value = "v1_stale";
    ASSERT_TRUE(writer->Append(stale_put).ok());

    WalRecord stale_resurrect;
    stale_resurrect.op_type = OpType::kPut;
    stale_resurrect.seq_no = 2;
    stale_resurrect.key = "k_del";
    stale_resurrect.value = "alive_before";
    ASSERT_TRUE(writer->Append(stale_resurrect).ok());

    WalRecord fresh_put;
    fresh_put.op_type = OpType::kPut;
    fresh_put.seq_no = flushed_seq + 1;
    fresh_put.key = "k_fresh";
    fresh_put.value = "v_fresh";
    ASSERT_TRUE(writer->Append(fresh_put).ok());
    model["k_fresh"] = "v_fresh";
    ASSERT_TRUE(writer->Close().ok());
  }

  {
    Options opts = BaseOptions();
    opts.create_if_missing = false;
    std::unique_ptr<DB> db;
    ASSERT_TRUE(DB::Open(opts, dir_, &db).ok());
    VerifyExactState(db.get(), model, deleted_keys);
  }
}

}  // namespace
}  // namespace lsm
