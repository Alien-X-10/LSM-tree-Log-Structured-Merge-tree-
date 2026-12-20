#include "lsm/sstable.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "lsm/coding.h"
#include "lsm/fault_injection.h"
#include "lsm/internal_key.h"

namespace lsm {
namespace {

constexpr size_t kFooterCrcCoverageBytes = 40;

Status MakeIOError(const std::string& context, int err) {
  return Status::IOError(context + ": " + std::system_category().message(err));
}

Status WriteAll(int fd, const char* data, size_t len) {
  size_t total = 0;
  while (total < len) {
    const ssize_t n = ::write(fd, data + total, len - total);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return MakeIOError("SSTable write failed", errno);
    }
    if (n == 0) {
      return Status::IOError("SSTable write returned 0 bytes");
    }
    total += static_cast<size_t>(n);
  }
  return Status::Ok();
}

Status PreadAll(int fd, char* dst, size_t len, uint64_t offset) {
  if (offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) ||
      len > static_cast<size_t>(std::numeric_limits<off_t>::max()) -
                static_cast<size_t>(offset)) {
    return Status::Corruption("SSTable pread offset/length overflow");
  }
  size_t total = 0;
  while (total < len) {
    const ssize_t n = ::pread(
        fd, dst + total, len - total, static_cast<off_t>(offset + total));
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return MakeIOError("SSTable pread failed", errno);
    }
    if (n == 0) {
      return Status::Corruption("SSTable unexpected EOF during pread");
    }
    total += static_cast<size_t>(n);
  }
  return Status::Ok();
}

