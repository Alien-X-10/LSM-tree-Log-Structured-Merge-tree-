#include "lsm/arena.h"

namespace lsm {

Arena::Arena() = default;

Arena::~Arena() = default;

char* Arena::Allocate(size_t /*bytes*/) {
  // TODO(M1): Implement 4 KB bump-pointer allocation.
  return nullptr;
}

char* Arena::AllocateAligned(size_t /*bytes*/) {
  // TODO(M1): Implement aligned bump-pointer allocation.
  return nullptr;
}

size_t Arena::MemoryUsage() const noexcept {
  return memory_usage_.load(std::memory_order_relaxed);
}

char* Arena::AllocateFallback(size_t /*bytes*/) {
  // TODO(M1): Implement block fallback allocation.
  return nullptr;
}

char* Arena::AllocateNewBlock(size_t /*block_bytes*/) {
  // TODO(M1): Allocate and track a new Arena block.
  return nullptr;
}

}  // namespace lsm
