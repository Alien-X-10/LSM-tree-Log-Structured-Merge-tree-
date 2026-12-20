#include "lsm/memtable.h"

#include "lsm/skiplist.h"

namespace lsm {

int InternalKeyComparator::operator()(const InternalKey& /*a*/,
                                      const InternalKey& /*b*/) const noexcept {
  // TODO(M1): Compare (user_key ASC, seq_no DESC, op_type).
  return 0;
}

int InternalKeyComparator::operator()(const char* /*encoded_a*/,
                                      const char* /*encoded_b*/) const noexcept {
  // TODO(M1): Decode and compare encoded Arena entries.
  return 0;
}

struct MemTable::Impl {};

MemTable::MemTable() : impl_(std::make_unique<Impl>()) {}

MemTable::~MemTable() = default;

Status MemTable::Add(uint64_t /*seq_no*/,
                     OpType /*op_type*/,
                     std::string_view /*user_key*/,
                     std::string_view /*value*/) {
  // TODO(M1): Encode entry in Arena and publish via SkipList.
  return Status::InvalidArgument("MemTable::Add not implemented");
}

Status MemTable::Get(std::string_view /*user_key*/,
                     uint64_t /*snapshot_seq*/,
                     std::string* /*value*/) const {
  // TODO(M1): Implement MVCC snapshot lookup with tombstone handling.
  return Status::NotFound("MemTable::Get not implemented");
}

size_t MemTable::ApproximateMemoryUsage() const noexcept {
  // TODO(M1): Return underlying Arena memory usage.
  return 0;
}

}  // namespace lsm
