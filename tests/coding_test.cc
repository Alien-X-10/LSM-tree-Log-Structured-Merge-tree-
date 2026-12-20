#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "lsm/coding.h"

namespace lsm {
namespace {

// Independent bit-by-bit Castagnoli reference for cross-checking buffers.
uint32_t ReferenceCrc32c(std::string_view data) {
  constexpr uint32_t kPoly = 0x82F63B78u;
  uint32_t crc = 0xFFFFFFFFu;
  for (char ch : data) {
    crc ^= static_cast<uint8_t>(ch);
    for (int bit = 0; bit < 8; ++bit) {
      if ((crc & 1u) != 0u) {
        crc = (crc >> 1) ^ kPoly;
      } else {
        crc >>= 1;
      }
    }
  }
  return crc ^ 0xFFFFFFFFu;
}

TEST(CodingTest, Fixed32LittleEndianByteOrder) {
  constexpr uint32_t kValue = 0x01020304u;
  const std::array<uint8_t, 4> expected = {0x04, 0x03, 0x02, 0x01};

  std::array<char, 4> buf{};
  EncodeFixed32(buf.data(), kValue);
  for (size_t i = 0; i < buf.size(); ++i) {
    EXPECT_EQ(static_cast<uint8_t>(buf[i]), expected[i]);
  }
  EXPECT_EQ(DecodeFixed32(buf.data()), kValue);

  std::string encoded = "pre";
  PutFixed32(&encoded, kValue);
  ASSERT_EQ(encoded.size(), 7u);
  EXPECT_EQ(encoded.substr(0, 3), "pre");
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(static_cast<uint8_t>(encoded[3 + i]), expected[i]);
  }
  EXPECT_EQ(DecodeFixed32(encoded.data() + 3), kValue);
}

TEST(CodingTest, Fixed64LittleEndianByteOrder) {
  constexpr uint64_t kValue = 0x0102030405060708ULL;
  const std::array<uint8_t, 8> expected = {0x08, 0x07, 0x06, 0x05,
                                           0x04, 0x03, 0x02, 0x01};

  std::array<char, 8> buf{};
  EncodeFixed64(buf.data(), kValue);
  for (size_t i = 0; i < buf.size(); ++i) {
    EXPECT_EQ(static_cast<uint8_t>(buf[i]), expected[i]);
  }
  EXPECT_EQ(DecodeFixed64(buf.data()), kValue);

  std::string encoded = "hdr";
  PutFixed64(&encoded, kValue);
  ASSERT_EQ(encoded.size(), 11u);
  EXPECT_EQ(encoded.substr(0, 3), "hdr");
  for (size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(static_cast<uint8_t>(encoded[3 + i]), expected[i]);
  }
  EXPECT_EQ(DecodeFixed64(encoded.data() + 3), kValue);
}

TEST(CodingTest, Fixed32RoundTripEdgeAndPrngValues) {
  std::vector<uint32_t> values = {
      0u,
      1u,
      0x7Fu,
      0x80u,
      0xFFu,
      0x0000FFFFu,
      0x00FF00FFu,
      0x7FFFFFFFu,
      0x80000000u,
      0xDEADBEEFu,
      std::numeric_limits<uint32_t>::max(),
  };

  std::mt19937 rng(0xC0DEC0DEu);
  for (int i = 0; i < 1000; ++i) {
    values.push_back(rng());
  }

  for (uint32_t value : values) {
    std::array<char, 4> raw{};
    EncodeFixed32(raw.data(), value);
    EXPECT_EQ(DecodeFixed32(raw.data()), value);

    std::string str;
    PutFixed32(&str, value);
    ASSERT_EQ(str.size(), 4u);
    EXPECT_EQ(DecodeFixed32(str.data()), value);
  }
}

TEST(CodingTest, Fixed64RoundTripEdgeAndPrngValues) {
  std::vector<uint64_t> values = {
      0ULL,
      1ULL,
      0xFFULL,
      0x80ULL,
      0x00000000FFFFFFFFULL,
      0x0000000100000000ULL,
      0x7FFFFFFFFFFFFFFFULL,
      0x8000000000000000ULL,
      0x0123456789ABCDEFULL,
      std::numeric_limits<uint64_t>::max(),
  };

  std::mt19937_64 rng(0x5EED123456789ABCULL);
  for (int i = 0; i < 1000; ++i) {
    values.push_back(rng());
  }

  for (uint64_t value : values) {
    std::array<char, 8> raw{};
    EncodeFixed64(raw.data(), value);
    EXPECT_EQ(DecodeFixed64(raw.data()), value);

    std::string str;
    PutFixed64(&str, value);
    ASSERT_EQ(str.size(), 8u);
    EXPECT_EQ(DecodeFixed64(str.data()), value);
  }
}

TEST(Crc32cTest, StandardTestVectorAndIncrementalExtend) {
  constexpr std::string_view kInput = "123456789";
  constexpr uint32_t kExpected = 0xE3069283u;

  EXPECT_EQ(Crc32c(kInput), kExpected);
  EXPECT_EQ(Crc32c(kInput.data(), kInput.size()), kExpected);

  for (size_t split = 0; split <= kInput.size(); ++split) {
    const uint32_t first = Crc32c(kInput.substr(0, split));
    const uint32_t combined =
        Crc32cExtend(first, kInput.data() + split, kInput.size() - split);
    EXPECT_EQ(combined, kExpected) << "split=" << split;
  }
}

TEST(Crc32cTest, EmptyInput) {
  EXPECT_EQ(Crc32c(""), 0x00000000u);
  EXPECT_EQ(Crc32c(nullptr, 0u), 0x00000000u);
  EXPECT_EQ(Crc32cExtend(0u, nullptr, 0u), 0x00000000u);
}

TEST(Crc32cTest, SingleByteInputs) {
  for (uint32_t value = 0; value < 256u; ++value) {
    const char byte = static_cast<char>(static_cast<uint8_t>(value));
    const std::string_view view(&byte, 1);
    const uint32_t expected = ReferenceCrc32c(view);
    EXPECT_EQ(Crc32c(view), expected) << "byte=" << value;
    EXPECT_EQ(Crc32c(&byte, 1), expected) << "byte=" << value;
  }
}

TEST(Crc32cTest, AllZeroAndAllFfBuffers) {
  for (size_t len : {1u, 4u, 7u, 32u, 255u, 1024u}) {
    const std::string zeros(len, '\0');
    EXPECT_EQ(Crc32c(zeros), ReferenceCrc32c(zeros)) << "zeros len=" << len;

    const std::string ones(len, static_cast<char>(0xFFu));
    EXPECT_EQ(Crc32c(ones), ReferenceCrc32c(ones)) << "ones len=" << len;
  }

  const std::string zeros_32(32, '\0');
  const std::string ones_32(32, static_cast<char>(0xFFu));
  EXPECT_NE(Crc32c(zeros_32), Crc32c(ones_32));
  EXPECT_NE(Crc32c(std::string(32, '\0')), Crc32c(std::string(33, '\0')));
}

TEST(Crc32cTest, SingleBitFlipSensitivity) {
  std::string data = "The quick brown fox jumps over the lazy dog";
  data.push_back('\0');
  data.push_back(static_cast<char>(0x80u));
  data.push_back(static_cast<char>(0xFFu));

  const uint32_t baseline = Crc32c(data);
  for (size_t byte_idx = 0; byte_idx < data.size(); ++byte_idx) {
    for (int bit = 0; bit < 8; ++bit) {
      std::string mutated = data;
      mutated[byte_idx] = static_cast<char>(
          static_cast<uint8_t>(mutated[byte_idx]) ^ static_cast<uint8_t>(1u << bit));
      EXPECT_NE(Crc32c(mutated), baseline)
          << "byte_idx=" << byte_idx << " bit=" << bit;
    }
  }
}

}  // namespace
}  // namespace lsm
