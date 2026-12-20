#include "lsm/db.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "lsm/compaction.h"
#include "lsm/fault_injection.h"
#include "lsm/internal_key.h"
#include "lsm/memtable.h"
#include "lsm/merging_iterator.h"
#include "lsm/sstable.h"
#include "lsm/version_set.h"

namespace lsm {
namespace {

constexpr size_t kMaxGroupCommitRequests = 64;
constexpr size_t kMaxGroupCommitBytes = 1024u * 1024u;  // 1 MiB

Status MakeIOError(const std::string& context, int err) {
  return Status::IOError(context + ": " + std::system_category().message(err));
}

bool IsValidSyncMode(SyncMode mode) noexcept {
  return mode == SyncMode::kNone || mode == SyncMode::kSync ||
         mode == SyncMode::kGroupCommit;
}

Status FsyncFile(int fd) {
  while (::fsync(fd) != 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("fsync failed", errno);
  }
  return Status::Ok();
}

Status CloseFd(int fd) {
  if (fd < 0) {
    return Status::Ok();
  }
  while (::close(fd) != 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("close failed", errno);
  }
  return Status::Ok();
}

Status FsyncDir(const std::filesystem::path& dir_path) {
  const std::filesystem::path target =
      dir_path.empty() ? std::filesystem::path(".") : dir_path;
  int dir_fd = -1;
  while ((dir_fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) <
         0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("open directory failed for " + target.string(), errno);
  }

  const Status sync_status = FsyncFile(dir_fd);
  const Status close_status = CloseFd(dir_fd);
  if (!sync_status.ok()) {
    return sync_status;
  }
  return close_status;
}

std::filesystem::path CleanDbPath(const std::filesystem::path& raw_path) {
  std::filesystem::path clean = raw_path.lexically_normal();
  if (clean.filename().empty() && clean.has_parent_path() &&
      clean != clean.root_path()) {
    clean = clean.parent_path();
  }
  return clean;
}

bool EndsWith(std::string_view str, std::string_view suffix) noexcept {
  return str.size() >= suffix.size() &&
         str.compare(str.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool ParseNumberedExt(const std::string& filename,
                      std::string_view ext,
                      uint64_t* id_out) noexcept {
  if (filename.size() <= ext.size() || !EndsWith(filename, ext)) {
    return false;
  }
  const std::string_view stem(filename.data(), filename.size() - ext.size());
  uint64_t value = 0;
  for (char ch : stem) {
    if (!std::isdigit(static_cast<unsigned char>(ch))) {
      return false;
    }
    const uint64_t digit = static_cast<uint64_t>(ch - '0');
    if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
      return false;
    }
    value = value * 10u + digit;
  }
  *id_out = value;
  return true;
}

Status UnlinkIfPresent(const std::filesystem::path& path) {
  if (::unlink(path.c_str()) != 0 && errno != ENOENT) {
    return MakeIOError("unlink failed for " + path.string(), errno);
  }
  return Status::Ok();
}

struct ReadPin {
  std::shared_ptr<MemTable> active_mem;
  std::shared_ptr<MemTable> imm_mem;
  std::shared_ptr<const Version> version;
};

struct PendingWrite {
  OpType op_type{OpType::kPut};
  SyncMode sync_mode{SyncMode::kSync};
  std::string_view key;
  std::string_view value;
  uint64_t seq_no{0};
  Status status;
  bool done{false};
};

CompactionConfig BuildCompactionConfig(const Options& options) {
  CompactionConfig cfg;
  cfg.num_levels = std::max<uint32_t>(options.num_levels, 2u);
  cfg.l0_compaction_trigger = std::max<size_t>(options.l0_compaction_trigger, 1u);
  cfg.l1_max_bytes = options.l1_max_bytes;
  cfg.level_size_multiplier =
      std::max<uint64_t>(options.level_size_multiplier, 1u);
  cfg.max_sstable_bytes = options.max_sstable_bytes;
  cfg.bloom_bits_per_key = options.bloom_bits_per_key;
  return cfg;
}

}  // namespace

// Lock ordering invariant (strict DAG, never reverse):
//   write_mu -> manifest_mu -> state_mu
struct DB::Impl {
  std::filesystem::path db_dir;
  Options options;
  CompactionConfig compaction_config;

  // Protected by write_mu (while committing == true):
  std::unique_ptr<WALWriter> wal;
  std::filesystem::path current_wal_path;
  uint64_t current_wal_id{1};
  bool has_unflushed_entries{false};
  uint64_t next_seq{1};

  std::mutex write_mu;
  std::condition_variable write_cv;
  std::deque<PendingWrite*> pending;
  bool committing{false};
  bool closed{false};

  // Protected by manifest_mu:
  std::mutex manifest_mu;
  std::unique_ptr<VersionSet> versions;