Status FsyncFile(int fd) {
  while (::fsync(fd) != 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("SSTable fsync failed", errno);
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
    return MakeIOError("SSTable close failed", errno);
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

std::string EncodeBlockHandle(const BlockHandle& handle) {
  std::string out;
  out.reserve(kBlockHandleSize);
  PutFixed64(&out, handle.offset);
  PutFixed64(&out, handle.size);
  return out;
}

Status DecodeBlockHandle(std::string_view raw, BlockHandle* out) {
  if (raw.size() != kBlockHandleSize) {
    return Status::Corruption("invalid BlockHandle byte length");
  }
  out->offset = DecodeFixed64(raw.data());
  out->size = DecodeFixed64(raw.data() + 8);
  return Status::Ok();
}

std::string EncodeFooter(const BlockHandle& filter_handle,
                         const BlockHandle& index_handle) {
  std::string footer;
  footer.reserve(kSSTableFooterSize);
  PutFixed64(&footer, filter_handle.offset);
  PutFixed64(&footer, filter_handle.size);
  PutFixed64(&footer, index_handle.offset);
  PutFixed64(&footer, index_handle.size);
  PutFixed64(&footer, kSSTableMagic);
  const uint32_t crc = Crc32c(footer.data(), kFooterCrcCoverageBytes);
  PutFixed32(&footer, crc);
  PutFixed32(&footer, 0u);  // reserved
  assert(footer.size() == kSSTableFooterSize);
  return footer;
}

Status DecodeAndVerifyFooter(const char* raw,
                             uint64_t file_size,
                             BlockHandle* filter_handle,
                             BlockHandle* index_handle) {
  const uint64_t magic = DecodeFixed64(raw + 32);
  if (magic != kSSTableMagic) {
    return Status::Corruption("SSTable footer magic mismatch");
  }
  const uint32_t stored_crc = DecodeFixed32(raw + 40);
  const uint32_t computed_crc = Crc32c(raw, kFooterCrcCoverageBytes);
  if (stored_crc != computed_crc) {
    return Status::Corruption("SSTable footer CRC32C mismatch");
  }
  const uint32_t reserved = DecodeFixed32(raw + 44);
  if (reserved != 0u) {
    return Status::Corruption("SSTable footer reserved bytes non-zero");
  }

  filter_handle->offset = DecodeFixed64(raw + 0);
  filter_handle->size = DecodeFixed64(raw + 8);
  index_handle->offset = DecodeFixed64(raw + 16);
  index_handle->size = DecodeFixed64(raw + 24);

  const uint64_t footer_offset = file_size - kSSTableFooterSize;
  if (filter_handle->size < kBlockChecksumSize ||
      filter_handle->offset > footer_offset ||
      filter_handle->size > footer_offset - filter_handle->offset) {
    return Status::Corruption("SSTable filter block handle out of bounds");
  }
  const uint64_t filter_end = filter_handle->offset + filter_handle->size;
  if (index_handle->size < kBlockChecksumSize ||
      index_handle->offset < filter_end ||
      index_handle->offset > footer_offset ||
      index_handle->size > footer_offset - index_handle->offset ||
      index_handle->offset + index_handle->size != footer_offset) {
    return Status::Corruption("SSTable index block handle out of bounds");
  }
  return Status::Ok();
}

bool IsValidOpType(OpType op_type) noexcept {
  return op_type == OpType::kPut || op_type == OpType::kDelete;
}

class SSTableIterator final : public InternalIterator {
 public:
  SSTableIterator(const SSTableReader* table,
                  std::unique_ptr<InternalIterator> index_iter)
      : table_(table), index_iter_(std::move(index_iter)) {}

  bool Valid() const override {
    return status_.ok() && data_iter_ != nullptr && data_iter_->Valid();
  }

  void SeekToFirst() override {
    status_ = Status::Ok();
    data_iter_.reset();
    data_block_.reset();
    index_iter_->SeekToFirst();
    if (!index_iter_->status().ok()) {
      status_ = index_iter_->status();
      return;
    }
    LoadDataBlockAndSeekFirst();
  }

  void Seek(std::string_view target_internal_key) override {
    status_ = Status::Ok();
    data_iter_.reset();
    data_block_.reset();
    index_iter_->Seek(target_internal_key);
    if (!index_iter_->status().ok()) {
      status_ = index_iter_->status();
      return;
    }
    if (!index_iter_->Valid()) {
      return;
    }
    if (!LoadCurrentDataBlock()) {
      return;
    }
    data_iter_->Seek(target_internal_key);
    if (!data_iter_->status().ok()) {
      status_ = data_iter_->status();
      data_iter_.reset();
      data_block_.reset();
      return;
    }
    if (!data_iter_->Valid()) {
      index_iter_->Next();
      LoadDataBlockAndSeekFirst();
    }
  }

  void Next() override {
    assert(Valid());
    data_iter_->Next();
    if (!data_iter_->status().ok()) {
      status_ = data_iter_->status();
      data_iter_.reset();
      data_block_.reset();
      return;
    }
    if (!data_iter_->Valid()) {
      index_iter_->Next();
      LoadDataBlockAndSeekFirst();
    }
  }

  std::string_view key() const override {
    assert(Valid());
    return data_iter_->key();
  }

  std::string_view value() const override {
    assert(Valid());
    return data_iter_->value();
  }

  Status status() const override { return status_; }

 private:
  bool LoadCurrentDataBlock() {
    BlockHandle handle;
    Status s = DecodeBlockHandle(index_iter_->value(), &handle);
    if (!s.ok()) {
      status_ = s;
      data_iter_.reset();
      data_block_.reset();
      return false;
    }
    std::unique_ptr<BlockReader> block;
    s = table_->ReadDataBlock(handle, &block);
    if (!s.ok()) {
      status_ = s;
      data_iter_.reset();
      data_block_.reset();
      return false;
    }
    data_block_ = std::move(block);
    data_iter_ = data_block_->NewIterator(BlockKeyOrder::kInternalKey);
    return true;
  }

  void LoadDataBlockAndSeekFirst() {
    while (index_iter_->Valid()) {
      if (!LoadCurrentDataBlock()) {
        return;
      }
      data_iter_->SeekToFirst();
      if (!data_iter_->status().ok()) {
        status_ = data_iter_->status();
        data_iter_.reset();
        data_block_.reset();
        return;
      }
      if (data_iter_->Valid()) {
        return;
      }
      index_iter_->Next();
    }
    data_iter_.reset();
    data_block_.reset();
  }

  const SSTableReader* table_{nullptr};
  std::unique_ptr<InternalIterator> index_iter_;
  std::unique_ptr<BlockReader> data_block_;
  std::unique_ptr<InternalIterator> data_iter_;
  Status status_;
};

}  // namespace

SSTableBuilder::SSTableBuilder(std::filesystem::path final_path,
                               std::filesystem::path tmp_path,
                               int fd,
                               size_t bloom_bits_per_key)
    : final_path_(std::move(final_path)),
      tmp_path_(std::move(tmp_path)),
      fd_(fd),
      filter_builder_(bloom_bits_per_key) {}

SSTableBuilder::~SSTableBuilder() {
  if (!finished_ && !abandoned_) {
    Abandon();
  }
}

Status SSTableBuilder::Open(const std::filesystem::path& path,
                            size_t bloom_bits_per_key,
                            std::unique_ptr<SSTableBuilder>* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("SSTableBuilder::Open output is null");
  }
  out->reset();
  if (path.empty()) {
    return Status::InvalidArgument("SSTableBuilder::Open path is empty");
  }

  std::filesystem::path tmp_path = path;
  tmp_path += ".tmp";

  int fd = -1;
  while ((fd = ::open(tmp_path.c_str(),
                      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                      0644)) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("open SSTable tmp failed for " + tmp_path.string(),
                       errno);
  }

  out->reset(new SSTableBuilder(path, std::move(tmp_path), fd,
                                bloom_bits_per_key));
  return Status::Ok();
}

