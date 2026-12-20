#include "lsm/wal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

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

#include "lsm/coding.h"

namespace lsm {
namespace {

constexpr size_t kWalLengthPrefixSize = 8;  // crc32c (4) + payload_len (4)
constexpr size_t kMaxGroupCommitRequests = 64;
constexpr size_t kMaxGroupCommitBytes = 1024u * 1024u;  // 1 MiB

Status MakeIOError(const std::string& context, int err) {
  return Status::IOError(context + ": " + std::system_category().message(err));
}

bool IsValidOpType(uint8_t raw) noexcept {
  return raw == static_cast<uint8_t>(OpType::kPut) ||
         raw == static_cast<uint8_t>(OpType::kDelete);
}

Status WriteAll(int fd,
                const char* data,
                size_t len,
                size_t* bytes_written = nullptr) {
  size_t total = 0;
  while (total < len) {
    const ssize_t n = ::write(fd, data + total, len - total);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      if (bytes_written != nullptr) {
        *bytes_written = total;
      }
      return MakeIOError("write failed", errno);
    }
    if (n == 0) {
      if (bytes_written != nullptr) {
        *bytes_written = total;
      }
      return Status::IOError("write returned 0 bytes");
    }
    total += static_cast<size_t>(n);
  }
  if (bytes_written != nullptr) {
    *bytes_written = total;
  }
  return Status::Ok();
}

Status ReadAll(int fd, char* dst, size_t len, size_t* bytes_read) {
  size_t total = 0;
  while (total < len) {
    const ssize_t n = ::read(fd, dst + total, len - total);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      *bytes_read = total;
      return MakeIOError("read failed", errno);
    }
    if (n == 0) {
      break;
    }
    total += static_cast<size_t>(n);
  }
  *bytes_read = total;
  return Status::Ok();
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

Status GetFileSize(int fd, uint64_t* size_out) {
  struct stat st {};
  if (::fstat(fd, &st) != 0) {
    return MakeIOError("fstat failed", errno);
  }
  if (st.st_size < 0) {
    return Status::IOError("fstat returned negative file size");
  }
  *size_out = static_cast<uint64_t>(st.st_size);
  return Status::Ok();
}

Status TruncateFd(int fd, uint64_t offset) {
  if (offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
    return Status::InvalidArgument("truncate offset exceeds off_t range");
  }
  while (::ftruncate(fd, static_cast<off_t>(offset)) != 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("ftruncate failed", errno);
  }
  return FsyncFile(fd);
}

Status SeekFd(int fd, uint64_t offset) {
  if (offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
    return Status::InvalidArgument("seek offset exceeds off_t range");
  }
  if (::lseek(fd, static_cast<off_t>(offset), SEEK_SET) < 0) {
    return MakeIOError("lseek failed", errno);
  }
  return Status::Ok();
}

Status EncodeRecord(const WalRecord& record, std::string* out) {
  const uint8_t raw_op = static_cast<uint8_t>(record.op_type);
  if (!IsValidOpType(raw_op)) {
    return Status::InvalidArgument("invalid WAL OpType");
  }
  if (record.op_type == OpType::kDelete && !record.value.empty()) {
    return Status::InvalidArgument("kDelete WAL record must have empty value");
  }
  if (record.key.size() > std::numeric_limits<uint32_t>::max() ||
      record.value.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("WAL key or value exceeds uint32_t max");
  }

  const uint64_t key_len = static_cast<uint64_t>(record.key.size());
  const uint64_t val_len = static_cast<uint64_t>(record.value.size());
  const uint64_t payload_len = kWalPayloadFixedSize + key_len + val_len;
  const uint64_t total_size = kWalLengthPrefixSize + payload_len;
  if (total_size > kWalMaxRecordSize) {
    return Status::InvalidArgument("WAL record exceeds 64 MiB limit");
  }

  out->clear();
  out->resize(static_cast<size_t>(total_size));
  char* buf = out->data();

  // Header layout:
  // [crc32c:4 | payload_len:4 | op_type:1 | seq_no:8 | key_len:4 | val_len:4]
  EncodeFixed32(buf + 4, static_cast<uint32_t>(payload_len));
  buf[8] = static_cast<char>(raw_op);
  EncodeFixed64(buf + 9, record.seq_no);
  EncodeFixed32(buf + 17, static_cast<uint32_t>(key_len));
  EncodeFixed32(buf + 21, static_cast<uint32_t>(val_len));

  size_t body_offset = kWalHeaderSize;
  if (!record.key.empty()) {
    out->replace(body_offset, record.key.size(), record.key);
    body_offset += record.key.size();
  }
  if (!record.value.empty()) {
    out->replace(body_offset, record.value.size(), record.value);
  }

  const uint32_t crc =
      Crc32c(buf + kWalChecksumOffset,
             static_cast<size_t>(total_size) - kWalChecksumOffset);
  EncodeFixed32(buf, crc);
  return Status::Ok();
}

struct ParsedHeader {
  uint32_t stored_crc{0};
  uint32_t payload_len{0};
  OpType op_type{OpType::kPut};
  uint64_t seq_no{0};
  uint32_t key_len{0};
  uint32_t val_len{0};
  uint64_t record_size{0};
};

Status ParseAndValidateHeader(const char* hdr, ParsedHeader* out) {
  const uint32_t stored_crc = DecodeFixed32(hdr);
  const uint32_t payload_len = DecodeFixed32(hdr + 4);
  const uint8_t raw_op = static_cast<uint8_t>(hdr[8]);
  const uint64_t seq_no = DecodeFixed64(hdr + 9);
  const uint32_t key_len = DecodeFixed32(hdr + 17);
  const uint32_t val_len = DecodeFixed32(hdr + 21);

  if (payload_len < kWalPayloadFixedSize) {
    return Status::Corruption("WAL payload_len smaller than fixed payload");
  }
  const uint64_t record_size =
      kWalLengthPrefixSize + static_cast<uint64_t>(payload_len);
  if (record_size > kWalMaxRecordSize) {
    return Status::Corruption("WAL record size exceeds 64 MiB limit");
  }
  const uint64_t expected_payload =
      static_cast<uint64_t>(kWalPayloadFixedSize) + key_len + val_len;
  if (expected_payload != payload_len) {
    return Status::Corruption("WAL payload_len inconsistent with key/val lengths");
  }
  if (!IsValidOpType(raw_op)) {
    return Status::Corruption("WAL record has invalid op_type");
  }
  const OpType op_type = static_cast<OpType>(raw_op);
  if (op_type == OpType::kDelete && val_len != 0u) {
    return Status::Corruption("WAL kDelete record has non-zero val_len");
  }

  out->stored_crc = stored_crc;
  out->payload_len = payload_len;
  out->op_type = op_type;
  out->seq_no = seq_no;
  out->key_len = key_len;
  out->val_len = val_len;
  out->record_size = record_size;
  return Status::Ok();
}

uint32_t ComputeRecordCrc(const char* hdr,
                          const std::string& key,
                          const std::string& value) noexcept {
  uint32_t crc =
      Crc32c(hdr + kWalChecksumOffset, kWalHeaderSize - kWalChecksumOffset);
  if (!key.empty()) {
    crc = Crc32cExtend(crc, key.data(), key.size());
  }
  if (!value.empty()) {
    crc = Crc32cExtend(crc, value.data(), value.size());
  }
  return crc;
}

struct WriteRequest {
  std::string encoded;
  Status status;
  bool done{false};
};

}  // namespace

