#include "lsm/memtable.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>

#include "lsm/arena.h"
#include "lsm/coding.h"
#include "lsm/skiplist.h"

namespace lsm {
namespace {

// Arena entry format (binary/NUL-safe, explicit little-endian):
// [ikey_len:4 | internal_key:ikey_len | val_len:4 | value:val_len]
// where `internal_key` is canonical `[user_key | packed_tag:8 (LE)]`.
struct DecodedMemEntry {
  std::string_view internal_key;
  std::string_view value;
};

DecodedMemEntry DecodeMemEntry(const char* entry) noexcept {
  const uint32_t ikey_len = DecodeFixed32(entry);
  const char* ikey_ptr = entry + 4;
  const char* val_len_ptr = ikey_ptr + ikey_len;
  const uint32_t val_len = DecodeFixed32(val_len_ptr);
  const char* val_ptr = val_len_ptr + 4;

  DecodedMemEntry out;
  out.internal_key = std::string_view(ikey_ptr, ikey_len);
  out.value = std::string_view(val_ptr, val_len);
  return out;
}

void EncodeMemEntryInto(char* dst,
                        std::string_view user_key,
                        uint64_t seq_no,
                        uint8_t raw_op,
                        std::string_view value) noexcept {
  const uint32_t ikey_len =
      static_cast<uint32_t>(user_key.size() + kInternalKeyTagSize);
  EncodeFixed32(dst, ikey_len);
  size_t offset = 4;
  if (!user_key.empty()) {
    std::memcpy(dst + offset, user_key.data(), user_key.size());
    offset += user_key.size();
  }
  EncodeFixed64(dst + offset, PackInternalKeyTag(seq_no, raw_op));
  offset += kInternalKeyTagSize;
  EncodeFixed32(dst + offset, static_cast<uint32_t>(value.size()));
  offset += 4;
  if (!value.empty()) {
    std::memcpy(dst + offset, value.data(), value.size());
  }
}

bool IsValidOpType(OpType op_type) noexcept {
  return op_type == OpType::kPut || op_type == OpType::kDelete;
}

using MemTableSkipList = SkipList<const char*, InternalKeyComparator>;

class MemTableIterator final : public InternalIterator {
 public:
  explicit MemTableIterator(const MemTableSkipList* table) : iter_(table) {}

  bool Valid() const override { return iter_.Valid(); }

  void SeekToFirst() override {
    iter_.SeekToFirst();
    CacheCurrent();
  }

  void Seek(std::string_view target_internal_key) override {
    if (target_internal_key.size() < kInternalKeyTagSize ||
        target_internal_key.size() > std::numeric_limits<uint32_t>::max()) {
      status_ = Status::InvalidArgument(
          "MemTableIterator::Seek target internal key invalid size");
      return;
    }
    lookup_buf_.clear();
    lookup_buf_.reserve(4u + target_internal_key.size() + 4u);
    PutFixed32(&lookup_buf_, static_cast<uint32_t>(target_internal_key.size()));
    lookup_buf_.append(target_internal_key.data(), target_internal_key.size());
    PutFixed32(&lookup_buf_, 0u);
    iter_.Seek(lookup_buf_.data());
    CacheCurrent();
  }

  void Next() override {
    assert(Valid());
    iter_.Next();
    CacheCurrent();
  }

  std::string_view key() const override {
    assert(Valid());
    return current_.internal_key;
  }

  std::string_view value() const override {
    assert(Valid());
    return current_.value;
  }

  Status status() const override { return status_; }

 private:
  void CacheCurrent() {
    if (iter_.Valid()) {
      current_ = DecodeMemEntry(iter_.key());
    } else {
      current_ = DecodedMemEntry{};
    }
  }

  MemTableSkipList::Iterator iter_;
  DecodedMemEntry current_;
  std::string lookup_buf_;
  Status status_;
};

}  // namespace

int InternalKeyComparator::operator()(const char* encoded_a,
                                      const char* encoded_b) const noexcept {
  const DecodedMemEntry a = DecodeMemEntry(encoded_a);
  const DecodedMemEntry b = DecodeMemEntry(encoded_b);
  return CompareEncodedInternalKey(a.internal_key, b.internal_key);
}

struct MemTable::Impl {
  Arena arena;
  InternalKeyComparator comparator;
  MemTableSkipList table;

  Impl() : table(comparator, &arena) {}
};

MemTable::MemTable() : impl_(std::make_unique<Impl>()) {}

MemTable::~MemTable() = default;

Status MemTable::Add(uint64_t seq_no,
                     OpType op_type,
                     std::string_view user_key,
                     std::string_view value) {
  if (!IsValidOpType(op_type)) {
    return Status::InvalidArgument("invalid MemTable OpType");
  }
  if (op_type == OpType::kDelete && !value.empty()) {
    return Status::InvalidArgument("kDelete MemTable entry must have empty value");
  }
  if (seq_no > kMaxSequenceNumber) {
    return Status::InvalidArgument("MemTable seq_no exceeds 56-bit max");
  }
  if (user_key.size() >
          std::numeric_limits<uint32_t>::max() - kInternalKeyTagSize ||
      value.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("MemTable key or value exceeds uint32_t max");
  }

  const size_t entry_size =
      4u + user_key.size() + kInternalKeyTagSize + 4u + value.size();
  char* buf = impl_->arena.Allocate(entry_size);
  EncodeMemEntryInto(buf, user_key, seq_no, static_cast<uint8_t>(op_type),
                     value);
  impl_->table.Insert(buf);
  return Status::Ok();
}

Status MemTable::Get(std::string_view user_key,
                     uint64_t snapshot_seq,
                     std::string* value,
                     bool* is_tombstone) const {
  if (is_tombstone != nullptr) {
    *is_tombstone = false;
  }
  if (value == nullptr) {
    return Status::InvalidArgument("MemTable::Get value pointer is null");
  }
  if (user_key.size() >
      std::numeric_limits<uint32_t>::max() - kInternalKeyTagSize) {
    return Status::InvalidArgument("MemTable::Get user_key exceeds uint32_t max");
  }

  const uint64_t clamped_seq = std::min(snapshot_seq, kMaxSequenceNumber);
  std::string lookup_buf(
      4u + user_key.size() + kInternalKeyTagSize + 4u, '\0');
  EncodeMemEntryInto(lookup_buf.data(), user_key, clamped_seq, kLookupOpType,
                     {});

  MemTableSkipList::Iterator iter(&impl_->table);
  iter.Seek(lookup_buf.data());
  if (!iter.Valid()) {
    return Status::NotFound();
  }

  const DecodedMemEntry entry = DecodeMemEntry(iter.key());
  InternalKey key;
  if (!DecodeInternalKey(entry.internal_key, &key)) {
    return Status::Corruption("corrupt InternalKey in MemTable");
  }
  if (key.user_key != user_key) {
    return Status::NotFound();
  }
  if (key.op_type == OpType::kDelete) {
    if (is_tombstone != nullptr) {
      *is_tombstone = true;
    }
    return Status::NotFound();
  }

  value->assign(entry.value.data(), entry.value.size());
  return Status::Ok();
}

std::unique_ptr<InternalIterator> MemTable::NewIterator() const {
  return std::make_unique<MemTableIterator>(&impl_->table);
}

size_t MemTable::ApproximateMemoryUsage() const noexcept {
  return impl_->arena.MemoryUsage();
}

}  // namespace lsm
