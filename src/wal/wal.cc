#include "lsm/wal.h"

namespace lsm {

struct WALWriter::Impl {
  std::filesystem::path file_path;
};

WALWriter::WALWriter(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

WALWriter::~WALWriter() = default;

Status WALWriter::Open(const std::filesystem::path& /*path*/,
                       SyncMode /*sync_mode*/,
                       std::unique_ptr<WALWriter>* /*out*/) {
  // TODO(M1): Implement POSIX WAL writer open + directory fsync.
  return Status::InvalidArgument("WALWriter::Open not implemented");
}

Status WALWriter::Append(const WalRecord& /*record*/) {
  // TODO(M1): Implement WAL framing, CRC32C, 64 MiB cap, and SyncMode handling.
  return Status::InvalidArgument("WALWriter::Append not implemented");
}

Status WALWriter::Sync() {
  // TODO(M1): Implement fsync().
  return Status::InvalidArgument("WALWriter::Sync not implemented");
}

Status WALWriter::Close() {
  // TODO(M1): Implement WAL close.
  return Status::InvalidArgument("WALWriter::Close not implemented");
}

uint64_t WALWriter::FileSize() const noexcept {
  // TODO(M1): Return tracked WAL file size.
  return 0;
}

const std::filesystem::path& WALWriter::path() const noexcept {
  return impl_->file_path;
}

struct WALReader::Impl {
  std::filesystem::path file_path;
};

WALReader::WALReader(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

WALReader::~WALReader() = default;

Status WALReader::Open(const std::filesystem::path& /*path*/,
                       std::unique_ptr<WALReader>* /*out*/) {
  // TODO(M1): Implement POSIX WAL reader open.
  return Status::InvalidArgument("WALReader::Open not implemented");
}

Status WALReader::ReadNext(WalRecord* /*record*/, bool* /*eof*/) {
  // TODO(M1): Implement WAL record decoding and CRC32C verification.
  return Status::InvalidArgument("WALReader::ReadNext not implemented");
}

Status WALReader::Replay(const RecordCallback& /*callback*/,
                         uint64_t* /*truncated_bytes*/) {
  // TODO(M1): Implement WAL replay with torn-tail truncation and corruption checks.
  return Status::InvalidArgument("WALReader::Replay not implemented");
}

Status WALReader::TruncateToValidOffset() {
  // TODO(M1): Implement ftruncate() + fsync() to last valid offset.
  return Status::InvalidArgument("WALReader::TruncateToValidOffset not implemented");
}

uint64_t WALReader::LastValidOffset() const noexcept {
  // TODO(M1): Return last valid record offset.
  return 0;
}

const std::filesystem::path& WALReader::path() const noexcept {
  return impl_->file_path;
}

}  // namespace lsm
