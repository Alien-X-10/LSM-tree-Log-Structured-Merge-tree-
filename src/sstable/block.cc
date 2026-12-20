#include "lsm/block.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "lsm/coding.h"
#include "lsm/internal_key.h"

namespace lsm {
namespace {

constexpr size_t kEntryHeaderSize = 8;  // key_len (4) + val_len (4)

int CompareKeys(std::string_view a,
                std::string_view b,
                BlockKeyOrder order) noexcept {
  if (order == BlockKeyOrder::kInternalKey) {
    return CompareEncodedInternalKey(a, b);
  }
  return a.compare(b);
}

class BlockIterator final : public InternalIterator {
 public:
  BlockIterator(const BlockReader* reader, BlockKeyOrder key_order)
      : reader_(reader),
        key_order_(key_order),
        index_(reader->num_entries()) {}

  bool Valid() const override { return index_ < reader_->num_entries(); }

  void SeekToFirst() override {
    index_ = 0;
    CacheCurrent();
  }

  void Seek(std::string_view target) override {
    if (key_order_ == BlockKeyOrder::kInternalKey &&
        target.size() < kInternalKeyTagSize) {
      status_ = Status::InvalidArgument(
          "BlockIterator::Seek target InternalKey shorter than tag size");
      index_ = reader_->num_entries();
      return;
    }

    size_t left = 0;
    size_t right = reader_->num_entries();
    while (left < right) {
      const size_t mid = left + (right - left) / 2;
      std::string_view mid_key;
      reader_->EntryAt(mid, &mid_key, nullptr);
      if (CompareKeys(mid_key, target, key_order_) < 0) {
        left = mid + 1;
      } else {
        right = mid;
      }
    }
    index_ = left;
    CacheCurrent();
  }

  void Next() override {
    assert(Valid());
    ++index_;
    CacheCurrent();
  }

  std::string_view key() const override {
    assert(Valid());
    return key_;
  }

  std::string_view value() const override {
    assert(Valid());
    return value_;
  }

  Status status() const override { return status_; }

 private:
  void CacheCurrent() {
    if (Valid()) {
      reader_->EntryAt(index_, &key_, &value_);
    } else {
      key_ = {};
      value_ = {};
    }
  }

  const BlockReader* reader_{nullptr};
  BlockKeyOrder key_order_{BlockKeyOrder::kInternalKey};
  size_t index_{0};
  std::string_view key_;
  std::string_view value_;
  Status status_;
};

}  // namespace

void BlockBuilder::Add(std::string_view key, std::string_view value) {
  assert(!finished_);
  assert(buffer_.size() <= std::numeric_limits<uint32_t>::max());
  assert(key.size() <= std::numeric_limits<uint32_t>::max());
  assert(value.size() <= std::numeric_limits<uint32_t>::max());

  offsets_.push_back(static_cast<uint32_t>(buffer_.size()));
  PutFixed32(&buffer_, static_cast<uint32_t>(key.size()));
  PutFixed32(&buffer_, static_cast<uint32_t>(value.size()));
  if (!key.empty()) {
    buffer_.append(key.data(), key.size());
  }
  if (!value.empty()) {
    buffer_.append(value.data(), value.size());
  }
}

std::string_view BlockBuilder::Finish() {
  assert(!finished_);
  for (uint32_t offset : offsets_) {
    PutFixed32(&buffer_, offset);
  }
  PutFixed32(&buffer_, static_cast<uint32_t>(offsets_.size()));
  finished_ = true;
  return buffer_;
}

void BlockBuilder::Reset() {
  buffer_.clear();
  offsets_.clear();
  finished_ = false;
}

size_t BlockBuilder::CurrentSizeEstimate() const noexcept {
  if (finished_) {
    return buffer_.size();
  }
  return buffer_.size() + offsets_.size() * sizeof(uint32_t) +
         sizeof(uint32_t);
}

std::string AppendBlockChecksum(std::string_view body) {
  std::string out;
  out.reserve(body.size() + kBlockChecksumSize);
  if (!body.empty()) {
    out.append(body.data(), body.size());
  }
  PutFixed32(&out, Crc32c(body));
  return out;
}

Status VerifyAndStripBlockChecksum(std::string_view raw_with_crc,
                                   std::string_view* body_out) {
  if (body_out == nullptr) {
    return Status::InvalidArgument(
        "VerifyAndStripBlockChecksum output pointer is null");
  }
  if (raw_with_crc.size() < kBlockChecksumSize) {
    return Status::Corruption("block shorter than 4-byte CRC32C trailer");
  }
  const size_t body_size = raw_with_crc.size() - kBlockChecksumSize;
  const uint32_t stored_crc =
      DecodeFixed32(raw_with_crc.data() + body_size);
  const uint32_t computed_crc = Crc32c(raw_with_crc.data(), body_size);
  if (stored_crc != computed_crc) {
    return Status::Corruption("block CRC32C mismatch");
  }
  *body_out = raw_with_crc.substr(0, body_size);
  return Status::Ok();
}

BlockReader::BlockReader(std::string body, std::vector<uint32_t> offsets)
    : body_(std::move(body)), offsets_(std::move(offsets)) {}

Status BlockReader::Open(std::string raw_with_crc,
                         std::unique_ptr<BlockReader>* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("BlockReader::Open output pointer is null");
  }
  out->reset();