  // Protected by state_mu (short, non-I/O critical sections only):
  mutable std::mutex state_mu;
  std::condition_variable bg_cv;
  std::condition_variable work_done_cv;
  std::shared_ptr<MemTable> active_mem;
  std::shared_ptr<MemTable> imm_mem;
  std::filesystem::path imm_wal_path;
  uint64_t imm_new_log_number{0};
  uint64_t imm_max_seq{0};
  std::shared_ptr<const Version> current_version;
  std::multiset<uint64_t> active_snapshots;
  std::map<const Snapshot*, std::unique_ptr<Snapshot>> snapshot_storage;
  std::vector<std::string> level_cursors;
  bool bg_flush_pending{false};
  bool bg_working{false};
  bool shutting_down{false};
  Status bg_error;
  uint64_t flush_count{0};
  uint64_t compaction_count{0};

  std::atomic<uint64_t> latest_seq{0};
  std::atomic<uint64_t> user_bytes_written{0};
  std::atomic<uint64_t> wal_bytes_written{0};
  std::atomic<uint64_t> flush_bytes_written{0};
  std::atomic<uint64_t> compaction_bytes_read{0};
  std::atomic<uint64_t> compaction_bytes_written{0};
  std::shared_ptr<SSTableIOStats> io_stats = std::make_shared<SSTableIOStats>();
  std::thread bg_worker;

  void StartBackgroundWorker() {
    bg_worker = std::thread([this]() { BackgroundLoop(); });
  }

  void RecordBgError(const Status& status) {
    if (!status.ok()) {
      std::lock_guard<std::mutex> lock(state_mu);
      if (bg_error.ok()) {
        bg_error = status;
      }
      work_done_cv.notify_all();
    }
  }

  uint64_t OldestSnapshotSeqLocked() const noexcept {
    const uint64_t latest = latest_seq.load(std::memory_order_acquire);
    if (active_snapshots.empty()) {
      return latest;
    }
    return std::min(latest, *active_snapshots.begin());
  }

  // Executes flush of `imm_mem` to L0 and unlinks old WAL after manifest fsync.
  Status ExecuteFlush(std::shared_ptr<MemTable> mem_to_flush,
                      uint64_t new_log_number,
                      std::filesystem::path old_wal_path,
                      uint64_t flush_max_seq) {
    uint64_t sst_id = 0;
    {
      std::lock_guard<std::mutex> lock(manifest_mu);
      sst_id = versions->AllocateFileId();
    }
    const std::filesystem::path sst_path =
        db_dir / VersionSet::NumberedFileName(sst_id, ".sst");

    std::unique_ptr<SSTableBuilder> builder;
    Status s =
        SSTableBuilder::Open(sst_path, options.bloom_bits_per_key, &builder);
    if (!s.ok()) {
      return s;
    }

    uint64_t min_seq = std::numeric_limits<uint64_t>::max();
    uint64_t max_seq = 0;
    auto it = mem_to_flush->NewIterator();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      InternalKey ikey;
      if (!it->DecodeKey(&ikey)) {
        builder->Abandon();
        return Status::Corruption("corrupt InternalKey while flushing MemTable");
      }
      min_seq = std::min(min_seq, ikey.seq_no);
      max_seq = std::max(max_seq, ikey.seq_no);
      s = builder->Add(it->key(), it->value());
      if (!s.ok()) {
        builder->Abandon();
        return s;
      }
    }
    if (!it->status().ok()) {
      const Status iter_status = it->status();
      builder->Abandon();
      return iter_status;
    }

    if (builder->entry_count() == 0) {
      builder->Abandon();
      VersionEdit edit;
      edit.log_number = new_log_number;
      edit.last_sequence = flush_max_seq;
      std::shared_ptr<const Version> new_ver;
      {
        std::lock_guard<std::mutex> lock(manifest_mu);
        s = versions->LogAndApply(&edit);
        if (s.ok()) {
          new_ver = versions->current();
        }
      }
      if (!s.ok()) {
        return s;
      }
      {
        std::lock_guard<std::mutex> lock(state_mu);
        current_version = std::move(new_ver);
        imm_mem.reset();
        imm_wal_path.clear();
        bg_flush_pending = false;
        work_done_cv.notify_all();
      }
      s = MaybeInjectFault(FaultPoint::kAfterFlushManifestCommit,
                           old_wal_path.string());
      if (!s.ok()) {
        return s;
      }
      s = UnlinkIfPresent(old_wal_path);
      return s.ok() ? FsyncDir(db_dir) : s;
    }

    s = builder->Finish();
    if (!s.ok()) {
      builder->Abandon();
      return s;
    }

    std::unique_ptr<SSTableReader> raw_reader;
    s = SSTableReader::Open(sst_path, &raw_reader);
    if (!s.ok()) {
      return s;
    }
    raw_reader->AttachStatsSink(io_stats);

    const uint64_t flushed_file_size = builder->file_size();
    FileMetaData meta;
    meta.file_id = sst_id;
    meta.level = 0;
    meta.file_size = flushed_file_size;
    meta.min_user_key = builder->min_user_key();
    meta.max_user_key = builder->max_user_key();
    meta.min_seq = min_seq;
    meta.max_seq = max_seq;
    meta.reader = std::shared_ptr<SSTableReader>(std::move(raw_reader));

    VersionEdit edit;
    edit.log_number = new_log_number;
    edit.last_sequence = std::max(flush_max_seq, max_seq);
    edit.added_files.push_back(std::move(meta));

