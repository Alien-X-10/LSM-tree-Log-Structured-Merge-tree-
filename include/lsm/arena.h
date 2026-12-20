#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <vector>

namespace lsm {

/// Bump-pointer allocator backed by 4 KB memory blocks.
///
/// Intended for single-writer MemTable and SkipList allocations. All allocated
/// blocks remain valid for the lifetime of the Arena and are released together
/// on destruction.
class Arena {
 public:
  /// Default allocation chunk size in bytes (4 KiB).
  static constexpr size_t kBlockSize = 4096;

  Arena();
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;
  Arena(Arena&&) = delete;
  Arena& operator=(Arena&&) = delete;
  ~Arena();

  /// Returns a pointer to a newly allocated block of `bytes` bytes.
  /// The returned memory is uninitialized and owned by this Arena.
  [[nodiscard]] char* Allocate(size_t bytes);

  /// Returns a pointer to `bytes` bytes aligned to at least `alignof(std::max_align_t)`
  /// (or pointer alignment) suitable for SkipList nodes and typed objects.
  [[nodiscard]] char* AllocateAligned(size_t bytes);

  /// Returns an estimate of the total heap memory currently owned by this Arena (bytes).
  [[nodiscard]] size_t MemoryUsage() const noexcept;

 private:
  [[nodiscard]] char* AllocateFallback(size_t bytes);
  [[nodiscard]] char* AllocateNewBlock(size_t block_bytes);

  char* alloc_ptr_{nullptr};
  size_t alloc_bytes_remaining_{0};
  std::vector<std::unique_ptr<char[]>> blocks_;
  std::atomic<size_t> memory_usage_{0};
};

}  // namespace lsm
