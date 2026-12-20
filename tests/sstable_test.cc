#include <gtest/gtest.h>

#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "lsm/coding.h"
#include "lsm/internal_key.h"
#include "lsm/merging_iterator.h"
#include "lsm/sstable.h"

namespace lsm {
namespace {

std::string ZeroPadKey(size_t i) {
  std::ostringstream oss;
  oss << "key_" << std::setw(6) << std::setfill('0') << i;
  return oss.str();
}

std::string ReadWholeFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  EXPECT_TRUE(in.is_open());
  const std::streamsize size = in.tellg();
  EXPECT_GE(size, 0);
  std::string data(static_cast<size_t>(size), '\0');
  in.seekg(0, std::ios::beg);
  if (size > 0) {
    EXPECT_TRUE(in.read(data.data(), size).good());
  }
  return data;
}

void WriteWholeFile(const std::filesystem::path& path, const std::string& data) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  ASSERT_TRUE(out.is_open());
  if (!data.empty()) {
    ASSERT_TRUE(
        out.write(data.data(), static_cast<std::streamsize>(data.size()))
            .good());
  }
  ASSERT_TRUE(out.flush().good());
}

class SSTableTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/lsm_sst_test_XXXXXX";
    char* created = ::mkdtemp(tmpl);
    ASSERT_NE(created, nullptr);
    dir_ = created;
  }

  void TearDown() override {
    if (!dir_.empty()) {
      std::error_code ec;
      std::filesystem::remove_all(dir_, ec);
    }
  }

  std::filesystem::path SstPath(const std::string& name) const {
    return dir_ / name;
  }

  std::filesystem::path dir_;
};

TEST_F(SSTableTest, MultiBlockRoundTripMvccTombstonesAndIterator) {
  const auto path = SstPath("multi.sst");
  constexpr size_t kNumKeys = 400;

  std::unique_ptr<SSTableBuilder> builder;
  ASSERT_TRUE(SSTableBuilder::Open(path, 10, &builder).ok());

  for (size_t i = 0; i < kNumKeys; ++i) {
    const std::string ukey = ZeroPadKey(i);
    if (i % 10 == 0) {
      // Multiple MVCC versions + tombstone masking older value.
      ASSERT_TRUE(
          builder
              ->Add(EncodeInternalKey(ukey, 200, static_cast<uint8_t>(OpType::kDelete)),
                    "")
              .ok());
      ASSERT_TRUE(
          builder
              ->Add(EncodeInternalKey(ukey, 100, static_cast<uint8_t>(OpType::kPut)),
                    "old_val_" + std::to_string(i))
              .ok());
    } else if (i % 10 == 5) {
      ASSERT_TRUE(
          builder
              ->Add(EncodeInternalKey(ukey, 250, static_cast<uint8_t>(OpType::kPut)),
                    "new_val_" + std::to_string(i) + "_" + std::string(100, 'n'))
              .ok());
      ASSERT_TRUE(
          builder
              ->Add(EncodeInternalKey(ukey, 50, static_cast<uint8_t>(OpType::kPut)),
                    "old_val_" + std::to_string(i))
              .ok());
    } else {
      ASSERT_TRUE(
          builder
              ->Add(EncodeInternalKey(ukey, 150, static_cast<uint8_t>(OpType::kPut)),
                    "val_" + std::to_string(i) + "_" + std::string(80, 'v'))
              .ok());
    }
  }

  // Verify out-of-order rejection.
  EXPECT_TRUE(
      builder
          ->Add(EncodeInternalKey(ZeroPadKey(0), 1, static_cast<uint8_t>(OpType::kPut)),
                "bad")
          .IsInvalidArgument());

  ASSERT_TRUE(builder->Finish().ok());
  EXPECT_EQ(builder->min_user_key(), ZeroPadKey(0));
  EXPECT_EQ(builder->max_user_key(), ZeroPadKey(kNumKeys - 1));
  EXPECT_EQ(builder->max_seq_no(), 250u);
  EXPECT_FALSE(std::filesystem::exists(path.string() + ".tmp"));

  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());
  ASSERT_GT(reader->num_data_blocks(), 5u);

  std::string val;
  for (size_t i = 0; i < kNumKeys; ++i) {
    const std::string ukey = ZeroPadKey(i);
    if (i % 10 == 0) {
      EXPECT_TRUE(reader->Get(ukey, 300, &val).IsNotFound());
      ASSERT_TRUE(reader->Get(ukey, 150, &val).ok());
      EXPECT_EQ(val, "old_val_" + std::to_string(i));
    } else if (i % 10 == 5) {
      ASSERT_TRUE(reader->Get(ukey, 300, &val).ok());
      EXPECT_EQ(val,
                "new_val_" + std::to_string(i) + "_" + std::string(100, 'n'));
      ASSERT_TRUE(reader->Get(ukey, 100, &val).ok());
      EXPECT_EQ(val, "old_val_" + std::to_string(i));
      EXPECT_TRUE(reader->Get(ukey, 10, &val).IsNotFound());
    } else {
      ASSERT_TRUE(reader->Get(ukey, 300, &val).ok());
      EXPECT_EQ(val, "val_" + std::to_string(i) + "_" + std::string(80, 'v'));
    }
  }

  // Full scan via InternalIterator.
  auto it = reader->NewIterator();
  size_t count = 0;
  std::string prev_key;
  for (it->SeekToFirst(); it->Valid(); it->Next()) {
    if (count > 0) {
      EXPECT_LT(CompareEncodedInternalKey(prev_key, it->key()), 0);
    }
    prev_key.assign(it->key().data(), it->key().size());
    ++count;
  }
  EXPECT_TRUE(it->status().ok());
  EXPECT_EQ(count, builder->entry_count());

  // Seek into middle of SSTable.
  const std::string target = MakeLookupInternalKey(ZeroPadKey(205), 300);
  it->Seek(target);
  ASSERT_TRUE(it->Valid());
  InternalKey found;
  ASSERT_TRUE(it->DecodeKey(&found));
  EXPECT_EQ(found.user_key, ZeroPadKey(205));
  EXPECT_EQ(found.seq_no, 250u);
}