struct WALWriter::Impl {
  std::filesystem::path file_path;
  SyncMode sync_mode{SyncMode::kSync};
  int fd{-1};
  std::atomic<uint64_t> file_size{0};

  std::mutex mu;
  std::condition_variable cv;
  std::deque<WriteRequest*> queue;
  bool flushing{false};
  bool closed{false};
};

WALWriter::WALWriter(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

WALWriter::~WALWriter() {
  const Status close_status = Close();
  (void)close_status;
}

Status WALWriter::Open(const std::filesystem::path& path,
                       SyncMode sync_mode,
                       std::unique_ptr<WALWriter>* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("WALWriter::Open output pointer is null");
  }
  out->reset();

  bool created = false;
  int fd = -1;
  while ((fd = ::open(path.c_str(),
                      O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_CLOEXEC,
                      0644)) < 0) {
    if (errno == EINTR) {
      continue;
    }
    if (errno == EEXIST) {
      break;
    }
    return MakeIOError("open WAL for create failed for " + path.string(), errno);
  }

  if (fd >= 0) {
    created = true;
  } else {
    while ((fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC)) < 0) {
      if (errno == EINTR) {
        continue;
      }
      return MakeIOError("open existing WAL failed for " + path.string(), errno);
    }
  }

  if (created) {
    const Status dir_status = FsyncDir(path.parent_path());
    if (!dir_status.ok()) {
      const Status close_status = CloseFd(fd);
      (void)close_status;
      return dir_status;
    }
  }

  uint64_t initial_size = 0;
  const Status stat_status = GetFileSize(fd, &initial_size);
  if (!stat_status.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return stat_status;
  }

  auto impl = std::make_unique<Impl>();
  impl->file_path = path;
  impl->sync_mode = sync_mode;
  impl->fd = fd;
  impl->file_size.store(initial_size, std::memory_order_release);

  out->reset(new WALWriter(std::move(impl)));
  return Status::Ok();
}

