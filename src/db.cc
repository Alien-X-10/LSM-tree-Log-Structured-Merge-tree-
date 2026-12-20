#include "lsm/db.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "lsm/memtable.h"

namespace lsm {
namespace {

constexpr const char* kWalFileName = "000001.wal";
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
  SyncMode default_wal_sync_mode{SyncMode::kSync};
  std::unique_ptr<WALWriter> wal;
  MemTable memtable;

  std::mutex write_mu;
  std::condition_variable write_cv;
  std::deque<PendingWrite*> pending;
  bool committing{false};
  bool closed{false};
  uint64_t next_seq{1};
  std::atomic<uint64_t> latest_seq{0};

  Status Write(const WriteOptions& options,
               OpType op_type,
               std::string_view key,
               std::string_view value) {
    if (!IsValidSyncMode(options.sync_mode)) {
      return Status::InvalidArgument("invalid WriteOptions sync_mode");
    }
    if (op_type == OpType::kDelete && !value.empty()) {
      return Status::InvalidArgument("Delete must have empty value");
    }
    if (key.size() > std::numeric_limits<uint32_t>::max() ||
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
    req.sync_mode = options.sync_mode;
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

    // Leader owns exclusive WAL write access and single-writer MemTable access
    // while `committing == true`; `write_mu` is released so new writers can
    // enqueue concurrently into the next group-commit batch.
    Status commit_status = Status::Ok();
    size_t appended = 0;
    const uint64_t base_seq = next_seq;
    if (base_seq > std::numeric_limits<uint64_t>::max() -
                       static_cast<uint64_t>(batch.size())) {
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
              memtable.Add(w->seq_no, w->op_type, w->key, w->value);
          if (!commit_status.ok()) {
            break;
          }
          ++inserted;
        }
        if (inserted > 0) {
          latest_seq.store(batch[inserted - 1]->seq_no,
                           std::memory_order_release);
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

  auto impl = std::make_unique<Impl>();
  impl->db_dir = clean_dir;
  impl->default_wal_sync_mode = options.wal_sync_mode;

  const std::filesystem::path wal_path = clean_dir / kWalFileName;
  const bool wal_exists = std::filesystem::exists(wal_path, ec);
  if (ec) {
    return Status::IOError("stat WAL file failed: " + ec.message());
  }

  uint64_t max_replayed_seq = 0;
  if (wal_exists) {
    std::unique_ptr<WALReader> reader;
    Status status = WALReader::Open(wal_path, &reader);
    if (!status.ok()) {
      return status;
    }
    status = reader->Replay([&](const WalRecord& record) {
      const Status add_status = impl->memtable.Add(
          record.seq_no, record.op_type, record.key, record.value);
      if (!add_status.ok()) {
        return add_status;
      }
      max_replayed_seq = std::max(max_replayed_seq, record.seq_no);
      return Status::Ok();
    });
    if (!status.ok()) {
      return status;
    }
  } else if (!options.create_if_missing) {
    return Status::NotFound("WAL file does not exist: " + wal_path.string());
  }

  if (max_replayed_seq == std::numeric_limits<uint64_t>::max()) {
    return Status::Corruption("replayed WAL sequence number overflow");
  }
  impl->next_seq = max_replayed_seq + 1;
  impl->latest_seq.store(max_replayed_seq, std::memory_order_release);

  // DB coordinates per-write SyncMode and batching above the WAL so sequence
  // numbers match exact on-disk order and a single fsync covers each batch.
  Status open_status =
      WALWriter::Open(wal_path, SyncMode::kNone, &impl->wal);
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
  const uint64_t read_seq = options.snapshot_seq.value_or(
      impl_->latest_seq.load(std::memory_order_acquire));
  return impl_->memtable.Get(key, read_seq, value);
}

uint64_t DB::LatestSequence() const noexcept {
  return impl_->latest_seq.load(std::memory_order_acquire);
}

}  // namespace lsm
