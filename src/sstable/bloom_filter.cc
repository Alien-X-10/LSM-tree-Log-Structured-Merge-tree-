#include "lsm/bloom_filter.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "lsm/coding.h"

namespace lsm {
namespace {

constexpr uint8_t kMaxHashes = 30;
constexpr size_t kMinBitsetBits = 64;

uint64_t SplitMix64(uint64_t x) noexcept {
  x += 0x9E3779B97F4A7C15ULL;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
  return x ^ (x >> 31);
}

// Explicit little-endian MurmurHash64A + SplitMix64 finalizer (no UB/aliasing).
uint64_t HashUserKey64(std::string_view key) noexcept {
  constexpr uint64_t kSeed = 0xC6A4A7935BD1E995ULL;
  constexpr uint64_t kM = 0xC6A4A7935BD1E995ULL;
  constexpr int kR = 47;

  const size_t len = key.size();
  uint64_t h = kSeed ^ (static_cast<uint64_t>(len) * kM);
  if (len == 0) {
    return SplitMix64(h);
  }

  const size_t nblocks = len / 8;
  for (size_t i = 0; i < nblocks; ++i) {
    uint64_t k = DecodeFixed64(key.data() + i * 8);
    k *= kM;
    k ^= k >> kR;
    k *= kM;
    h ^= k;
    h *= kM;
  }

  const char* tail = key.data() + nblocks * 8;
  const size_t rem = len & 7u;
  uint64_t tail_val = 0;
  for (size_t i = 0; i < rem; ++i) {
    tail_val |= static_cast<uint64_t>(static_cast<uint8_t>(tail[i]))
                << (i * 8u);
  }
  if (rem > 0) {
    h ^= tail_val;
    h *= kM;
  }

  h ^= h >> kR;
  h *= kM;
  h ^= h >> kR;
  return SplitMix64(h);
}

uint8_t ComputeOptimalHashes(size_t bits_per_key) noexcept {
  if (bits_per_key == 0) {
    return 0;
  }
  constexpr double kLn2 = 0.6931471805599453;
  const long rounded = std::lround(static_cast<double>(bits_per_key) * kLn2);
  const long clamped =
      std::clamp<long>(rounded, 1L, static_cast<long>(kMaxHashes));
  return static_cast<uint8_t>(clamped);
}

void ProbePair(uint64_t hash, uint32_t* h1, uint32_t* h2) noexcept {
  *h1 = static_cast<uint32_t>(hash);
  *h2 = static_cast<uint32_t>(hash >> 32);
  if (*h2 == 0u) {
    *h2 = 0x9E3779B9u;
  }
}

}  // namespace

BloomFilterBuilder::BloomFilterBuilder(size_t bits_per_key)
    : bits_per_key_(bits_per_key) {}

void BloomFilterBuilder::AddUserKey(std::string_view user_key) {
  if (bits_per_key_ == 0) {
    return;
  }
  key_hashes_.push_back(HashUserKey64(user_key));
}

std::string BloomFilterBuilder::Finish() const {
  if (bits_per_key_ == 0) {
    return std::string(1, '\0');  // num_hashes = 0 (disabled)
  }

  const uint8_t num_hashes = ComputeOptimalHashes(bits_per_key_);
  uint64_t bits = static_cast<uint64_t>(key_hashes_.size()) *
                  static_cast<uint64_t>(bits_per_key_);
  if (bits < kMinBitsetBits) {
    bits = kMinBitsetBits;
  }
  const size_t bytes = static_cast<size_t>((bits + 7u) / 8u);
  const uint64_t total_bits = static_cast<uint64_t>(bytes) * 8u;

  std::string out;
  out.resize(1u + bytes, '\0');
  out[0] = static_cast<char>(num_hashes);
  char* const bitset = out.data() + 1;

  for (uint64_t hash : key_hashes_) {
    uint32_t h1 = 0;
    uint32_t h2 = 0;
    ProbePair(hash, &h1, &h2);
    for (uint8_t i = 0; i < num_hashes; ++i) {
      const uint64_t bit_pos =
          (static_cast<uint64_t>(h1) +
           static_cast<uint64_t>(i) * static_cast<uint64_t>(h2)) %
          total_bits;
      const size_t byte_idx = static_cast<size_t>(bit_pos / 8u);
      const uint8_t mask = static_cast<uint8_t>(1u << (bit_pos % 8u));
      bitset[byte_idx] =
          static_cast<char>(static_cast<uint8_t>(bitset[byte_idx]) | mask);
    }
  }
  return out;
}

void BloomFilterBuilder::Reset() {
  key_hashes_.clear();
}

Status BloomFilterReader::Open(std::string_view serialized,
                               BloomFilterReader* out) {
  if (out == nullptr) {
    return Status::InvalidArgument("BloomFilterReader::Open output is null");
  }
  if (serialized.empty()) {
    return Status::Corruption("Bloom filter block is empty");
  }

  const uint8_t num_hashes = static_cast<uint8_t>(serialized[0]);
  if (num_hashes == 0) {
    if (serialized.size() != 1u) {
      return Status::Corruption(
          "Disabled Bloom filter block has unexpected trailing bytes");
    }
    out->num_hashes_ = 0;
    out->bitset_.clear();
    return Status::Ok();
  }

  if (num_hashes > kMaxHashes) {
    return Status::Corruption("Bloom filter num_hashes exceeds maximum (30)");
  }
  if (serialized.size() < 2u) {
    return Status::Corruption("Bloom filter block missing bitset bytes");
  }

  out->num_hashes_ = num_hashes;
  out->bitset_.assign(serialized.begin() + 1, serialized.end());
  return Status::Ok();
}

bool BloomFilterReader::MayContain(std::string_view user_key) const noexcept {
  if (num_hashes_ == 0) {
    return true;
  }
  if (bitset_.empty()) {
    return false;
  }

  const uint64_t total_bits = static_cast<uint64_t>(bitset_.size()) * 8u;
  uint32_t h1 = 0;
  uint32_t h2 = 0;
  ProbePair(HashUserKey64(user_key), &h1, &h2);
  for (uint8_t i = 0; i < num_hashes_; ++i) {
    const uint64_t bit_pos =
        (static_cast<uint64_t>(h1) +
         static_cast<uint64_t>(i) * static_cast<uint64_t>(h2)) %
        total_bits;
    const size_t byte_idx = static_cast<size_t>(bit_pos / 8u);
    const uint8_t mask = static_cast<uint8_t>(1u << (bit_pos % 8u));
    if ((bitset_[byte_idx] & mask) == 0u) {
      return false;
    }
  }
  return true;
}

}  // namespace lsm