TEST_F(SSTableTest, NegativeLookupBloomAblation) {
  constexpr size_t kNumKeys = 5000;
  constexpr size_t kQueries = 5000;

  auto build_sst = [&](const std::filesystem::path& path, size_t bpk) {
    std::unique_ptr<SSTableBuilder> builder;
    ASSERT_TRUE(SSTableBuilder::Open(path, bpk, &builder).ok());
    for (size_t i = 0; i < kNumKeys; ++i) {
      const std::string ukey = ZeroPadKey(i * 2);  // even keys present
      ASSERT_TRUE(
          builder
              ->Add(EncodeInternalKey(ukey, 1, static_cast<uint8_t>(OpType::kPut)),
                    "payload_" + std::string(64, 'p'))
              .ok());
    }
    ASSERT_TRUE(builder->Finish().ok());
  };

  const auto with_bloom_path = SstPath("with_bloom.sst");
  const auto no_bloom_path = SstPath("no_bloom.sst");
  build_sst(with_bloom_path, 10);
  build_sst(no_bloom_path, 0);

  std::unique_ptr<SSTableReader> with_bloom;
  std::unique_ptr<SSTableReader> no_bloom;
  ASSERT_TRUE(SSTableReader::Open(with_bloom_path, &with_bloom).ok());
  ASSERT_TRUE(SSTableReader::Open(no_bloom_path, &no_bloom).ok());
  EXPECT_TRUE(with_bloom->bloom_enabled());
  EXPECT_FALSE(no_bloom->bloom_enabled());

  std::string val;
  for (size_t i = 0; i < kQueries; ++i) {
    const std::string missing_key = ZeroPadKey(i * 2 + 1);  // odd keys absent
    EXPECT_TRUE(with_bloom->Get(missing_key, 10, &val).IsNotFound());
    EXPECT_TRUE(no_bloom->Get(missing_key, 10, &val).IsNotFound());
  }

  const uint64_t bloom_reads = with_bloom->data_block_reads();
  const uint64_t nobloom_reads = no_bloom->data_block_reads();
  const double reduction =
      100.0 * (1.0 - static_cast<double>(bloom_reads) /
                         static_cast<double>(nobloom_reads));
  std::cout << "[METRIC] SSTable negative lookups (" << kQueries
            << " queries): bloom_10bpk_reads=" << bloom_reads
            << ", bloom_0bpk_reads=" << nobloom_reads
            << ", bloom_negatives=" << with_bloom->bloom_negatives()
            << ", reduction=" << reduction << "%\n";

  EXPECT_EQ(with_bloom->bloom_checks(), kQueries);
  EXPECT_EQ(no_bloom->bloom_checks(), kQueries);
  EXPECT_GT(reduction, 98.0);
}