    std::shared_ptr<const Version> new_ver;
    {
      std::lock_guard<std::mutex> lock(manifest_mu);
      s = versions->LogAndApply(&edit);
      if (s.ok()) {
        new_ver = versions->current();
      }
    }
    if (!s.ok()) {
      return s;
    }

    flush_bytes_written.fetch_add(flushed_file_size, std::memory_order_relaxed);

    // Install new Version and clear imm_mem atomically before deleting old WAL.
    {
      std::lock_guard<std::mutex> lock(state_mu);
      current_version = std::move(new_ver);
      imm_mem.reset();
      imm_wal_path.clear();
      bg_flush_pending = false;
      ++flush_count;
      work_done_cv.notify_all();
    }

    s = MaybeInjectFault(FaultPoint::kAfterFlushManifestCommit,
                         old_wal_path.string());
    if (!s.ok()) {
      return s;
    }

    s = UnlinkIfPresent(old_wal_path);
    if (!s.ok()) {
      return s;
    }
    return FsyncDir(db_dir);
  }

  Status ExecuteCompactionJob(const std::shared_ptr<const Version>& base_ver,
                              const CompactionJob& job,
                              uint64_t oldest_snapshot_seq) {
    auto alloc_id = [this]() -> uint64_t {
      std::lock_guard<std::mutex> lock(manifest_mu);
      return versions->AllocateFileId();
    };

    VersionEdit edit;
    CompactionStats stats;
    Status s = RunCompaction(db_dir, compaction_config, *base_ver, job,
                             oldest_snapshot_seq, alloc_id, &edit, &stats);
    if (!s.ok()) {
      return s;
    }
    for (auto& f : edit.added_files) {
      if (f.reader != nullptr) {
        f.reader->AttachStatsSink(io_stats);
      }
    }

    std::shared_ptr<const Version> new_ver;
    {
      std::lock_guard<std::mutex> lock(manifest_mu);
      s = versions->LogAndApply(&edit);
      if (s.ok()) {
        new_ver = versions->current();
      }
    }
    if (!s.ok()) {
      // Unlink newly created uncommitted SSTable files.
      for (const auto& f : edit.added_files) {
        const Status ignored = UnlinkIfPresent(
            db_dir / VersionSet::NumberedFileName(f.file_id, ".sst"));
        (void)ignored;
      }
      return s;
    }

    compaction_bytes_read.fetch_add(stats.bytes_read, std::memory_order_relaxed);
    compaction_bytes_written.fetch_add(stats.bytes_written,
                                       std::memory_order_relaxed);

    {
      std::lock_guard<std::mutex> lock(state_mu);
      current_version = std::move(new_ver);
      ++compaction_count;
      work_done_cv.notify_all();
    }

    // Unlink obsolete input SSTables only after MANIFEST fsync + Version swap.
    // Open SSTableReader fds remain valid on POSIX until old Versions drop.
    bool deleted_any = false;
    for (const auto& [level, file_id] : edit.deleted_files) {
      (void)level;
      s = UnlinkIfPresent(db_dir / VersionSet::NumberedFileName(file_id, ".sst"));
      if (!s.ok()) {
        return s;
      }
      deleted_any = true;
    }
    if (deleted_any) {
      return FsyncDir(db_dir);
    }
    return Status::Ok();
  }

  void BackgroundLoop() {
    while (true) {
      std::shared_ptr<MemTable> mem_to_flush;
      uint64_t new_log_number = 0;
      std::filesystem::path old_wal_path;
      uint64_t flush_max_seq = 0;

      std::shared_ptr<const Version> base_ver;
      CompactionJob job;
      uint64_t oldest_snapshot = 0;
      bool do_flush = false;
      bool do_compact = false;

      {
        std::unique_lock<std::mutex> lock(state_mu);
        bg_cv.wait(lock, [&]() {
          if (shutting_down || !bg_error.ok()) {
            return true;
          }
          if (bg_working) {
            return false;
          }
          if (bg_flush_pending && imm_mem != nullptr) {
            return true;
          }
          CompactionJob probe;
          return PickCompaction(*current_version, compaction_config, nullptr,
                                &probe);
        });

        if (shutting_down || !bg_error.ok()) {
          work_done_cv.notify_all();
          return;
        }

        bg_working = true;
        if (bg_flush_pending && imm_mem != nullptr) {
          do_flush = true;
          mem_to_flush = imm_mem;
          new_log_number = imm_new_log_number;
          old_wal_path = imm_wal_path;
          flush_max_seq = imm_max_seq;
        } else if (PickCompaction(*current_version, compaction_config,
                                  &level_cursors, &job)) {
          do_compact = true;
          base_ver = current_version;
          oldest_snapshot = OldestSnapshotSeqLocked();
        } else {
          bg_working = false;
          work_done_cv.notify_all();
          continue;
        }
      }

      Status work_status = Status::Ok();
      if (do_flush) {
        work_status = ExecuteFlush(std::move(mem_to_flush), new_log_number,
                                   std::move(old_wal_path), flush_max_seq);
      } else if (do_compact) {
        work_status = ExecuteCompactionJob(base_ver, job, oldest_snapshot);
      }

      {
        std::lock_guard<std::mutex> lock(state_mu);
        if (!work_status.ok() && bg_error.ok()) {
          bg_error = work_status;
        }
        bg_working = false;
        work_done_cv.notify_all();
      }
    }
  }