Status SSTableBuilder::Add(std::string_view encoded_internal_key,
                           std::string_view value) {
  if (finished_ || abandoned_ || fd_ < 0) {
    return Status::InvalidArgument("SSTableBuilder is not open");
  }

  InternalKey parsed;
  if (!DecodeInternalKey(encoded_internal_key, &parsed)) {
    return Status::InvalidArgument("SSTableBuilder::Add invalid InternalKey");
  }
  if (!IsValidOpType(parsed.op_type)) {
    return Status::InvalidArgument("SSTableBuilder::Add invalid OpType");
  }
  if (parsed.op_type == OpType::kDelete && !value.empty()) {
    return Status::InvalidArgument(
        "SSTableBuilder::Add kDelete must have empty value");
  }
  if (entry_count_ > 0 &&
      CompareEncodedInternalKey(last_key_, encoded_internal_key) >= 0) {
    return Status::InvalidArgument(
        "SSTableBuilder::Add keys must be strictly increasing");
  }

  if (entry_count_ == 0) {
    min_user_key_.assign(parsed.user_key.data(), parsed.user_key.size());
  }
  max_user_key_.assign(parsed.user_key.data(), parsed.user_key.size());
  if (parsed.seq_no > max_seq_no_) {
    max_seq_no_ = parsed.seq_no;
  }

  // Hash user key ONLY (deduplicating consecutive versions of the same user key).
  if (!has_last_user_key_ || last_user_key_ != parsed.user_key) {
    filter_builder_.AddUserKey(parsed.user_key);
    last_user_key_.assign(parsed.user_key.data(), parsed.user_key.size());
    has_last_user_key_ = true;
  }

  data_block_.Add(encoded_internal_key, value);
  last_key_.assign(encoded_internal_key.data(), encoded_internal_key.size());
  ++entry_count_;

  if (data_block_.CurrentSizeEstimate() >= kDefaultBlockSize) {
    return FlushDataBlock();
  }
  return Status::Ok();
}

Status SSTableBuilder::WriteBlock(std::string_view body,
                                  BlockHandle* handle_out) {
  const std::string with_crc = AppendBlockChecksum(body);
  const Status write_status = WriteAll(fd_, with_crc.data(), with_crc.size());
  if (!write_status.ok()) {
    return write_status;
  }
  handle_out->offset = offset_;
  handle_out->size = static_cast<uint64_t>(with_crc.size());
  offset_ += handle_out->size;
  return Status::Ok();
}

Status SSTableBuilder::FlushDataBlock() {
  if (data_block_.Empty()) {
    return Status::Ok();
  }
  const std::string_view body = data_block_.Finish();
  BlockHandle handle;
  const Status s = WriteBlock(body, &handle);
  if (!s.ok()) {
    return s;
  }
  index_block_.Add(last_key_, EncodeBlockHandle(handle));
  data_block_.Reset();
  return Status::Ok();
}

Status SSTableBuilder::Finish() {
  if (finished_ || abandoned_ || fd_ < 0) {
    return Status::InvalidArgument("SSTableBuilder is not open");
  }

  Status s = FlushDataBlock();
  if (!s.ok()) {
    return s;
  }

  const std::string filter_bytes = filter_builder_.Finish();
  BlockHandle filter_handle;
  s = WriteBlock(filter_bytes, &filter_handle);
  if (!s.ok()) {
    return s;
  }

  const std::string_view index_body = index_block_.Finish();
  BlockHandle index_handle;
  s = WriteBlock(index_body, &index_handle);
  if (!s.ok()) {
    return s;
  }

  const std::string footer = EncodeFooter(filter_handle, index_handle);
  s = WriteAll(fd_, footer.data(), footer.size());
  if (!s.ok()) {
    return s;
  }
  offset_ += footer.size();

  s = FsyncFile(fd_);
  if (!s.ok()) {
    return s;
  }

  const int closing_fd = fd_;
  fd_ = -1;
  s = CloseFd(closing_fd);
  if (!s.ok()) {
    return s;
  }

  s = MaybeInjectFault(FaultPoint::kAfterSstTmpWrite, tmp_path_.string());
  if (!s.ok()) {
    // Simulate an abrupt stop before rename: leave `<path>.tmp` on disk so
    // recovery tests can verify orphan `.tmp` garbage collection.
    abandoned_ = true;
    return s;
  }

  if (::rename(tmp_path_.c_str(), final_path_.c_str()) != 0) {
    return MakeIOError("rename SSTable tmp failed", errno);
  }

  s = FsyncDir(final_path_.parent_path());
  if (!s.ok()) {
    return s;
  }

  finished_ = true;
  return MaybeInjectFault(FaultPoint::kAfterSstRename, final_path_.string());
}

