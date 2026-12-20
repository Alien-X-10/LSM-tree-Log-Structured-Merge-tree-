#pragma once

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <new>
#include <type_traits>

#include "lsm/arena.h"

namespace lsm {

/// Lock-free single-writer, multi-reader ordered SkipList.
///
/// Synchronization contract:
/// - Writers synchronize externally so at most one thread calls `Insert()` at a time.
/// - Nodes are allocated from `arena` with proper alignment and individual C++20
///   placement-new construction of every `std::atomic<Node*>` link slot.
/// - `max_height_` and `next[level]` pointers are published bottom-up with
///   `std::memory_order_release` and traversed with `std::memory_order_acquire`.
/// - Maximum tower height is fixed at `kMaxHeight` (12), branching factor 4 (p = 1/4).
template <typename Key, class Comparator>
class SkipList {
  static_assert(std::is_trivially_destructible_v<Key>,
                "SkipList keys must be trivially destructible (Arena-owned)");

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

  /// Inserts `key` into the SkipList (no-op if an equivalent key is already present).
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
  static constexpr uint32_t kBranching = 4;

  struct Node {
    static_assert(std::is_trivially_destructible_v<std::atomic<Node*>>);

    Node(const Key& k, int h) : key(k), height(h) {}

    Key const key;
    int const height;

    static constexpr size_t NextArrayOffset() noexcept {
      constexpr size_t kSlotAlign = alignof(std::atomic<Node*>);
      constexpr size_t kBaseSize = sizeof(Node);
      return (kBaseSize + kSlotAlign - 1) & ~(kSlotAlign - 1);
    }

    static constexpr size_t AllocationSize(int h) noexcept {
      return NextArrayOffset() +
             static_cast<size_t>(h) * sizeof(std::atomic<Node*>);
    }

    std::atomic<Node*>* NextSlot(int n) noexcept {
      assert(n >= 0 && n < height);
      auto* base = reinterpret_cast<unsigned char*>(this) + NextArrayOffset() +
                   static_cast<size_t>(n) * sizeof(std::atomic<Node*>);
      return std::launder(reinterpret_cast<std::atomic<Node*>*>(base));
    }

    const std::atomic<Node*>* NextSlot(int n) const noexcept {
      assert(n >= 0 && n < height);
      const auto* base =
          reinterpret_cast<const unsigned char*>(this) + NextArrayOffset() +
          static_cast<size_t>(n) * sizeof(std::atomic<Node*>);
      return std::launder(reinterpret_cast<const std::atomic<Node*>*>(base));
    }

    Node* Next(int n) const noexcept {
      return NextSlot(n)->load(std::memory_order_acquire);
    }

    void SetNext(int n, Node* x) noexcept {
      NextSlot(n)->store(x, std::memory_order_release);
    }

    Node* NoBarrierNext(int n) const noexcept {
      return NextSlot(n)->load(std::memory_order_relaxed);
    }

    void NoBarrierSetNext(int n, Node* x) noexcept {
      NextSlot(n)->store(x, std::memory_order_relaxed);
    }
  };

  Node* NewNode(const Key& key, int height);
  int GetMaxHeight() const noexcept;
  uint32_t NextRandom() noexcept;
  int RandomHeight() noexcept;
  bool Equal(const Key& a, const Key& b) const;
  bool KeyIsAfterNode(const Key& key, Node* n) const;
  Node* FindGreaterOrEqual(const Key& key, Node** prev) const;
  Node* FindLessThan(const Key& key) const;
  Node* FindLast() const;

