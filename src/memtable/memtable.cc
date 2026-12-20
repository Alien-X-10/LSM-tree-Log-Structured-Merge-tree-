#include "lsm/memtable.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>

#include "lsm/arena.h"
#include "lsm/coding.h"
#include "lsm/skiplist.h"

namespace lsm {
namespace {

// Arena entry wire format (binary/NUL-safe, explicit little-endian):
// [key_len:4 | user_key:key_len | seq_no:8 | op_type:1 | val_len:4 | value:val_len]
constexpr size_t kEntryFixedOverhead = 4u + 8u + 1u + 4u;  // 17 bytes

struct DecodedEntry {
  InternalKey key;
  std::string_view value;
};

DecodedEntry DecodeEntry(const char* entry) noexcept {
  const uint32_t key_len = DecodeFixed32(entry);
  const char* key_ptr = entry + 4;
  const char* meta_ptr = key_ptr + key_len;
  const uint64_t seq_no = DecodeFixed64(meta_ptr);
  const OpType op_type = static_cast<OpType>(static_cast<uint8_t>(meta_ptr[8]));
  const uint32_t val_len = DecodeFixed32(meta_ptr + 9);
  const char* val_ptr = meta_ptr + 13;

  DecodedEntry out;
  out.key.user_key = std::string_view(key_ptr, key_len);
  out.key.seq_no = seq_no;
  out.key.op_type = op_type;
  out.value = std::string_view(val_ptr, val_len);
  return out;
}

void EncodeEntryInto(char* dst,
                     uint64_t seq_no,
                     uint8_t raw_op,
                     std::string_view user_key,
                     std::string_view value) noexcept {
  EncodeFixed32(dst, static_cast<uint32_t>(user_key.size()));
  size_t offset = 4;
  if (!user_key.empty()) {
    std::memcpy(dst + offset, user_key.data(), user_key.size());
    offset += user_key.size();
  }
  EncodeFixed64(dst + offset, seq_no);
  offset += 8;
  dst[offset] = static_cast<char>(raw_op);
  offset += 1;
  EncodeFixed32(dst + offset, static_cast<uint32_t>(value.size()));
  offset += 4;
  if (!value.empty()) {
    std::memcpy(dst + offset, value.data(), value.size());
  }
}

bool IsValidOpType(OpType op_type) noexcept {
  return op_type == OpType::kPut || op_type == OpType::kDelete;
}

}  // namespace

int InternalKeyComparator::operator()(const InternalKey& a,
                                      const InternalKey& b) const noexcept {
  const int key_cmp = a.user_key.compare(b.user_key);
  if (key_cmp != 0) {
    return key_cmp;
  }
  // Newer sequence numbers sort first so MVCC snapshot seeks land directly on
  // the latest visible version <= snapshot_seq.
  if (a.seq_no > b.seq_no) {
    return -1;
  }
  if (a.seq_no < b.seq_no) {
    return 1;
  }
  const uint8_t raw_a = static_cast<uint8_t>(a.op_type);
  const uint8_t raw_b = static_cast<uint8_t>(b.op_type);
  if (raw_a > raw_b) {
    return -1;
  }
  if (raw_a < raw_b) {
    return 1;
  }
  return 0;
}

int InternalKeyComparator::operator()(const char* encoded_a,
                                      const char* encoded_b) const noexcept {
  const DecodedEntry a = DecodeEntry(encoded_a);
  const DecodedEntry b = DecodeEntry(encoded_b);
  return (*this)(a.key, b.key);
}

struct MemTable::Impl {
  Arena arena;
  InternalKeyComparator comparator;
  SkipList<const char*, InternalKeyComparator> table;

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
  if (user_key.size() > std::numeric_limits<uint32_t>::max() ||
      value.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("MemTable key or value exceeds uint32_t max");
  }

  const size_t entry_size =
      kEntryFixedOverhead + user_key.size() + value.size();
  char* buf = impl_->arena.Allocate(entry_size);
  EncodeEntryInto(buf, seq_no, static_cast<uint8_t>(op_type), user_key, value);
  impl_->table.Insert(buf);
  return Status::Ok();
}

Status MemTable::Get(std::string_view user_key,
                     uint64_t snapshot_seq,
                     std::string* value) const {
  if (value == nullptr) {
    return Status::InvalidArgument("MemTable::Get value pointer is null");
  }
  if (user_key.size() > std::numeric_limits<uint32_t>::max()) {
    return Status::InvalidArgument("MemTable::Get user_key exceeds uint32_t max");
  }

  // Use op_type 0xFF so lookup key `(user_key, snapshot_seq, 0xFF)` orders
  // strictly before any real entry at `(user_key, snapshot_seq, kPut/kDelete)`.
  std::string lookup_buf(kEntryFixedOverhead + user_key.size(), '\0');
  EncodeEntryInto(lookup_buf.data(), snapshot_seq, 0xFFu, user_key, {});

  SkipList<const char*, InternalKeyComparator>::Iterator iter(&impl_->table);
  iter.Seek(lookup_buf.data());
  if (!iter.Valid()) {
    return Status::NotFound();
  }

  const DecodedEntry entry = DecodeEntry(iter.key());
  if (entry.key.user_key != user_key) {
    return Status::NotFound();
  }
  if (entry.key.op_type == OpType::kDelete) {
    return Status::NotFound();
  }

  value->assign(entry.value.data(), entry.value.size());
  return Status::Ok();
}

size_t MemTable::ApproximateMemoryUsage() const noexcept {
  return impl_->arena.MemoryUsage();
}

}  // namespace lsm
