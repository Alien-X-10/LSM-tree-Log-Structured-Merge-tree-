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
#include <cstdio>
#include <deque>
#include <iomanip>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "lsm/internal_key.h"
#include "lsm/memtable.h"
#include "lsm/merging_iterator.h"
#include "lsm/sstable.h"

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

std::string FormatFileName(uint64_t file_id, const char* ext) {
  std::ostringstream oss;
  oss << std::setw(6) << std::setfill('0') << file_id << ext;
  return oss.str();
}

bool ParseFileId(const std::string& filename,
                 std::string_view ext,
                 uint64_t* id_out) noexcept {
  if (filename.size() <= ext.size()) {
    return false;
  }
  if (filename.compare(filename.size() - ext.size(), ext.size(), ext.data(),
                       ext.size()) != 0) {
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

using SSTableList = std::vector<std::shared_ptr<SSTableReader>>;

struct DbSnapshotState {
  std::shared_ptr<MemTable> active_memtable;
  std::shared_ptr<const SSTableList> sstables;  // newest-ID-first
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

}  // namespace

struct DB::Impl {
  std::filesystem::path db_dir;
  Options options;

  std::unique_ptr<WALWriter> wal;
  std::filesystem::path current_wal_path;
  bool has_unflushed_entries{false};
  uint64_t next_file_id{1};

  mutable std::mutex state_mu;
  std::shared_ptr<const DbSnapshotState> state;

  std::mutex write_mu;
  std::condition_variable write_cv;
  std::deque<PendingWrite*> pending;
  bool committing{false};
  bool closed{false};
  uint64_t next_seq{1};
  std::atomic<uint64_t> latest_seq{0};

  std::shared_ptr<const DbSnapshotState> CaptureState(
      std::optional<uint64_t> snapshot_seq,
      uint64_t* read_seq_out) const {
    std::lock_guard<std::mutex> lock(state_mu);
    *read_seq_out = snapshot_seq.value_or(
        latest_seq.load(std::memory_order_acquire));
    return state;
  }

  // Must be called exclusively while `committing == true`.
  Status FlushLocked() {
    if (!has_unflushed_entries) {
      return Status::Ok();
    }

    std::shared_ptr<const DbSnapshotState> current_state;
    {
      std::lock_guard<std::mutex> lock(state_mu);
      current_state = state;
    }

    const uint64_t sst_id = next_file_id;
    const uint64_t new_wal_id = next_file_id + 1;
    const std::filesystem::path sst_path =
        db_dir / FormatFileName(sst_id, ".sst");
    const std::filesystem::path new_wal_path =
        db_dir / FormatFileName(new_wal_id, ".wal");

    // 1. Write sorted active MemTable entries to new SSTable atomically.
    std::unique_ptr<SSTableBuilder> builder;
    Status s =
        SSTableBuilder::Open(sst_path, options.bloom_bits_per_key, &builder);
    if (!s.ok()) {
      return s;
    }

    auto it = current_state->active_memtable->NewIterator();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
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

    s = builder->Finish();
    if (!s.ok()) {
      builder->Abandon();
      return s;
    }

    // 2. Open the newly committed SSTable reader.
    std::unique_ptr<SSTableReader> raw_sst;
    s = SSTableReader::Open(sst_path, &raw_sst);
    if (!s.ok()) {
      return s;
    }
    std::shared_ptr<SSTableReader> new_sst(std::move(raw_sst));

    // 3. Create the replacement WAL before swapping state (syncs db_dir).
    std::unique_ptr<WALWriter> new_wal;
    s = WALWriter::Open(new_wal_path, SyncMode::kNone, &new_wal);
    if (!s.ok()) {
      return s;
    }

    // 4. Atomically publish fresh MemTable + new SSTable at index 0 (newest).
    auto new_sstables = std::make_shared<SSTableList>();
    new_sstables->reserve(current_state->sstables->size() + 1);
    new_sstables->push_back(std::move(new_sst));
    for (const auto& existing : *current_state->sstables) {
      new_sstables->push_back(existing);
    }

    auto new_state = std::make_shared<DbSnapshotState>();
    new_state->active_memtable = std::make_shared<MemTable>();
    new_state->sstables = std::move(new_sstables);
    {
      std::lock_guard<std::mutex> lock(state_mu);
      state = std::move(new_state);
    }

    next_file_id = new_wal_id + 1;
    has_unflushed_entries = false;

    std::unique_ptr<WALWriter> old_wal = std::move(wal);
    const std::filesystem::path old_wal_path = std::move(current_wal_path);
    wal = std::move(new_wal);
    current_wal_path = new_wal_path;

    // 5. Close and unlink the superseded WAL, then fsync the directory.
    s = old_wal->Close();
    if (!s.ok()) {
      return s;
    }
    if (::unlink(old_wal_path.c_str()) != 0 && errno != ENOENT) {
      return MakeIOError("unlink old WAL failed for " + old_wal_path.string(),
                         errno);
    }
    return FsyncDir(db_dir);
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

    const Status flush_status = FlushLocked();

    {
      std::lock_guard<std::mutex> lock(write_mu);
      committing = false;
    }
    write_cv.notify_all();
    return flush_status;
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

    // Grab current active MemTable (only mutated by this leader while committing).
    std::shared_ptr<MemTable> active_mem;
    {
      std::lock_guard<std::mutex> lock(state_mu);
      active_mem = state->active_memtable;
    }

    Status commit_status = Status::Ok();
    size_t appended = 0;
    const uint64_t base_seq = next_seq;
    if (base_seq > kMaxSequenceNumber ||
        batch.size() > static_cast<size_t>(kMaxSequenceNumber - base_seq + 1)) {
      commit_status = Status::InvalidArgument("sequence number space exhausted");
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
        ++appended;
      }

      next_seq += static_cast<uint64_t>(appended);

      if (commit_status.ok() && need_sync) {
        commit_status = wal->Sync();
      }

      if (commit_status.ok()) {
        size_t inserted = 0;
        for (size_t i = 0; i < appended; ++i) {
          PendingWrite* w = batch[i];
          commit_status =
              active_mem->Add(w->seq_no, w->op_type, w->key, w->value);
          if (!commit_status.ok()) {
            break;
          }
          ++inserted;
        }
        if (inserted > 0) {
          has_unflushed_entries = true;
          latest_seq.store(batch[inserted - 1]->seq_no,
                           std::memory_order_release);
        }
      }

      if (commit_status.ok() && has_unflushed_entries &&
          options.memtable_size_bytes > 0 &&
          active_mem->ApproximateMemoryUsage() >= options.memtable_size_bytes) {
        commit_status = FlushLocked();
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

  void Shutdown() {
    std::unique_ptr<WALWriter> wal_to_close;
    {
      std::unique_lock<std::mutex> lock(write_mu);
      write_cv.wait(lock, [&]() { return !committing && pending.empty(); });
      if (closed) {
        return;
      }
      closed = true;
      wal_to_close = std::move(wal);
    }
    if (wal_to_close != nullptr) {
      const Status close_status = wal_to_close->Close();
      (void)close_status;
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
  }

  // Scan directory: remove orphan *.sst.tmp files, discover *.sst and *.wal.
  struct FileEntry {
    uint64_t id{0};
    std::filesystem::path path;
  };
  std::vector<FileEntry> sst_files;
  std::vector<FileEntry> wal_files;
  bool removed_tmp = false;

  for (const auto& entry : std::filesystem::directory_iterator(clean_dir, ec)) {
    if (ec) {
      return Status::IOError("directory iteration failed: " + ec.message());
    }
    const std::string name = entry.path().filename().string();
    uint64_t id = 0;
    if (ParseFileId(name, ".sst.tmp", &id)) {
      if (::unlink(entry.path().c_str()) != 0 && errno != ENOENT) {
        return MakeIOError("remove orphan tmp SST failed for " +
                               entry.path().string(),
                           errno);
      }
      removed_tmp = true;
    } else if (ParseFileId(name, ".sst", &id)) {
      sst_files.push_back({id, entry.path()});
    } else if (ParseFileId(name, ".wal", &id)) {
      wal_files.push_back({id, entry.path()});
    }
  }
  if (ec) {
    return Status::IOError("directory iteration failed: " + ec.message());
  }
  if (removed_tmp) {
    const Status dir_sync = FsyncDir(clean_dir);
    if (!dir_sync.ok()) {
      return dir_sync;
    }
  }

  // Sort SSTables newest-ID-first; WALs oldest-ID-first.
  std::sort(sst_files.begin(), sst_files.end(),
            [](const FileEntry& a, const FileEntry& b) { return a.id > b.id; });
  std::sort(wal_files.begin(), wal_files.end(),
            [](const FileEntry& a, const FileEntry& b) { return a.id < b.id; });

  uint64_t max_file_id = 0;
  uint64_t max_seq_no = 0;

  auto sstables = std::make_shared<SSTableList>();
  sstables->reserve(sst_files.size());
  for (const auto& fe : sst_files) {
    max_file_id = std::max(max_file_id, fe.id);
    std::unique_ptr<SSTableReader> raw_reader;
    Status s = SSTableReader::Open(fe.path, &raw_reader);
    if (!s.ok()) {
      return s;
    }
    // Recover max sequence number across SSTable entries (including tombstones).
    auto it = raw_reader->NewIterator();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      InternalKey ikey;
      if (!it->DecodeKey(&ikey)) {
        return Status::Corruption("corrupt InternalKey while scanning SSTable");
      }
      max_seq_no = std::max(max_seq_no, ikey.seq_no);
    }
    if (!it->status().ok()) {
      return it->status();
    }
    sstables->emplace_back(std::move(raw_reader));
  }

  auto active_memtable = std::make_shared<MemTable>();
  bool has_unflushed_entries = false;
  for (const auto& fe : wal_files) {
    max_file_id = std::max(max_file_id, fe.id);
    std::unique_ptr<WALReader> reader;
    Status s = WALReader::Open(fe.path, &reader);
    if (!s.ok()) {
      return s;
    }
    s = reader->Replay([&](const WalRecord& record) {
      const Status add_status = active_memtable->Add(
          record.seq_no, record.op_type, record.key, record.value);
      if (!add_status.ok()) {
        return add_status;
      }
      has_unflushed_entries = true;
      max_seq_no = std::max(max_seq_no, record.seq_no);
      return Status::Ok();
    });
    if (!s.ok()) {
      return s;
    }
  }

  if (wal_files.empty() && sst_files.empty() && !options.create_if_missing) {
    return Status::NotFound("database files do not exist in: " +
                            clean_dir.string());
  }

  if (max_seq_no >= kMaxSequenceNumber) {
    return Status::Corruption("replayed sequence number overflow");
  }

  uint64_t active_wal_id = 0;
  std::filesystem::path active_wal_path;
  if (!wal_files.empty()) {
    active_wal_id = wal_files.back().id;
    active_wal_path = wal_files.back().path;
  } else {
    active_wal_id = max_file_id + 1;
    active_wal_path = clean_dir / FormatFileName(active_wal_id, ".wal");
  }

  auto impl = std::make_unique<Impl>();
  impl->db_dir = clean_dir;
  impl->options = options;
  impl->has_unflushed_entries = has_unflushed_entries;
  impl->next_file_id = std::max(max_file_id, active_wal_id) + 1;
  impl->next_seq = max_seq_no + 1;
  impl->latest_seq.store(max_seq_no, std::memory_order_release);

  auto initial_state = std::make_shared<DbSnapshotState>();
  initial_state->active_memtable = std::move(active_memtable);
  initial_state->sstables = std::move(sstables);
  impl->state = std::move(initial_state);
  impl->current_wal_path = active_wal_path;

  // DB coordinates per-write SyncMode and batching above the WAL so sequence
  // numbers match exact on-disk order and a single fsync covers each batch.
  const Status open_status =
      WALWriter::Open(active_wal_path, SyncMode::kNone, &impl->wal);
  if (!open_status.ok()) {
    return open_status;
  }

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
  const std::shared_ptr<const DbSnapshotState> snapshot =
      impl_->CaptureState(options.snapshot_seq, &read_seq);

  bool is_tombstone = false;
  Status s =
      snapshot->active_memtable->Get(key, read_seq, value, &is_tombstone);
  if (s.ok() || is_tombstone || !s.IsNotFound()) {
    return s;
  }

  for (const auto& sst : *snapshot->sstables) {
    s = sst->Get(key, read_seq, value, &is_tombstone);
    if (s.ok() || is_tombstone || !s.IsNotFound()) {
      return s;
    }
  }
  return Status::NotFound();
}

Status DB::Flush() {
  return impl_->Flush();
}

std::unique_ptr<Iterator> DB::NewIterator(const ReadOptions& options) const {
  uint64_t read_seq = 0;
  const std::shared_ptr<const DbSnapshotState> snapshot =
      impl_->CaptureState(options.snapshot_seq, &read_seq);

  std::vector<std::unique_ptr<InternalIterator>> children;
  children.reserve(1 + snapshot->sstables->size());
  children.push_back(snapshot->active_memtable->NewIterator());
  for (const auto& sst : *snapshot->sstables) {
    children.push_back(sst->NewIterator());
  }

  return std::make_unique<DBIterator>(
      NewMergingIterator(std::move(children)), read_seq, snapshot);
}

uint64_t DB::LatestSequence() const noexcept {
  return impl_->latest_seq.load(std::memory_order_acquire);
}

}  // namespace lsm
