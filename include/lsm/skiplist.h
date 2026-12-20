#pragma once

#include <atomic>
#include <cstddef>

namespace lsm {

class Arena;

/// Lock-free single-writer, multi-reader ordered SkipList.
///
/// Synchronization contract (to be implemented with explicit atomics):
/// - Writers synchronize externally so at most one thread calls `Insert()` at a time.
/// - Nodes are allocated from `arena` and remain immutable (except `next` links)
///   once published with `std::memory_order_release`.
/// - Concurrent readers traverse `next` links with `std::memory_order_acquire`.
/// - Maximum tower height is fixed at `kMaxHeight` (12).
template <typename Key, class Comparator>
class SkipList {
 private:
  struct Node;

 public:
  /// Maximum number of levels in a SkipList node tower.
  static constexpr int kMaxHeight = 12;

  /// Creates an empty SkipList ordering keys with `cmp` and allocating nodes from `arena`.
  /// `arena` must outlive the SkipList.
  explicit SkipList(Comparator cmp, Arena* arena);

  SkipList(const SkipList&) = delete;
  SkipList& operator=(const SkipList&) = delete;
  SkipList(SkipList&&) = delete;
  SkipList& operator=(SkipList&&) = delete;
  ~SkipList() = default;

  /// Inserts `key` into the SkipList.
  /// Precondition: caller guarantees external single-writer exclusion.
  void Insert(const Key& key);

  /// Returns true if an entry comparing equal to `key` exists in the SkipList.
  /// Safe to call concurrently with a single writer performing `Insert()`.
  [[nodiscard]] bool Contains(const Key& key) const;

  /// Forward/backward cursor over elements in a SkipList.
  /// Thread-safe for concurrent reading alongside a single writer.
  class Iterator {
   public:
    /// Initializes an iterator positioned at an invalid state over `list`.
    explicit Iterator(const SkipList* list);

    /// Returns true iff the iterator currently points to a valid entry.
    [[nodiscard]] bool Valid() const;

    /// Returns the key at the current position.
    /// Precondition: `Valid()` is true.
    [[nodiscard]] const Key& key() const;

    /// Advances the iterator to the next entry.
    /// Precondition: `Valid()` is true.
    void Next();

    /// Moves the iterator to the previous entry.
    /// Precondition: `Valid()` is true.
    void Prev();

    /// Positions the iterator at the first entry >= `target`.
    void Seek(const Key& target);

    /// Positions the iterator at the first entry in the list.
    void SeekToFirst();

    /// Positions the iterator at the last entry in the list.
    void SeekToLast();

   private:
    const SkipList* list_{nullptr};
    Node* node_{nullptr};
  };

 private:
  Comparator const compare_;
  Arena* const arena_;
  Node* head_{nullptr};
  std::atomic<int> max_height_{1};
};

}  // namespace lsm