  // Must be called exclusively while `committing == true` (write_mu released).
  Status FreezeMemTableLocked() {
    {
      std::unique_lock<std::mutex> lock(state_mu);
      work_done_cv.wait(lock, [&]() {
        return imm_mem == nullptr || shutting_down || !bg_error.ok();
      });
      if (!bg_error.ok()) {
        return bg_error;
      }
      if (shutting_down) {
        return Status::InvalidArgument("DB is shutting down");
      }
    }

    if (!has_unflushed_entries) {
      return Status::Ok();
    }

    uint64_t new_wal_id = 0;
    {
      std::lock_guard<std::mutex> lock(manifest_mu);
      new_wal_id = versions->AllocateFileId();
    }
    const std::filesystem::path new_wal_path =
        db_dir / VersionSet::NumberedFileName(new_wal_id, ".wal");

    std::unique_ptr<WALWriter> new_wal;
    Status s = WALWriter::Open(new_wal_path, SyncMode::kNone, &new_wal);
    if (!s.ok()) {
      return s;
    }

    auto new_mem = std::make_shared<MemTable>();
    std::unique_ptr<WALWriter> old_wal = std::move(wal);
    const std::filesystem::path old_wal_path = std::move(current_wal_path);
    const uint64_t seq_at_freeze = latest_seq.load(std::memory_order_acquire);

    wal = std::move(new_wal);
    current_wal_path = new_wal_path;
    current_wal_id = new_wal_id;
    has_unflushed_entries = false;

    s = old_wal->Close();
    if (!s.ok()) {
      return s;
    }

    {
      std::lock_guard<std::mutex> lock(state_mu);
      imm_mem = active_mem;
      imm_wal_path = old_wal_path;
      imm_new_log_number = new_wal_id;
      imm_max_seq = seq_at_freeze;
      active_mem = std::move(new_mem);
      bg_flush_pending = true;
      bg_cv.notify_one();
    }
    return Status::Ok();
  }

  Status WaitForBackgroundWork() {
    std::unique_lock<std::mutex> lock(state_mu);
    work_done_cv.wait(lock, [&]() {
      if (shutting_down || !bg_error.ok()) {
        return true;
      }
      if (bg_working || bg_flush_pending || imm_mem != nullptr) {
        return false;
      }
      CompactionJob probe;
      return !PickCompaction(*current_version, compaction_config, nullptr,
                             &probe);
    });
    return bg_error;
  }

  Status Flush() {
    {
      std::unique_lock<std::mutex> lock(write_mu);
      write_cv.wait(lock, [&]() {
        return closed || (!committing && pending.empty());
      });
      if (closed) {
        return Status::InvalidArgument("DB is closed");
      }
      committing = true;
    }

    const Status freeze_status = FreezeMemTableLocked();

    {
      std::lock_guard<std::mutex> lock(write_mu);
      committing = false;
    }
    write_cv.notify_all();

    if (!freeze_status.ok()) {
      return freeze_status;
    }
    return WaitForBackgroundWork();
  }

  Status CompactLevel(uint32_t source_level) {
    if (source_level + 1 >= compaction_config.num_levels) {
      return Status::InvalidArgument("source_level has no deeper level");
    }

    std::shared_ptr<const Version> base_ver;
    CompactionJob job;
    uint64_t oldest_snapshot = 0;

    {
      std::unique_lock<std::mutex> lock(state_mu);
      work_done_cv.wait(lock, [&]() {
        return shutting_down || !bg_error.ok() ||
               (!bg_working && !bg_flush_pending && imm_mem == nullptr);
      });
      if (!bg_error.ok()) {
        return bg_error;
      }
      if (shutting_down) {
        return Status::InvalidArgument("DB is shutting down");
      }
      if (!PickCompactionForLevel(*current_version, source_level,
                                  compaction_config, &job)) {
        return Status::Ok();
      }
      bg_working = true;
      base_ver = current_version;
      oldest_snapshot = OldestSnapshotSeqLocked();
    }

    const Status s = ExecuteCompactionJob(base_ver, job, oldest_snapshot);

    {
      std::lock_guard<std::mutex> lock(state_mu);
      if (!s.ok() && bg_error.ok()) {
        bg_error = s;
      }
      bg_working = false;
      bg_cv.notify_one();
      work_done_cv.notify_all();
    }
    return s;
  }

  Status CompactAll() {
    Status s = Flush();
    if (!s.ok()) {
      return s;
    }
    for (uint32_t level = 0; level + 1 < compaction_config.num_levels; ++level) {
      while (true) {
        bool has_files = false;
        {
          std::lock_guard<std::mutex> lock(state_mu);
          has_files = !current_version->levels[level].empty();
        }
        if (!has_files) {
          break;
        }
        s = CompactLevel(level);
        if (!s.ok()) {
          return s;
        }
      }
    }
    return WaitForBackgroundWork();
  }