  Comparator const compare_;
  Arena* const arena_;
  Node* const head_;
  std::atomic<int> max_height_{1};
  uint32_t rng_state_{0x5EEDB05Du};
};

template <typename Key, class Comparator>
SkipList<Key, Comparator>::SkipList(Comparator cmp, Arena* arena)
    : compare_(cmp),
      arena_(arena),
      head_(NewNode(Key{}, kMaxHeight)),
      max_height_(1) {}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node* SkipList<Key, Comparator>::NewNode(
    const Key& key,
    int height) {
  static_assert(alignof(Node) <= alignof(std::max_align_t));
  static_assert(alignof(std::atomic<Node*>) <= alignof(std::max_align_t));

  assert(height >= 1 && height <= kMaxHeight);
  char* const mem = arena_->AllocateAligned(Node::AllocationSize(height));
  Node* const node = ::new (static_cast<void*>(mem)) Node(key, height);
  unsigned char* const next_base =
      reinterpret_cast<unsigned char*>(mem) + Node::NextArrayOffset();
  for (int i = 0; i < height; ++i) {
    void* slot = next_base + static_cast<size_t>(i) * sizeof(std::atomic<Node*>);
    ::new (slot) std::atomic<Node*>(nullptr);
  }
  return node;
}

template <typename Key, class Comparator>
int SkipList<Key, Comparator>::GetMaxHeight() const noexcept {
  return max_height_.load(std::memory_order_acquire);
}

template <typename Key, class Comparator>
uint32_t SkipList<Key, Comparator>::NextRandom() noexcept {
  static constexpr uint32_t kM = 2147483647u;  // 2^31 - 1
  static constexpr uint64_t kA = 16807u;
  const uint64_t product = static_cast<uint64_t>(rng_state_) * kA;
  rng_state_ = static_cast<uint32_t>((product >> 31) + (product & kM));
  if (rng_state_ > kM) {
    rng_state_ -= kM;
  }
  return rng_state_;
}

template <typename Key, class Comparator>
int SkipList<Key, Comparator>::RandomHeight() noexcept {
  int height = 1;
  while (height < kMaxHeight && (NextRandom() % kBranching) == 0u) {
    ++height;
  }
  assert(height >= 1 && height <= kMaxHeight);
  return height;
}

template <typename Key, class Comparator>
bool SkipList<Key, Comparator>::Equal(const Key& a, const Key& b) const {
  return compare_(a, b) == 0;
}

template <typename Key, class Comparator>
bool SkipList<Key, Comparator>::KeyIsAfterNode(const Key& key, Node* n) const {
  return (n != nullptr) && (compare_(n->key, key) < 0);
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node*
SkipList<Key, Comparator>::FindGreaterOrEqual(const Key& key,
                                              Node** prev) const {
  Node* x = head_;
  int level = GetMaxHeight() - 1;
  while (true) {
    Node* next = x->Next(level);
    if (KeyIsAfterNode(key, next)) {
      x = next;
    } else {
      if (prev != nullptr) {
        prev[level] = x;
      }
      if (level == 0) {
        return next;
      }
      --level;
    }
  }
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node*
SkipList<Key, Comparator>::FindLessThan(const Key& key) const {
  Node* x = head_;
  int level = GetMaxHeight() - 1;
  while (true) {
    assert(x == head_ || compare_(x->key, key) < 0);
    Node* next = x->Next(level);
    if (next == nullptr || compare_(next->key, key) >= 0) {
      if (level == 0) {
        return x;
      }
      --level;
    } else {
      x = next;
    }
  }
}

template <typename Key, class Comparator>
typename SkipList<Key, Comparator>::Node* SkipList<Key, Comparator>::FindLast()
    const {
  Node* x = head_;
  int level = GetMaxHeight() - 1;
  while (true) {
    Node* next = x->Next(level);
    if (next == nullptr) {
      if (level == 0) {
        return x;
      }
      --level;
    } else {
      x = next;
    }
  }
}

template <typename Key, class Comparator>
void SkipList<Key, Comparator>::Insert(const Key& key) {
  Node* prev[kMaxHeight]{};
  Node* existing = FindGreaterOrEqual(key, prev);
  if (existing != nullptr && Equal(key, existing->key)) {
    return;
  }

  const int height = RandomHeight();
  const int current_max = GetMaxHeight();
  if (height > current_max) {
    for (int i = current_max; i < height; ++i) {
      prev[i] = head_;
    }
    // Safe to publish before linking: head_->next[current_max..height-1]
    // are already initialized to nullptr in the constructor.
    max_height_.store(height, std::memory_order_release);
  }

  Node* x = NewNode(key, height);
  // Publish bottom-up so any reader observing `x` at level `i` sees all
  // fields and links at levels `0..i` completely initialized.
  for (int i = 0; i < height; ++i) {
    x->NoBarrierSetNext(i, prev[i]->NoBarrierNext(i));
    prev[i]->SetNext(i, x);
  }
}

template <typename Key, class Comparator>
bool SkipList<Key, Comparator>::Contains(const Key& key) const {
  Node* x = FindGreaterOrEqual(key, nullptr);
  return (x != nullptr) && Equal(key, x->key);
}

template <typename Key, class Comparator>
SkipList<Key, Comparator>::Iterator::Iterator(const SkipList* list)
    : list_(list), node_(nullptr) {}

template <typename Key, class Comparator>
bool SkipList<Key, Comparator>::Iterator::Valid() const {
  return node_ != nullptr;
}

template <typename Key, class Comparator>
const Key& SkipList<Key, Comparator>::Iterator::key() const {
  assert(Valid());
  return node_->key;
}

template <typename Key, class Comparator>
void SkipList<Key, Comparator>::Iterator::Next() {
  assert(Valid());
  node_ = node_->Next(0);
}

template <typename Key, class Comparator>
void SkipList<Key, Comparator>::Iterator::Prev() {
  assert(Valid());
  node_ = list_->FindLessThan(node_->key);
  if (node_ == list_->head_) {
    node_ = nullptr;
  }
}

template <typename Key, class Comparator>
void SkipList<Key, Comparator>::Iterator::Seek(const Key& target) {
  node_ = list_->FindGreaterOrEqual(target, nullptr);
}

template <typename Key, class Comparator>
void SkipList<Key, Comparator>::Iterator::SeekToFirst() {
  node_ = list_->head_->Next(0);
}

template <typename Key, class Comparator>
void SkipList<Key, Comparator>::Iterator::SeekToLast() {
  node_ = list_->FindLast();
  if (node_ == list_->head_) {
    node_ = nullptr;
  }
}

}  // namespace lsm