Status WALWriter::Append(const WalRecord& record) {
  WriteRequest req;
  const Status encode_status = EncodeRecord(record, &req.encoded);
  if (!encode_status.ok()) {
    return encode_status;
  }

  if (impl_->sync_mode != SyncMode::kGroupCommit) {
    int fd = -1;
    const bool do_sync = (impl_->sync_mode == SyncMode::kSync);
    {
      std::unique_lock<std::mutex> lock(impl_->mu);
      impl_->cv.wait(lock, [&]() {
        return impl_->closed || (!impl_->flushing && impl_->queue.empty());
      });
      if (impl_->closed) {
        return Status::InvalidArgument("WALWriter is closed");
      }
      impl_->flushing = true;
      fd = impl_->fd;
    }

    size_t written = 0;
    Status io_status =
        WriteAll(fd, req.encoded.data(), req.encoded.size(), &written);
    if (written > 0) {
      impl_->file_size.fetch_add(written, std::memory_order_release);
    }
    if (io_status.ok() && do_sync) {
      io_status = FsyncFile(fd);
    }

    {
      std::lock_guard<std::mutex> lock(impl_->mu);
      impl_->flushing = false;
    }
    impl_->cv.notify_all();
    return io_status;
  }

  // Group commit: enqueue outside disk I/O so new writers batch concurrently.
  std::vector<WriteRequest*> batch;
  std::string coalesced;
  int fd = -1;
  {
    std::unique_lock<std::mutex> lock(impl_->mu);
    if (impl_->closed) {
      return Status::InvalidArgument("WALWriter is closed");
    }
    impl_->queue.push_back(&req);
    impl_->cv.wait(lock, [&]() {
      return req.done ||
             (!impl_->flushing && !impl_->queue.empty() &&
              impl_->queue.front() == &req);
    });
    if (req.done) {
      return req.status;
    }
    if (impl_->closed) {
      while (!impl_->queue.empty()) {
        WriteRequest* w = impl_->queue.front();
        impl_->queue.pop_front();
        w->status = Status::InvalidArgument("WALWriter is closed");
        w->done = true;
      }
      impl_->cv.notify_all();
      return req.status;
    }

    impl_->flushing = true;
    fd = impl_->fd;

    size_t batch_bytes = 0;
    while (!impl_->queue.empty() && batch.size() < kMaxGroupCommitRequests) {
      WriteRequest* next = impl_->queue.front();
      if (!batch.empty() &&
          batch_bytes + next->encoded.size() > kMaxGroupCommitBytes) {
        break;
      }
      impl_->queue.pop_front();
      batch_bytes += next->encoded.size();
      batch.push_back(next);
    }

    if (batch.size() > 1) {
      coalesced.reserve(batch_bytes);
      for (const WriteRequest* w : batch) {
        coalesced.append(w->encoded);
      }
    }
  }

  const std::string& io_buf =
      (batch.size() == 1) ? batch[0]->encoded : coalesced;
  size_t written = 0;
  Status io_status = WriteAll(fd, io_buf.data(), io_buf.size(), &written);
  if (written > 0) {
    impl_->file_size.fetch_add(written, std::memory_order_release);
  }
  if (io_status.ok()) {
    io_status = FsyncFile(fd);
  }

  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    for (WriteRequest* w : batch) {
      w->status = io_status;
      w->done = true;
    }
    impl_->flushing = false;
  }
  impl_->cv.notify_all();
  return req.status;
}

