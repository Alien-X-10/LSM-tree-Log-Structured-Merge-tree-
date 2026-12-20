#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "lsm/block.h"
#include "lsm/bloom_filter.h"
#include "lsm/coding.h"
#include "lsm/internal_key.h"

namespace lsm {
namespace {

TEST(BloomFilterTest, HundredThousandKeysZeroFalseNegativesLowFpr) {
  constexpr size_t kNumKeys = 100000;
  BloomFilterBuilder builder(10);

  for (size_t i = 0; i < kNumKeys; ++i) {
    builder.AddUserKey("present_key_" + std::to_string(i));
  }
  const std::string encoded = builder.Finish();

  BloomFilterReader reader;
  ASSERT_TRUE(BloomFilterReader::Open(encoded, &reader).ok());
  EXPECT_TRUE(reader.enabled());
  EXPECT_EQ(reader.num_hashes(), 7u);

  // Zero false negatives.
  for (size_t i = 0; i < kNumKeys; ++i) {
    ASSERT_TRUE(reader.MayContain("present_key_" + std::to_string(i)))
        << "false negative at i=" << i;
  }

  // Empirical false positive rate over 100,000 disjoint negative keys.
  size_t false_positives = 0;
  for (size_t i = 0; i < kNumKeys; ++i) {
    if (reader.MayContain("absent_key_" + std::to_string(i))) {
      ++false_positives;
    }
  }
  const double fpr =
      static_cast<double>(false_positives) / static_cast<double>(kNumKeys);
  std::cout << "[METRIC] BloomFilter(10 bpk, 100k keys): bitset_bytes="
            << reader.bitset_bytes() << ", k=" << static_cast<int>(reader.num_hashes())
            << ", false_positives=" << false_positives << "/" << kNumKeys
            << " (" << (fpr * 100.0) << "%)\n";
  EXPECT_LT(fpr, 0.02);
}

TEST(BloomFilterTest, DisabledEmptyBinaryAndCorruption) {
  // Disabled filter (bits_per_key == 0).
  BloomFilterBuilder disabled_builder(0);
  EXPECT_FALSE(disabled_builder.enabled());
  disabled_builder.AddUserKey("a");
  const std::string disabled_encoded = disabled_builder.Finish();
  BloomFilterReader disabled_reader;
  ASSERT_TRUE(BloomFilterReader::Open(disabled_encoded, &disabled_reader).ok());
  EXPECT_FALSE(disabled_reader.enabled());
  EXPECT_TRUE(disabled_reader.MayContain("anything"));
  EXPECT_TRUE(disabled_reader.MayContain(""));

  // Empty and binary keys containing NUL and high bytes.
  BloomFilterBuilder bin_builder(10);
  std::string nul_key("k\0a", 3);
  nul_key.push_back(static_cast<char>(0xFFu));
  bin_builder.AddUserKey("");
  bin_builder.AddUserKey(nul_key);
  const std::string bin_encoded = bin_builder.Finish();
  BloomFilterReader bin_reader;
  ASSERT_TRUE(BloomFilterReader::Open(bin_encoded, &bin_reader).ok());
  EXPECT_TRUE(bin_reader.MayContain(""));
  EXPECT_TRUE(bin_reader.MayContain(nul_key));

  // Empty filter (0 keys added, enabled).
  BloomFilterBuilder empty_builder(10);
  BloomFilterReader empty_reader;
  ASSERT_TRUE(
      BloomFilterReader::Open(empty_builder.Finish(), &empty_reader).ok());
  EXPECT_FALSE(empty_reader.MayContain("missing"));

  // Corrupt filter metadata rejected.
  BloomFilterReader bad;
  EXPECT_TRUE(BloomFilterReader::Open("", &bad).IsCorruption());
  EXPECT_TRUE(BloomFilterReader::Open(std::string("\0x", 2), &bad).IsCorruption());
  EXPECT_TRUE(BloomFilterReader::Open(std::string("\x1F\x01", 2), &bad).IsCorruption());
  EXPECT_TRUE(BloomFilterReader::Open(std::string("\x07", 1), &bad).IsCorruption());
}

TEST(BlockTest, BytewiseRoundTripSeekAndBinaryKeys) {
  std::string bin_a("k\0a", 3);
  std::string bin_b("k\0b", 3);
  std::string bin_c("k\0", 2);
  bin_c.push_back(static_cast<char>(0xFFu));

  const std::vector<std::pair<std::string, std::string>> entries = {
      {"apple", "1"},
      {"banana", "2"},
      {"cherry", ""},
      {bin_a, "nul_a"},
      {bin_b, "nul_b"},
      {bin_c, "nul_ff"},
      {"zebra", "last"},
  };

  BlockBuilder builder;
  EXPECT_TRUE(builder.Empty());
  for (const auto& [k, v] : entries) {
    builder.Add(k, v);
  }
  EXPECT_FALSE(builder.Empty());
  const std::string_view body = builder.Finish();
  EXPECT_EQ(builder.CurrentSizeEstimate(), body.size());
  const std::string with_crc = AppendBlockChecksum(body);

  std::unique_ptr<BlockReader> reader;
  ASSERT_TRUE(BlockReader::Open(with_crc, &reader).ok());
  ASSERT_EQ(reader->num_entries(), entries.size());

  auto it = reader->NewIterator(BlockKeyOrder::kBytewise);
  std::vector<std::pair<std::string, std::string>> actual;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    actual.emplace_back(std::string(it->key()), std::string(it->value()));
  }
  EXPECT_TRUE(it->status().ok());
  EXPECT_EQ(actual, entries);

