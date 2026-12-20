#include "lsm/coding.h"

#include <array>

namespace lsm {
namespace {

constexpr uint32_t kCrc32cPoly = 0x82F63B78u;
constexpr uint32_t kCrc32cInit = 0xFFFFFFFFu;
constexpr uint32_t kCrc32cXorOut = 0xFFFFFFFFu;

constexpr std::array<uint32_t, 256> MakeCrc32cTable() noexcept {
  std::array<uint32_t, 256> table{};
  for (uint32_t i = 0; i < 256u; ++i) {
    uint32_t crc = i;
    for (int bit = 0; bit < 8; ++bit) {
      if ((crc & 1u) != 0u) {
        crc = (crc >> 1) ^ kCrc32cPoly;
      } else {
        crc >>= 1;
      }
    }
    table[i] = crc;
  }
  return table;
}

inline constexpr std::array<uint32_t, 256> kCrc32cTable = MakeCrc32cTable();

static_assert(kCrc32cTable[0] == 0u);
static_assert(kCrc32cTable[0x80] == kCrc32cPoly);

}  // namespace

void EncodeFixed32(char* dst, uint32_t value) noexcept {
  dst[0] = static_cast<char>(static_cast<uint8_t>(value & 0xFFu));
  dst[1] = static_cast<char>(static_cast<uint8_t>((value >> 8) & 0xFFu));
  dst[2] = static_cast<char>(static_cast<uint8_t>((value >> 16) & 0xFFu));
  dst[3] = static_cast<char>(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

void EncodeFixed64(char* dst, uint64_t value) noexcept {
  dst[0] = static_cast<char>(static_cast<uint8_t>(value & 0xFFu));
  dst[1] = static_cast<char>(static_cast<uint8_t>((value >> 8) & 0xFFu));
  dst[2] = static_cast<char>(static_cast<uint8_t>((value >> 16) & 0xFFu));
  dst[3] = static_cast<char>(static_cast<uint8_t>((value >> 24) & 0xFFu));
  dst[4] = static_cast<char>(static_cast<uint8_t>((value >> 32) & 0xFFu));
  dst[5] = static_cast<char>(static_cast<uint8_t>((value >> 40) & 0xFFu));
  dst[6] = static_cast<char>(static_cast<uint8_t>((value >> 48) & 0xFFu));
  dst[7] = static_cast<char>(static_cast<uint8_t>((value >> 56) & 0xFFu));
}

void PutFixed32(std::string* dst, uint32_t value) {
  char buf[4];
  EncodeFixed32(buf, value);
  dst->append(buf, sizeof(buf));
}

void PutFixed64(std::string* dst, uint64_t value) {
  char buf[8];
  EncodeFixed64(buf, value);
  dst->append(buf, sizeof(buf));
}

uint32_t DecodeFixed32(const char* ptr) noexcept {
  return (static_cast<uint32_t>(static_cast<uint8_t>(ptr[0]))) |
         (static_cast<uint32_t>(static_cast<uint8_t>(ptr[1])) << 8) |
         (static_cast<uint32_t>(static_cast<uint8_t>(ptr[2])) << 16) |
         (static_cast<uint32_t>(static_cast<uint8_t>(ptr[3])) << 24);
}

uint64_t DecodeFixed64(const char* ptr) noexcept {
  return (static_cast<uint64_t>(static_cast<uint8_t>(ptr[0]))) |
         (static_cast<uint64_t>(static_cast<uint8_t>(ptr[1])) << 8) |
         (static_cast<uint64_t>(static_cast<uint8_t>(ptr[2])) << 16) |
         (static_cast<uint64_t>(static_cast<uint8_t>(ptr[3])) << 24) |
         (static_cast<uint64_t>(static_cast<uint8_t>(ptr[4])) << 32) |
         (static_cast<uint64_t>(static_cast<uint8_t>(ptr[5])) << 40) |
         (static_cast<uint64_t>(static_cast<uint8_t>(ptr[6])) << 48) |
         (static_cast<uint64_t>(static_cast<uint8_t>(ptr[7])) << 56);
}

uint32_t Crc32cExtend(uint32_t init_crc,
                      const char* data,
                      size_t length) noexcept {
  uint32_t crc = init_crc ^ kCrc32cInit;
  for (size_t i = 0; i < length; ++i) {
    const uint8_t byte = static_cast<uint8_t>(data[i]);
    crc = kCrc32cTable[(crc ^ byte) & 0xFFu] ^ (crc >> 8);
  }
  return crc ^ kCrc32cXorOut;
}

uint32_t Crc32c(const char* data, size_t length) noexcept {
  return Crc32cExtend(0u, data, length);
}

uint32_t Crc32c(std::string_view data) noexcept {
  return Crc32cExtend(0u, data.data(), data.size());
}

}  // namespace lsm