  Status Write(const WriteOptions& wopts,
               OpType op_type,
               std::string_view key,
               std::string_view value) {
    if (!IsValidSyncMode(wopts.sync_mode)) {
      return Status::InvalidArgument("invalid WriteOptions sync_mode");
    }
    if (op_type == OpType::kDelete && !value.empty()) {
      return Status::InvalidArgument("Delete must have empty value");
    }
    if (key.size() >
            std::numeric_limits<uint32_t>::max() - kInternalKeyTagSize ||
        value.size() > std::numeric_limits<uint32_t>::max()) {
      return Status::InvalidArgument("key or value exceeds uint32_t max");
    }
    const uint64_t total_wal_size =
        static_cast<uint64_t>(kWalHeaderSize) + key.size() + value.size();
    if (total_wal_size > kWalMaxRecordSize) {
      return Status::InvalidArgument("record exceeds 64 MiB WAL limit");
    }

    PendingWrite req;
    req.op_type = op_type;
    req.sync_mode = wopts.sync_mode;
    req.key = key;
    req.value = value;

    std::vector<PendingWrite*> batch;
    bool need_sync = false;
    {
      std::unique_lock<std::mutex> lock(write_mu);
      if (closed) {
        return Status::InvalidArgument("DB is closed");
      }
      pending.push_back(&req);
      write_cv.wait(lock, [&]() {
        return req.done ||
               (!committing && !pending.empty() && pending.front() == &req);
      });
      if (req.done) {
        return req.status;
      }

      committing = true;
      need_sync = (req.sync_mode != SyncMode::kNone);

      if (req.sync_mode == SyncMode::kGroupCommit) {
        size_t batch_bytes = 0;
        while (!pending.empty() && batch.size() < kMaxGroupCommitRequests) {
          PendingWrite* next = pending.front();
          if (next->sync_mode != SyncMode::kGroupCommit) {
            break;
          }
          const size_t item_bytes =
              kWalHeaderSize + next->key.size() + next->value.size();
          if (!batch.empty() && batch_bytes + item_bytes > kMaxGroupCommitBytes) {
            break;
          }
          pending.pop_front();
          batch_bytes += item_bytes;
          batch.push_back(next);
        }
      } else {
        pending.pop_front();
        batch.push_back(&req);
      }
    }

    std::shared_ptr<MemTable> cur_mem;
    Status prior_bg_error;
    {
      std::lock_guard<std::mutex> lock(state_mu);
      cur_mem = active_mem;
      prior_bg_error = bg_error;
    }

    Status commit_status = prior_bg_error;
    if (commit_status.ok()) {
      size_t appended = 0;
      const uint64_t base_seq = next_seq;
      if (base_seq > kMaxSequenceNumber ||
          batch.size() > static_cast<size_t>(kMaxSequenceNumber - base_seq + 1)) {
        commit_status =
            Status::InvalidArgument("sequence number space exhausted");
      } else {
        for (size_t i = 0; i < batch.size(); ++i) {
          PendingWrite* w = batch[i];
          w->seq_no = base_seq + static_cast<uint64_t>(i);
          WalRecord rec;
          rec.op_type = w->op_type;
          rec.seq_no = w->seq_no;
          rec.key.assign(w->key.data(), w->key.size());
          rec.value.assign(w->value.data(), w->value.size());

          commit_status = wal->Append(rec);
          if (!commit_status.ok()) {
            break;
          }
          wal_bytes_written.fetch_add(
              static_cast<uint64_t>(kWalHeaderSize) + w->key.size() +
                  w->value.size(),
              std::memory_order_relaxed);
          ++appended;
        }

        next_seq += static_cast<uint64_t>(appended);

        if (commit_status.ok() && need_sync) {
          commit_status = wal->Sync();
        }

        if (commit_status.ok()) {
          size_t inserted = 0;
          uint64_t batch_user_bytes = 0;
          for (size_t i = 0; i < appended; ++i) {
            PendingWrite* w = batch[i];
            commit_status =
                cur_mem->Add(w->seq_no, w->op_type, w->key, w->value);
            if (!commit_status.ok()) {
              break;
            }
            batch_user_bytes += static_cast<uint64_t>(w->key.size() +
                                                      w->value.size());
            ++inserted;
          }
          if (inserted > 0) {
            user_bytes_written.fetch_add(batch_user_bytes,
                                         std::memory_order_relaxed);
            has_unflushed_entries = true;
            latest_seq.store(batch[inserted - 1]->seq_no,
                             std::memory_order_release);
          }
        }

        if (commit_status.ok() && has_unflushed_entries &&
            options.memtable_size_bytes > 0 &&
            cur_mem->ApproximateMemoryUsage() >= options.memtable_size_bytes) {
          commit_status = FreezeMemTableLocked();
        }
      }
    }

    {
      std::lock_guard<std::mutex> lock(write_mu);
      for (PendingWrite* w : batch) {
        w->status = commit_status;
        w->done = true;
      }
      committing = false;
    }
    write_cv.notify_all();
    return req.status;
  }