  // Exact match
  it->Seek("cherry");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "cherry");
  EXPECT_TRUE(it->value().empty());

  // Between keys
  it->Seek("apricot");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "banana");

  // Before first
  it->Seek("aardvark");
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), "apple");

  // After last
  it->Seek("zzz");
  EXPECT_FALSE(it->Valid());

  // Binary NUL seek
  it->Seek(bin_b);
  ASSERT_TRUE(it->Valid());
  EXPECT_EQ(it->key(), bin_b);
  EXPECT_EQ(it->value(), "nul_b");
}

TEST(BlockTest, InternalKeyOrderingAndSingleBitFlipCorruption) {
  BlockBuilder builder;
  const std::vector<std::pair<std::string, std::string>> entries = {
      {EncodeInternalKey("k", 10, static_cast<uint8_t>(OpType::kPut)), "v10"},
      {EncodeInternalKey("k", 5, static_cast<uint8_t>(OpType::kDelete)), ""},
      {EncodeInternalKey("k", 2, static_cast<uint8_t>(OpType::kPut)), "v2"},
      {EncodeInternalKey("m", 7, static_cast<uint8_t>(OpType::kPut)), "vm"},
  };
  for (const auto& [k, v] : entries) {
    builder.Add(k, v);
  }
  const std::string with_crc = AppendBlockChecksum(builder.Finish());

  std::unique_ptr<BlockReader> reader;
  ASSERT_TRUE(BlockReader::Open(with_crc, &reader).ok());
  auto it = reader->NewIterator(BlockKeyOrder::kInternalKey);

  it->Seek(MakeLookupInternalKey("k", 6));
  ASSERT_TRUE(it->Valid());
  InternalKey found;
  ASSERT_TRUE(it->DecodeKey(&found));
  EXPECT_EQ(found.user_key, "k");
  EXPECT_EQ(found.seq_no, 5u);
  EXPECT_EQ(found.op_type, OpType::kDelete);

  // Flip every single byte in the encoded block (body + trailing CRC).
  for (size_t i = 0; i < with_crc.size(); ++i) {
    std::string corrupted = with_crc;
    corrupted[i] =
        static_cast<char>(static_cast<uint8_t>(corrupted[i]) ^ 0x01u);
    std::unique_ptr<BlockReader> bad;
    EXPECT_TRUE(BlockReader::Open(corrupted, &bad).IsCorruption())
        << "byte=" << i;
  }

  // Empty valid block round-trip.
  BlockBuilder empty_builder;
  const std::string empty_with_crc = AppendBlockChecksum(empty_builder.Finish());
  std::unique_ptr<BlockReader> empty_reader;
  ASSERT_TRUE(BlockReader::Open(empty_with_crc, &empty_reader).ok());
  EXPECT_EQ(empty_reader->num_entries(), 0u);
  auto empty_it = empty_reader->NewIterator(BlockKeyOrder::kBytewise);
  empty_it->SeekToFirst();
  EXPECT_FALSE(empty_it->Valid());

  // Forged structural bounds (even with valid CRC32C) must return Corruption.
  std::string forged_body;
  PutFixed32(&forged_body, 1u);  // offset != 0
  PutFixed32(&forged_body, 1u);  // num_entries = 1
  std::unique_ptr<BlockReader> bad_struct;
  EXPECT_TRUE(BlockReader::Open(AppendBlockChecksum(forged_body), &bad_struct)
                  .IsCorruption());
}

}  // namespace
}  // namespace lsm