TEST_F(SSTableTest, BitFlipCorruptionInAllSections) {
  const auto path = SstPath("corrupt_src.sst");
  {
    std::unique_ptr<SSTableBuilder> builder;
    ASSERT_TRUE(SSTableBuilder::Open(path, 10, &builder).ok());
    for (size_t i = 0; i < 200; ++i) {
      ASSERT_TRUE(
          builder
              ->Add(EncodeInternalKey(ZeroPadKey(i), 1, static_cast<uint8_t>(OpType::kPut)),
                    std::string(64, static_cast<char>('a' + (i % 26))))
              .ok());
    }
    ASSERT_TRUE(builder->Finish().ok());
  }

  const std::string original = ReadWholeFile(path);
  ASSERT_GT(original.size(), kSSTableFooterSize + 32);
  const size_t footer_start = original.size() - kSSTableFooterSize;
  const uint64_t filter_offset = DecodeFixed64(original.data() + footer_start);
  const uint64_t index_offset =
      DecodeFixed64(original.data() + footer_start + 16);

  // 1. Corrupt Footer.
  {
    std::string bad = original;
    bad[footer_start + 5] =
        static_cast<char>(static_cast<uint8_t>(bad[footer_start + 5]) ^ 0x01u);
    const auto p = SstPath("bad_footer.sst");
    WriteWholeFile(p, bad);
    std::unique_ptr<SSTableReader> r;
    EXPECT_TRUE(SSTableReader::Open(p, &r).IsCorruption());
  }

  // 2. Corrupt Index Block.
  {
    std::string bad = original;
    bad[static_cast<size_t>(index_offset) + 2] = static_cast<char>(
        static_cast<uint8_t>(bad[static_cast<size_t>(index_offset) + 2]) ^ 0x02u);
    const auto p = SstPath("bad_index.sst");
    WriteWholeFile(p, bad);
    std::unique_ptr<SSTableReader> r;
    EXPECT_TRUE(SSTableReader::Open(p, &r).IsCorruption());
  }

  // 3. Corrupt Bloom Filter Block.
  {
    std::string bad = original;
    bad[static_cast<size_t>(filter_offset) + 1] = static_cast<char>(
        static_cast<uint8_t>(bad[static_cast<size_t>(filter_offset) + 1]) ^ 0x04u);
    const auto p = SstPath("bad_filter.sst");
    WriteWholeFile(p, bad);
    std::unique_ptr<SSTableReader> r;
    EXPECT_TRUE(SSTableReader::Open(p, &r).IsCorruption());
  }

  // 4. Corrupt Data Block (detected on Get and on Iterator scan).
  {
    std::string bad = original;
    bad[10] = static_cast<char>(static_cast<uint8_t>(bad[10]) ^ 0x08u);
    const auto p = SstPath("bad_data.sst");
    WriteWholeFile(p, bad);
    std::unique_ptr<SSTableReader> r;
    ASSERT_TRUE(SSTableReader::Open(p, &r).ok());
    std::string val;
    EXPECT_TRUE(r->Get(ZeroPadKey(0), 10, &val).IsCorruption());
    auto it = r->NewIterator();
    it->SeekToFirst();
    EXPECT_FALSE(it->Valid());
    EXPECT_TRUE(it->status().IsCorruption());
  }
}