  ReadPin CaptureReadPin(std::optional<uint64_t> snapshot_seq,
                         uint64_t* read_seq_out) const {
    ReadPin pin;
    std::lock_guard<std::mutex> lock(state_mu);
    pin.active_mem = active_mem;
    pin.imm_mem = imm_mem;
    pin.version = current_version;
    *read_seq_out =
        snapshot_seq.value_or(latest_seq.load(std::memory_order_acquire));
    return pin;
  }

  void Shutdown() {
    {
      std::unique_lock<std::mutex> lock(write_mu);
      write_cv.wait(lock, [&]() { return !committing && pending.empty(); });
      if (closed) {
        return;
      }
      closed = true;
    }

    {
      std::lock_guard<std::mutex> lock(state_mu);
      shutting_down = true;
      bg_cv.notify_all();
      work_done_cv.notify_all();
    }

    if (bg_worker.joinable()) {
      bg_worker.join();
    }

    if (wal != nullptr) {
      const Status close_status = wal->Close();
      (void)close_status;
      wal.reset();
    }
  }
};

DB::DB(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

DB::~DB() {
  if (impl_ != nullptr) {
    impl_->Shutdown();
  }
}

Status DB::Open(const Options& options,
                const std::filesystem::path& db_path,
                std::unique_ptr<DB>* db_out) {
  if (db_out == nullptr) {
    return Status::InvalidArgument("DB::Open output pointer is null");
  }
  db_out->reset();

  if (db_path.empty()) {
    return Status::InvalidArgument("DB::Open db_path is empty");
  }
  if (!IsValidSyncMode(options.wal_sync_mode)) {
    return Status::InvalidArgument("DB::Open invalid wal_sync_mode");
  }
  if (options.num_levels < 2u) {
    return Status::InvalidArgument("DB::Open num_levels must be >= 2");
  }

  const std::filesystem::path clean_dir = CleanDbPath(db_path);
  std::error_code ec;
  const bool dir_exists = std::filesystem::exists(clean_dir, ec);
  if (ec) {
    return Status::IOError("stat db directory failed: " + ec.message());
  }

  if (!dir_exists) {
    if (!options.create_if_missing) {
      return Status::NotFound("database directory does not exist: " +
                              clean_dir.string());
    }
    if (!std::filesystem::create_directories(clean_dir, ec) && ec) {
      return Status::IOError("create_directories failed: " + ec.message());
    }
    Status sync_status = FsyncDir(clean_dir.parent_path());
    if (!sync_status.ok()) {
      return sync_status;
    }
    sync_status = FsyncDir(clean_dir);
    if (!sync_status.ok()) {
      return sync_status;
    }
  } else {
    const bool is_dir = std::filesystem::is_directory(clean_dir, ec);
    if (ec) {
      return Status::IOError("is_directory check failed: " + ec.message());
    }
    if (!is_dir) {
      return Status::InvalidArgument("db_path is not a directory: " +
                                     clean_dir.string());
    }
    if (!options.create_if_missing &&
        !std::filesystem::exists(clean_dir / "CURRENT", ec)) {
      return Status::NotFound("CURRENT manifest pointer does not exist in: " +
                              clean_dir.string());
    }
  }

  // 1. Recover VersionSet via CURRENT + MANIFEST.
  auto versions = std::make_unique<VersionSet>(clean_dir, options.num_levels);
  Status s = versions->Recover();
  if (!s.ok()) {
    return s;
  }

  const std::set<uint64_t> live_sst_ids = versions->LiveFileIds();
  const uint64_t min_wal_id = versions->log_number();
  const uint64_t active_manifest_id = versions->manifest_file_number();

  // 2. Startup orphan garbage collection:
  //    - all *.tmp files (orphan *.sst.tmp, CURRENT.tmp)
  //    - unreferenced *.sst files
  //    - obsolete *.wal files (id < log_number)
  //    - obsolete MANIFEST-* files (id != active_manifest_id)
  struct FileEntry {
    uint64_t id{0};
    std::filesystem::path path;
  };
  std::vector<FileEntry> wal_files;
  bool deleted_any = false;

  for (const auto& entry : std::filesystem::directory_iterator(clean_dir, ec)) {
    if (ec) {
      return Status::IOError("directory iteration failed: " + ec.message());
    }
    const std::string name = entry.path().filename().string();
    uint64_t id = 0;
    if (EndsWith(name, ".tmp")) {
      s = UnlinkIfPresent(entry.path());
      if (!s.ok()) {
        return s;
      }
      deleted_any = true;
    } else if (ParseNumberedExt(name, ".sst", &id)) {
      if (live_sst_ids.count(id) == 0) {
        s = UnlinkIfPresent(entry.path());
        if (!s.ok()) {
          return s;
        }
        deleted_any = true;
      }
    } else if (ParseNumberedExt(name, ".wal", &id)) {
      if (id < min_wal_id) {
        s = UnlinkIfPresent(entry.path());
        if (!s.ok()) {
          return s;
        }
        deleted_any = true;
      } else {
        wal_files.push_back({id, entry.path()});
      }
    } else if (VersionSet::ParseManifestFileName(name, &id)) {
      if (id != active_manifest_id) {
        s = UnlinkIfPresent(entry.path());
        if (!s.ok()) {
          return s;
        }
        deleted_any = true;
      }
    }
  }
  if (ec) {
    return Status::IOError("directory iteration failed: " + ec.message());
  }
  if (deleted_any) {
    s = FsyncDir(clean_dir);
    if (!s.ok()) {
      return s;
    }
  }

  // 3. Replay all live WALs (id >= log_number) oldest-ID-first into active_mem.
  std::sort(wal_files.begin(), wal_files.end(),
            [](const FileEntry& a, const FileEntry& b) { return a.id < b.id; });

  auto active_mem = std::make_shared<MemTable>();
  const uint64_t flushed_last_seq = versions->last_sequence();
  uint64_t max_seq = flushed_last_seq;
  bool has_unflushed_entries = false;
  for (const auto& fe : wal_files) {
    std::unique_ptr<WALReader> reader;
    s = WALReader::Open(fe.path, &reader);
    if (!s.ok()) {
      return s;
    }
    s = reader->Replay([&](const WalRecord& record) {
      // Skip records already committed to SSTables so stale duplicate WAL
      // entries can never enter active_mem and shadow newer SSTable versions.
      if (record.seq_no <= flushed_last_seq) {
        return Status::Ok();
      }
      const Status add_status = active_mem->Add(
          record.seq_no, record.op_type, record.key, record.value);
      if (!add_status.ok()) {
        return add_status;
      }
      has_unflushed_entries = true;
      max_seq = std::max(max_seq, record.seq_no);
      return Status::Ok();
    });
    if (!s.ok()) {
      return s;
    }
  }

  if (max_seq >= kMaxSequenceNumber) {
    return Status::Corruption("replayed sequence number overflow");
  }

  // 4. Select active WAL file (newest live WAL, or fresh log_number).
  uint64_t active_wal_id = min_wal_id;
  std::filesystem::path active_wal_path =
      clean_dir / VersionSet::NumberedFileName(active_wal_id, ".wal");
  if (!wal_files.empty()) {
    active_wal_id = wal_files.back().id;
    active_wal_path = wal_files.back().path;
  }

  auto impl = std::make_unique<Impl>();
  impl->db_dir = clean_dir;
  impl->options = options;
  impl->compaction_config = BuildCompactionConfig(options);
  impl->current_wal_id = active_wal_id;
  impl->current_wal_path = active_wal_path;
  impl->has_unflushed_entries = has_unflushed_entries;
  impl->next_seq = max_seq + 1;
  impl->latest_seq.store(max_seq, std::memory_order_release);
  impl->active_mem = std::move(active_mem);
  impl->current_version = versions->current();
  for (const auto& level_files : impl->current_version->levels) {
    for (const auto& f : level_files) {
      if (f->reader != nullptr) {
        f->reader->AttachStatsSink(impl->io_stats);
      }
    }
  }
  impl->versions = std::move(versions);
  impl->level_cursors.resize(impl->compaction_config.num_levels);

  s = WALWriter::Open(active_wal_path, SyncMode::kNone, &impl->wal);
  if (!s.ok()) {
    return s;
  }

  impl->StartBackgroundWorker();
  db_out->reset(new DB(std::move(impl)));
  return Status::Ok();
}

Status DB::Put(const WriteOptions& options,
               std::string_view key,
               std::string_view value) {
  return impl_->Write(options, OpType::kPut, key, value);
}

Status DB::Delete(const WriteOptions& options, std::string_view key) {
  return impl_->Write(options, OpType::kDelete, key, {});
}

Status DB::Get(const ReadOptions& options,
               std::string_view key,
               std::string* value) const {
  if (value == nullptr) {
    return Status::InvalidArgument("DB::Get value pointer is null");
  }

  uint64_t read_seq = 0;
  const ReadPin pin = impl_->CaptureReadPin(options.snapshot_seq, &read_seq);

  bool is_tombstone = false;
  Status s = pin.active_mem->Get(key, read_seq, value, &is_tombstone);
  if (s.ok() || is_tombstone || !s.IsNotFound()) {
    return s;
  }

  if (pin.imm_mem != nullptr) {
    s = pin.imm_mem->Get(key, read_seq, value, &is_tombstone);
    if (s.ok() || is_tombstone || !s.IsNotFound()) {
      return s;
    }
  }

  // L0: overlapping files, sorted newest-file-ID-first.
  for (const auto& f : pin.version->levels[0]) {
    s = f->reader->Get(key, read_seq, value, &is_tombstone);
    if (s.ok() || is_tombstone || !s.IsNotFound()) {
      return s;
    }
  }

  // L1+: non-overlapping sorted levels; binary search checks at most 1 SSTable.
  for (uint32_t level = 1; level < pin.version->num_levels(); ++level) {
    const auto file = pin.version->FindFileInSortedLevel(level, key);
    if (file == nullptr) {
      continue;
    }
    s = file->reader->Get(key, read_seq, value, &is_tombstone);
    if (s.ok() || is_tombstone || !s.IsNotFound()) {
      return s;
    }
  }
  return Status::NotFound();
}

Status DB::Flush() {
  return impl_->Flush();
}

Status DB::CompactLevel(uint32_t source_level) {
  return impl_->CompactLevel(source_level);
}

Status DB::CompactAll() {
  return impl_->CompactAll();
}

Status DB::WaitForBackgroundWork() {
  return impl_->WaitForBackgroundWork();
}

const Snapshot* DB::GetSnapshot() {
  std::lock_guard<std::mutex> lock(impl_->state_mu);
  const uint64_t seq = impl_->latest_seq.load(std::memory_order_acquire);
  auto snap = std::make_unique<Snapshot>(Snapshot{seq});
  const Snapshot* raw = snap.get();
  impl_->active_snapshots.insert(seq);
  impl_->snapshot_storage.emplace(raw, std::move(snap));
  return raw;
}

void DB::ReleaseSnapshot(const Snapshot* snapshot) {
  if (snapshot == nullptr) {
    return;
  }
  std::lock_guard<std::mutex> lock(impl_->state_mu);
  const auto it = impl_->snapshot_storage.find(snapshot);
  if (it == impl_->snapshot_storage.end()) {
    return;
  }
  const auto seq_it = impl_->active_snapshots.find(it->second->seq);
  if (seq_it != impl_->active_snapshots.end()) {
    impl_->active_snapshots.erase(seq_it);
  }
  impl_->snapshot_storage.erase(it);
}

DBStats DB::GetLevelStats() const {
  DBStats stats;
  std::lock_guard<std::mutex> lock(impl_->state_mu);
  stats.flush_count = impl_->flush_count;
  stats.compaction_count = impl_->compaction_count;
  const uint32_t n = impl_->current_version->num_levels();
  stats.levels.reserve(n);
  for (uint32_t level = 0; level < n; ++level) {
    LevelStats ls;
    ls.level = level;
    ls.file_count = impl_->current_version->levels[level].size();
    ls.total_bytes = impl_->current_version->LevelBytes(level);
    stats.levels.push_back(ls);
  }
  return stats;
}

EngineStats DB::GetStats() const {
  EngineStats stats;
  std::filesystem::path dir;
  {
    std::lock_guard<std::mutex> lock(impl_->state_mu);
    dir = impl_->db_dir;
    stats.flush_count = impl_->flush_count;
    stats.compaction_count = impl_->compaction_count;
    const uint32_t n = impl_->current_version->num_levels();
    stats.levels.reserve(n);
    for (uint32_t level = 0; level < n; ++level) {
      LevelStats ls;
      ls.level = level;
      ls.file_count = impl_->current_version->levels[level].size();
      ls.total_bytes = impl_->current_version->LevelBytes(level);
      stats.on_disk_sst_bytes += ls.total_bytes;
      stats.levels.push_back(ls);
    }
  }

  stats.user_bytes_written =
      impl_->user_bytes_written.load(std::memory_order_relaxed);
  stats.wal_bytes_written =
      impl_->wal_bytes_written.load(std::memory_order_relaxed);
  stats.flush_bytes_written =
      impl_->flush_bytes_written.load(std::memory_order_relaxed);
  stats.compaction_bytes_read =
      impl_->compaction_bytes_read.load(std::memory_order_relaxed);
  stats.compaction_bytes_written =
      impl_->compaction_bytes_written.load(std::memory_order_relaxed);
  stats.bloom_checks =
      impl_->io_stats->bloom_checks.load(std::memory_order_relaxed);
  stats.bloom_negatives =
      impl_->io_stats->bloom_negatives.load(std::memory_order_relaxed);
  stats.data_block_reads =
      impl_->io_stats->data_block_reads.load(std::memory_order_relaxed);

  std::error_code ec;
  uint64_t dir_bytes = 0;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (ec) {
      break;
    }
    std::error_code entry_ec;
    if (entry.is_regular_file(entry_ec) && !entry_ec) {
      const uintmax_t sz = entry.file_size(entry_ec);
      if (!entry_ec) {
        dir_bytes += static_cast<uint64_t>(sz);
      }
    }
  }
  stats.total_dir_bytes = dir_bytes;
  return stats;
}

std::unique_ptr<Iterator> DB::NewIterator(const ReadOptions& options) const {
  uint64_t read_seq = 0;
  auto pin = std::make_shared<ReadPin>(
      impl_->CaptureReadPin(options.snapshot_seq, &read_seq));

  std::vector<std::unique_ptr<InternalIterator>> children;
  children.push_back(pin->active_mem->NewIterator());
  if (pin->imm_mem != nullptr) {
    children.push_back(pin->imm_mem->NewIterator());
  }
  for (const auto& level_files : pin->version->levels) {
    for (const auto& f : level_files) {
      children.push_back(f->reader->NewIterator());
    }
  }

  return std::make_unique<DBIterator>(
      NewMergingIterator(std::move(children)), read_seq, pin);
}

uint64_t DB::LatestSequence() const noexcept {
  return impl_->latest_seq.load(std::memory_order_acquire);
}

}  // namespace lsm