  std::string_view body;
  const Status crc_status = VerifyAndStripBlockChecksum(raw_with_crc, &body);
  if (!crc_status.ok()) {
    return crc_status;
  }
  if (body.size() < sizeof(uint32_t)) {
    return Status::Corruption("block body missing num_entries trailer");
  }

  const uint32_t num_entries =
      DecodeFixed32(body.data() + body.size() - sizeof(uint32_t));
  const uint64_t trailer_bytes =
      (static_cast<uint64_t>(num_entries) + 1ULL) * sizeof(uint32_t);
  if (trailer_bytes > body.size()) {
    return Status::Corruption("block offset table exceeds body size");
  }

  const size_t data_end = body.size() - static_cast<size_t>(trailer_bytes);
  const char* const offset_table = body.data() + data_end;

  std::vector<uint32_t> offsets;
  offsets.reserve(num_entries);
  uint64_t expected_offset = 0;
  for (uint32_t i = 0; i < num_entries; ++i) {
    const uint32_t offset =
        DecodeFixed32(offset_table + static_cast<size_t>(i) * sizeof(uint32_t));
    if (static_cast<uint64_t>(offset) != expected_offset) {
      return Status::Corruption("block entry offset out of sequence");
    }
    if (expected_offset + kEntryHeaderSize > data_end) {
      return Status::Corruption("block entry header exceeds data bounds");
    }
    const uint32_t key_len = DecodeFixed32(body.data() + offset);
    const uint32_t val_len = DecodeFixed32(body.data() + offset + 4);
    const uint64_t next_offset =
        expected_offset + kEntryHeaderSize + key_len + val_len;
    if (next_offset > data_end) {
      return Status::Corruption("block entry payload exceeds data bounds");
    }
    offsets.push_back(offset);
    expected_offset = next_offset;
  }

  if (expected_offset != data_end) {
    return Status::Corruption("block contains trailing unindexed bytes");
  }

  raw_with_crc.resize(body.size());
  out->reset(new BlockReader(std::move(raw_with_crc), std::move(offsets)));
  return Status::Ok();
}

void BlockReader::EntryAt(size_t index,
                          std::string_view* key_out,
                          std::string_view* value_out) const noexcept {
  assert(index < offsets_.size());
  const char* entry = body_.data() + offsets_[index];
  const uint32_t key_len = DecodeFixed32(entry);
  const uint32_t val_len = DecodeFixed32(entry + 4);
  const char* key_ptr = entry + kEntryHeaderSize;
  if (key_out != nullptr) {
    *key_out = std::string_view(key_ptr, key_len);
  }
  if (value_out != nullptr) {
    *value_out = std::string_view(key_ptr + key_len, val_len);
  }
}

std::unique_ptr<InternalIterator> BlockReader::NewIterator(
    BlockKeyOrder key_order) const {
  return std::make_unique<BlockIterator>(this, key_order);
}

}  // namespace lsm