Status WALWriter::Sync() {
  int fd = -1;
  {
    std::unique_lock<std::mutex> lock(impl_->mu);
    impl_->cv.wait(lock, [&]() {
      return impl_->closed || (!impl_->flushing && impl_->queue.empty());
    });
    if (impl_->closed) {
      return Status::InvalidArgument("WALWriter is closed");
    }
    impl_->flushing = true;
    fd = impl_->fd;
  }

  const Status sync_status = FsyncFile(fd);

  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->flushing = false;
  }
  impl_->cv.notify_all();
  return sync_status;
}

Status WALWriter::Close() {
  int fd_to_close = -1;
  {
    std::unique_lock<std::mutex> lock(impl_->mu);
    impl_->cv.wait(lock, [&]() {
      return impl_->closed || (!impl_->flushing && impl_->queue.empty());
    });
    if (impl_->closed) {
      return Status::Ok();
    }
    impl_->closed = true;
    impl_->flushing = true;
    fd_to_close = impl_->fd;
    impl_->fd = -1;
  }

  const Status close_status = CloseFd(fd_to_close);

  {
    std::lock_guard<std::mutex> lock(impl_->mu);
    impl_->flushing = false;
  }
  impl_->cv.notify_all();
  return close_status;
}

uint64_t WALWriter::FileSize() const noexcept {
  return impl_->file_size.load(std::memory_order_acquire);
}

const std::filesystem::path& WALWriter::path() const noexcept {
  return impl_->file_path;
}

struct WALReader::Impl {
  std::filesystem::path file_path;
  int fd{-1};
  uint64_t file_size{0};
  uint64_t last_valid_offset{0};
  uint64_t cursor{0};
};

WALReader::WALReader(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

WALReader::~WALReader() {
  if (impl_ != nullptr && impl_->fd >= 0) {
    const Status close_status = CloseFd(impl_->fd);
    (void)close_status;
    impl_->fd = -1;
  }
}

Status WALReader::Open(const std::filesystem::path& path,
                       std::unique_ptr<WALReader>* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("WALReader::Open output pointer is null");
  }
  out->reset();

  int fd = -1;
  while ((fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC)) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("open WAL for read/recovery failed for " + path.string(),
                       errno);
  }

  uint64_t file_size = 0;
  const Status stat_status = GetFileSize(fd, &file_size);
  if (!stat_status.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return stat_status;
  }

  auto impl = std::make_unique<Impl>();
  impl->file_path = path;
  impl->fd = fd;
  impl->file_size = file_size;
  impl->last_valid_offset = 0;
  impl->cursor = 0;

  out->reset(new WALReader(std::move(impl)));
  return Status::Ok();
}