void SSTableBuilder::Abandon() {
  if (abandoned_ || finished_) {
    return;
  }
  abandoned_ = true;
  if (fd_ >= 0) {
    const Status close_status = CloseFd(fd_);
    (void)close_status;
    fd_ = -1;
  }
  std::error_code ec;
  std::filesystem::remove(tmp_path_, ec);
}

SSTableReader::SSTableReader(std::filesystem::path path,
                             int fd,
                             uint64_t file_size,
                             uint64_t data_section_end,
                             BloomFilterReader bloom_filter,
                             std::unique_ptr<BlockReader> index_block)
    : path_(std::move(path)),
      fd_(fd),
      file_size_(file_size),
      data_section_end_(data_section_end),
      bloom_filter_(std::move(bloom_filter)),
      index_block_(std::move(index_block)) {}

SSTableReader::~SSTableReader() {
  if (fd_ >= 0) {
    const Status close_status = CloseFd(fd_);
    (void)close_status;
    fd_ = -1;
  }
}

Status SSTableReader::Open(const std::filesystem::path& path,
                           std::unique_ptr<SSTableReader>* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("SSTableReader::Open output is null");
  }
  out->reset();

  int fd = -1;
  while ((fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC)) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("open SSTable failed for " + path.string(), errno);
  }

  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size < 0) {
    const int err = errno;
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return MakeIOError("fstat SSTable failed", err);
  }
  const uint64_t file_size = static_cast<uint64_t>(st.st_size);
  if (file_size < kSSTableFooterSize) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return Status::Corruption("SSTable file smaller than 48-byte footer");
  }

  char footer_buf[kSSTableFooterSize];
  Status s = PreadAll(fd, footer_buf, kSSTableFooterSize,
                      file_size - kSSTableFooterSize);
  if (!s.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return s;
  }

  BlockHandle filter_handle;
  BlockHandle index_handle;
  s = DecodeAndVerifyFooter(footer_buf, file_size, &filter_handle,
                            &index_handle);
  if (!s.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return s;
  }

  // Load and verify Bloom filter block.
  std::string raw_filter(static_cast<size_t>(filter_handle.size), '\0');
  s = PreadAll(fd, raw_filter.data(), raw_filter.size(), filter_handle.offset);
  if (!s.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return s;
  }
  std::string_view filter_body;
  s = VerifyAndStripBlockChecksum(raw_filter, &filter_body);
  if (!s.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return Status::Corruption("SSTable Bloom filter block: " + s.message());
  }
  BloomFilterReader bloom_filter;
  s = BloomFilterReader::Open(filter_body, &bloom_filter);
  if (!s.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return s;
  }

  // Load and verify Index block.
  std::string raw_index(static_cast<size_t>(index_handle.size), '\0');
  s = PreadAll(fd, raw_index.data(), raw_index.size(), index_handle.offset);
  if (!s.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return s;
  }
  std::unique_ptr<BlockReader> index_block;
  s = BlockReader::Open(std::move(raw_index), &index_block);
  if (!s.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return Status::Corruption("SSTable index block: " + s.message());
  }

  // Validate every index entry key and BlockHandle against the data section.
  const uint64_t data_section_end = filter_handle.offset;
  uint64_t expected_data_offset = 0;
  for (size_t i = 0; i < index_block->num_entries(); ++i) {
    std::string_view ikey;
    std::string_view val;
    index_block->EntryAt(i, &ikey, &val);
    if (ikey.size() < kInternalKeyTagSize) {
      const Status close_status = CloseFd(fd);
      (void)close_status;
      return Status::Corruption("SSTable index entry has invalid InternalKey");
    }
    BlockHandle h;
    s = DecodeBlockHandle(val, &h);
    if (!s.ok() || h.size < kBlockChecksumSize ||
        h.offset != expected_data_offset || h.offset > data_section_end ||
        h.size > data_section_end - h.offset) {
      const Status close_status = CloseFd(fd);
      (void)close_status;
      return Status::Corruption("SSTable index data block handle invalid");
    }
    expected_data_offset += h.size;
  }
  if (expected_data_offset != data_section_end) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return Status::Corruption("SSTable data section contains unindexed bytes");
  }

  out->reset(new SSTableReader(path, fd, file_size, data_section_end,
                               std::move(bloom_filter),
                               std::move(index_block)));
  return Status::Ok();
}

