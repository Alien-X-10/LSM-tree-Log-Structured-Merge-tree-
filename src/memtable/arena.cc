#include "lsm/arena.h"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace lsm {
namespace {

constexpr size_t kAlign =
    (alignof(std::max_align_t) > sizeof(void*)) ? alignof(std::max_align_t)
                                                : sizeof(void*);
static_assert((kAlign & (kAlign - 1)) == 0, "kAlign must be a power of two");
static_assert(alignof(std::max_align_t) <= __STDCPP_DEFAULT_NEW_ALIGNMENT__,
              "default operator new must satisfy max_align_t alignment");

}  // namespace

Arena::Arena() = default;

Arena::~Arena() = default;

char* Arena::Allocate(size_t bytes) {
  if (bytes == 0) {
    bytes = 1;
  }
  if (bytes <= alloc_bytes_remaining_) {
    char* result = alloc_ptr_;
    alloc_ptr_ += bytes;
    alloc_bytes_remaining_ -= bytes;
    return result;
  }
  return AllocateFallback(bytes);
}

char* Arena::AllocateAligned(size_t bytes) {
  if (bytes == 0) {
    bytes = 1;
  }

  void* aligned = alloc_ptr_;
  size_t space = alloc_bytes_remaining_;
  char* result = nullptr;
  if (alloc_ptr_ != nullptr &&
      std::align(kAlign, bytes, aligned, space) != nullptr) {
    result = static_cast<char*>(aligned);
    alloc_ptr_ = result + bytes;
    alloc_bytes_remaining_ = space - bytes;
  } else {
    result = AllocateFallback(bytes);
  }

  assert((reinterpret_cast<uintptr_t>(result) & (kAlign - 1)) == 0);
  return result;
}

size_t Arena::MemoryUsage() const noexcept {
  return memory_usage_.load(std::memory_order_relaxed);
}

char* Arena::AllocateFallback(size_t bytes) {
  // Large allocations (> 1 KB) receive their own dedicated block so the
  // remaining tail of the current 4 KB block is preserved for small requests.
  if (bytes > kBlockSize / 4) {
    return AllocateNewBlock(bytes);
  }

  alloc_ptr_ = AllocateNewBlock(kBlockSize);
  alloc_bytes_remaining_ = kBlockSize;

  char* result = alloc_ptr_;
  alloc_ptr_ += bytes;
  alloc_bytes_remaining_ -= bytes;
  return result;
}

char* Arena::AllocateNewBlock(size_t block_bytes) {
  std::unique_ptr<char[]> block(new char[block_bytes]);
  char* result = block.get();
  blocks_.push_back(std::move(block));
  memory_usage_.fetch_add(block_bytes + sizeof(std::unique_ptr<char[]>),
                          std::memory_order_relaxed);
  return result;
}

}  // namespace lsm