TEST_F(SSTableTest, ConcurrentEightThreadPreadAndIteratorStress) {
  const auto path = SstPath("concurrent.sst");
  constexpr size_t kNumKeys = 2000;
  {
    std::unique_ptr<SSTableBuilder> builder;
    ASSERT_TRUE(SSTableBuilder::Open(path, 10, &builder).ok());
    for (size_t i = 0; i < kNumKeys; ++i) {
      ASSERT_TRUE(
          builder
              ->Add(EncodeInternalKey(ZeroPadKey(i), 10, static_cast<uint8_t>(OpType::kPut)),
                    "val_" + std::to_string(i) + "_" + std::string(48, 'c'))
              .ok());
    }
    ASSERT_TRUE(builder->Finish().ok());
  }

  std::unique_ptr<SSTableReader> reader;
  ASSERT_TRUE(SSTableReader::Open(path, &reader).ok());

  constexpr size_t kThreads = 8;
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (size_t t = 0; t < kThreads; ++t) {
    threads.emplace_back([&, t]() {
      std::string val;
      for (size_t round = 0; round < 3; ++round) {
        for (size_t i = 0; i < kNumKeys; i += 5) {
          const size_t idx = (i + t * 3 + round) % kNumKeys;
          ASSERT_TRUE(reader->Get(ZeroPadKey(idx), 20, &val).ok());
          EXPECT_EQ(val, "val_" + std::to_string(idx) + "_" + std::string(48, 'c'));
        }
        auto it = reader->NewIterator();
        size_t start = (t * 173 + round * 41) % kNumKeys;
        it->Seek(MakeLookupInternalKey(ZeroPadKey(start), 20));
        size_t scanned = 0;
        while (it->Valid() && scanned < 200) {
          InternalKey k;
          ASSERT_TRUE(it->DecodeKey(&k));
          EXPECT_EQ(k.user_key, ZeroPadKey(start + scanned));
          it->Next();
          ++scanned;
        }
        EXPECT_TRUE(it->status().ok());
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
}

TEST_F(SSTableTest, MergingIteratorAndDBIteratorMvccCollapse) {
  auto write_sst = [&](const std::string& name,
                       const std::vector<std::tuple<std::string, uint64_t, OpType, std::string>>& items) {
    const auto p = SstPath(name);
    std::unique_ptr<SSTableBuilder> b;
    EXPECT_TRUE(SSTableBuilder::Open(p, 10, &b).ok());
    for (const auto& [k, seq, op, v] : items) {
      EXPECT_TRUE(b->Add(EncodeInternalKey(k, seq, static_cast<uint8_t>(op)), v).ok());
    }
    EXPECT_TRUE(b->Finish().ok());
    std::unique_ptr<SSTableReader> r;
    EXPECT_TRUE(SSTableReader::Open(p, &r).ok());
    return r;
  };

  auto s1 = write_sst("s1.sst", {
                                    {"a", 1, OpType::kPut, "a1"},
                                    {"b", 2, OpType::kPut, "b2"},
                                    {"c", 3, OpType::kPut, "c3"},
                                });
  auto s2 = write_sst("s2.sst", {
                                    {"a", 5, OpType::kPut, "a5"},
                                    {"b", 6, OpType::kDelete, ""},
                                    {"d", 7, OpType::kPut, "d7"},
                                });

  auto make_db_iter = [&](uint64_t read_seq) {
    std::vector<std::unique_ptr<InternalIterator>> children;
    children.push_back(s2->NewIterator());
    children.push_back(s1->NewIterator());
    return std::make_unique<DBIterator>(NewMergingIterator(std::move(children)),
                                        read_seq);
  };

  // Snapshot 10: a=a5, b masked by tombstone, c=c3, d=d7.
  auto it10 = make_db_iter(10);
  std::vector<std::pair<std::string, std::string>> got10;
  for (it10->SeekToFirst(); it10->Valid(); it10->Next()) {
    got10.emplace_back(std::string(it10->key()), std::string(it10->value()));
  }
  EXPECT_TRUE(it10->status().ok());
  const std::vector<std::pair<std::string, std::string>> exp10 = {
      {"a", "a5"}, {"c", "c3"}, {"d", "d7"}};
  EXPECT_EQ(got10, exp10);

  // Seek past deleted "b" lands directly on "c".
  it10->Seek("b");
  ASSERT_TRUE(it10->Valid());
  EXPECT_EQ(it10->key(), "c");
  EXPECT_EQ(it10->value(), "c3");

  // Snapshot 3: a=a1, b=b2, c=c3 (d invisible).
  auto it3 = make_db_iter(3);
  std::vector<std::pair<std::string, std::string>> got3;
  for (it3->SeekToFirst(); it3->Valid(); it3->Next()) {
    got3.emplace_back(std::string(it3->key()), std::string(it3->value()));
  }
  EXPECT_TRUE(it3->status().ok());
  const std::vector<std::pair<std::string, std::string>> exp3 = {
      {"a", "a1"}, {"b", "b2"}, {"c", "c3"}};
  EXPECT_EQ(got3, exp3);
}

}  // namespace
}  // namespace lsm