Status WALReader::ReadNext(WalRecord* record, bool* eof) {
  if (record == nullptr || eof == nullptr) {
    return Status::InvalidArgument("WALReader::ReadNext output pointer is null");
  }
  *eof = false;

  if (impl_->fd < 0) {
    return Status::InvalidArgument("WALReader is closed");
  }

  const uint64_t remaining = impl_->file_size - impl_->last_valid_offset;
  if (remaining == 0) {
    *eof = true;
    return Status::Ok();
  }
  if (remaining < kWalHeaderSize) {
    return Status::Corruption("WAL trailing truncated header");
  }

  if (impl_->cursor != impl_->last_valid_offset) {
    const Status seek_status = SeekFd(impl_->fd, impl_->last_valid_offset);
    if (!seek_status.ok()) {
      return seek_status;
    }
    impl_->cursor = impl_->last_valid_offset;
  }

  char hdr[kWalHeaderSize];
  size_t bytes_read = 0;
  Status status = ReadAll(impl_->fd, hdr, kWalHeaderSize, &bytes_read);
  impl_->cursor += bytes_read;
  if (!status.ok()) {
    return status;
  }
  if (bytes_read < kWalHeaderSize) {
    return Status::Corruption("WAL truncated header");
  }

  ParsedHeader parsed;
  status = ParseAndValidateHeader(hdr, &parsed);
  if (!status.ok()) {
    return status;
  }
  if (parsed.record_size > remaining) {
    return Status::Corruption("WAL truncated record payload");
  }

  std::string key(parsed.key_len, '\0');
  if (parsed.key_len > 0) {
    status = ReadAll(impl_->fd, key.data(), key.size(), &bytes_read);
    impl_->cursor += bytes_read;
    if (!status.ok()) {
      return status;
    }
    if (bytes_read < key.size()) {
      return Status::Corruption("WAL truncated record key");
    }
  }

  std::string value(parsed.val_len, '\0');
  if (parsed.val_len > 0) {
    status = ReadAll(impl_->fd, value.data(), value.size(), &bytes_read);
    impl_->cursor += bytes_read;
    if (!status.ok()) {
      return status;
    }
    if (bytes_read < value.size()) {
      return Status::Corruption("WAL truncated record value");
    }
  }

  if (ComputeRecordCrc(hdr, key, value) != parsed.stored_crc) {
    return Status::Corruption("WAL record CRC32C mismatch");
  }

  record->op_type = parsed.op_type;
  record->seq_no = parsed.seq_no;
  record->key = std::move(key);
  record->value = std::move(value);
  impl_->last_valid_offset += parsed.record_size;
  return Status::Ok();
}

