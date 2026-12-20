#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/iterator.h"
#include "lsm/status.h"

namespace lsm {

/// Creates a min-heap merging iterator over `children`, yielding all entries in
/// ascending canonical `InternalKey` order (`user_key ASC, seq_no DESC, op_type DESC`).
/// Reusable by both user-facing DB scans and M3 compaction.
[[nodiscard]] std::unique_ptr<InternalIterator> NewMergingIterator(
    std::vector<std::unique_ptr<InternalIterator>> children);

/// User-facing MVCC-filtering iterator wrapping a `MergingIterator`.
///
/// Filters entries to `seq_no <= read_seq`, collapses multiple versions of each
/// `user_key` to the newest visible entry, and hides `kDelete` tombstones.
/// Optionally holds a type-erased lifetime pin keeping underlying MemTable and
/// SSTableReader instances alive for the iterator's lifetime.
class DBIterator final : public Iterator {
 public:
  DBIterator(std::unique_ptr<InternalIterator> internal_iter,
             uint64_t read_seq,
             std::shared_ptr<const void> lifetime_pin = nullptr);

  bool Valid() const override;
  void SeekToFirst() override;
  void Seek(std::string_view user_key) override;
  void Next() override;
  std::string_view key() const override;
  std::string_view value() const override;
  Status status() const override;

 private:
  void FindNextUserEntry();

  std::shared_ptr<const void> lifetime_pin_;
  std::unique_ptr<InternalIterator> internal_iter_;
  uint64_t read_seq_{0};
  bool valid_{false};
  bool skipping_current_user_{false};
  std::string saved_user_key_;
  std::string saved_value_;
  Status status_;
};

}  // namespace lsm