Status SSTableReader::ReadDataBlock(const BlockHandle& handle,
                                    std::unique_ptr<BlockReader>* out) const {
  if (out == nullptr) {
    return Status::InvalidArgument("ReadDataBlock output pointer is null");
  }
  out->reset();
  if (handle.size < kBlockChecksumSize ||
      handle.offset > data_section_end_ ||
      handle.size > data_section_end_ - handle.offset) {
    return Status::Corruption("SSTable data block handle out of bounds");
  }

  std::string raw(static_cast<size_t>(handle.size), '\0');
  data_block_reads_.fetch_add(1, std::memory_order_relaxed);
  if (stats_sink_ != nullptr) {
    stats_sink_->data_block_reads.fetch_add(1, std::memory_order_relaxed);
  }
  Status s = PreadAll(fd_, raw.data(), raw.size(), handle.offset);
  if (!s.ok()) {
    return s;
  }
  s = BlockReader::Open(std::move(raw), out);
  if (!s.ok()) {
    return Status::Corruption("SSTable data block: " + s.message());
  }
  return Status::Ok();
}

Status SSTableReader::Get(std::string_view user_key,
                          uint64_t read_seq,
                          std::string* value,
                          bool* is_tombstone) const {
  if (is_tombstone != nullptr) {
    *is_tombstone = false;
  }
  if (value == nullptr) {
    return Status::InvalidArgument("SSTableReader::Get value pointer is null");
  }

  bloom_checks_.fetch_add(1, std::memory_order_relaxed);
  if (stats_sink_ != nullptr) {
    stats_sink_->bloom_checks.fetch_add(1, std::memory_order_relaxed);
  }
  if (!bloom_filter_.MayContain(user_key)) {
    bloom_negatives_.fetch_add(1, std::memory_order_relaxed);
    if (stats_sink_ != nullptr) {
      stats_sink_->bloom_negatives.fetch_add(1, std::memory_order_relaxed);
    }
    return Status::NotFound();
  }

  if (index_block_->num_entries() == 0) {
    return Status::NotFound();
  }

  const std::string lookup_key = MakeLookupInternalKey(user_key, read_seq);
  auto index_iter = index_block_->NewIterator(BlockKeyOrder::kInternalKey);
  index_iter->Seek(lookup_key);
  if (!index_iter->status().ok()) {
    return index_iter->status();
  }
  if (!index_iter->Valid()) {
    return Status::NotFound();
  }

  BlockHandle handle;
  Status s = DecodeBlockHandle(index_iter->value(), &handle);
  if (!s.ok()) {
    return s;
  }

  std::unique_ptr<BlockReader> data_block;
  s = ReadDataBlock(handle, &data_block);
  if (!s.ok()) {
    return s;
  }

  auto data_iter = data_block->NewIterator(BlockKeyOrder::kInternalKey);
  data_iter->Seek(lookup_key);
  if (!data_iter->status().ok()) {
    return data_iter->status();
  }
  if (!data_iter->Valid()) {
    return Status::NotFound();
  }

  InternalKey found;
  if (!data_iter->DecodeKey(&found)) {
    return Status::Corruption("SSTable data block contains corrupt InternalKey");
  }
  if (found.user_key != user_key) {
    return Status::NotFound();
  }
  if (found.op_type == OpType::kDelete) {
    if (is_tombstone != nullptr) {
      *is_tombstone = true;
    }
    return Status::NotFound();
  }
  if (found.op_type != OpType::kPut) {
    return Status::Corruption("SSTable data block contains invalid OpType");
  }

  const std::string_view val = data_iter->value();
  value->assign(val.data(), val.size());
  return Status::Ok();
}

std::unique_ptr<InternalIterator> SSTableReader::NewIterator() const {
  return std::make_unique<SSTableIterator>(
      this, index_block_->NewIterator(BlockKeyOrder::kInternalKey));
}

void SSTableReader::ResetStats() noexcept {
  bloom_checks_.store(0, std::memory_order_relaxed);
  bloom_negatives_.store(0, std::memory_order_relaxed);
  data_block_reads_.store(0, std::memory_order_relaxed);
}

void SSTableReader::AttachStatsSink(
    std::shared_ptr<SSTableIOStats> sink) noexcept {
  stats_sink_ = std::move(sink);
}

}  // namespace lsm