Status WALReader::Replay(const RecordCallback& callback,
                         uint64_t* truncated_bytes) {
  if (!callback) {
    return Status::InvalidArgument("WALReader::Replay callback is empty");
  }
  if (truncated_bytes != nullptr) {
    *truncated_bytes = 0;
  }
  if (impl_->fd < 0) {
    return Status::InvalidArgument("WALReader is closed");
  }

  while (true) {
    const uint64_t remaining = impl_->file_size - impl_->last_valid_offset;
    if (remaining == 0) {
      return Status::Ok();
    }

    // Torn header at tail.
    if (remaining < kWalHeaderSize) {
      const Status trunc_status = TruncateToValidOffset();
      if (!trunc_status.ok()) {
        return trunc_status;
      }
      if (truncated_bytes != nullptr) {
        *truncated_bytes = remaining;
      }
      return Status::Ok();
    }

    if (impl_->cursor != impl_->last_valid_offset) {
      const Status seek_status = SeekFd(impl_->fd, impl_->last_valid_offset);
      if (!seek_status.ok()) {
        return seek_status;
      }
      impl_->cursor = impl_->last_valid_offset;
    }

    char hdr[kWalHeaderSize];
    size_t bytes_read = 0;
    Status status = ReadAll(impl_->fd, hdr, kWalHeaderSize, &bytes_read);
    impl_->cursor += bytes_read;
    if (!status.ok()) {
      return status;
    }
    if (bytes_read < kWalHeaderSize) {
      const Status trunc_status = TruncateToValidOffset();
      if (!trunc_status.ok()) {
        return trunc_status;
      }
      if (truncated_bytes != nullptr) {
        *truncated_bytes = remaining;
      }
      return Status::Ok();
    }

    // Strict header invariant check: >= 25 bytes remain and header is invalid,
    // so payload_len cannot be trusted to prove this is the trailing record.
    ParsedHeader parsed;
    status = ParseAndValidateHeader(hdr, &parsed);
    if (!status.ok()) {
      return status;
    }

    // Valid header, truncated payload at tail.
    if (parsed.record_size > remaining) {
      const Status trunc_status = TruncateToValidOffset();
      if (!trunc_status.ok()) {
        return trunc_status;
      }
      if (truncated_bytes != nullptr) {
        *truncated_bytes = remaining;
      }
      return Status::Ok();
    }

    std::string key(parsed.key_len, '\0');
    if (parsed.key_len > 0) {
      status = ReadAll(impl_->fd, key.data(), key.size(), &bytes_read);
      impl_->cursor += bytes_read;
      if (!status.ok()) {
        return status;
      }
      if (bytes_read < key.size()) {
        const Status trunc_status = TruncateToValidOffset();
        if (!trunc_status.ok()) {
          return trunc_status;
        }
        if (truncated_bytes != nullptr) {
          *truncated_bytes = remaining;
        }
        return Status::Ok();
      }
    }

    std::string value(parsed.val_len, '\0');
    if (parsed.val_len > 0) {
      status = ReadAll(impl_->fd, value.data(), value.size(), &bytes_read);
      impl_->cursor += bytes_read;
      if (!status.ok()) {
        return status;
      }
      if (bytes_read < value.size()) {
        const Status trunc_status = TruncateToValidOffset();
        if (!trunc_status.ok()) {
          return trunc_status;
        }
        if (truncated_bytes != nullptr) {
          *truncated_bytes = remaining;
        }
        return Status::Ok();
      }
    }

    if (ComputeRecordCrc(hdr, key, value) != parsed.stored_crc) {
      if (impl_->last_valid_offset + parsed.record_size == impl_->file_size) {
        // Corrupt final record with no bytes following it: truncate torn tail.
        const Status trunc_status = TruncateToValidOffset();
        if (!trunc_status.ok()) {
          return trunc_status;
        }
        if (truncated_bytes != nullptr) {
          *truncated_bytes = parsed.record_size;
        }
        return Status::Ok();
      }
      return Status::Corruption("WAL mid-file record CRC32C mismatch");
    }

    WalRecord record;
    record.op_type = parsed.op_type;
    record.seq_no = parsed.seq_no;
    record.key = std::move(key);
    record.value = std::move(value);

    const Status cb_status = callback(record);
    if (!cb_status.ok()) {
      return cb_status;
    }
    impl_->last_valid_offset += parsed.record_size;
  }
}

Status WALReader::TruncateToValidOffset() {
  if (impl_->fd < 0) {
    return Status::InvalidArgument("WALReader is closed");
  }
  const Status trunc_status = TruncateFd(impl_->fd, impl_->last_valid_offset);
  if (!trunc_status.ok()) {
    return trunc_status;
  }
  const Status seek_status = SeekFd(impl_->fd, impl_->last_valid_offset);
  if (!seek_status.ok()) {
    return seek_status;
  }
  impl_->file_size = impl_->last_valid_offset;
  impl_->cursor = impl_->last_valid_offset;
  return Status::Ok();
}

uint64_t WALReader::LastValidOffset() const noexcept {
  return impl_->last_valid_offset;
}

const std::filesystem::path& WALReader::path() const noexcept {
  return impl_->file_path;
}

}  // namespace lsm
