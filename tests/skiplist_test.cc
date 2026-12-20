#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "lsm/arena.h"
#include "lsm/memtable.h"
#include "lsm/skiplist.h"

namespace lsm {
namespace {

struct IntComparator {
  int operator()(int a, int b) const noexcept {
    if (a < b) {
      return -1;
    }
    if (a > b) {
      return 1;
    }
    return 0;
  }
};

TEST(ArenaTest, AlignmentLargeAllocationsAndMemoryUsage) {
  Arena arena;
  EXPECT_EQ(arena.MemoryUsage(), 0u);

  // Mix unaligned byte allocations with aligned allocations.
  char* p1 = arena.Allocate(1);
  ASSERT_NE(p1, nullptr);
  const size_t usage_after_first = arena.MemoryUsage();
  EXPECT_GE(usage_after_first, Arena::kBlockSize);

  char* a1 = arena.AllocateAligned(24);
  ASSERT_NE(a1, nullptr);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(a1) % alignof(std::max_align_t), 0u);

  char* p2 = arena.Allocate(3);
  ASSERT_NE(p2, nullptr);
  char* a2 = arena.AllocateAligned(40);
  ASSERT_NE(a2, nullptr);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(a2) % alignof(std::max_align_t), 0u);

  // Fill enough of the first 4 KB block so < 2048 bytes remain, then request
  // 2048 bytes (> 1 KB): it must get a dedicated block while preserving the
  // remaining tail of the first block for subsequent small requests.
  char* filler = arena.Allocate(2500);
  ASSERT_NE(filler, nullptr);
  const size_t usage_before_big = arena.MemoryUsage();
  EXPECT_EQ(usage_before_big, usage_after_first);

  char* big = arena.Allocate(2048);
  ASSERT_NE(big, nullptr);
  const size_t usage_after_big = arena.MemoryUsage();
  EXPECT_GE(usage_after_big, usage_before_big + 2048u);

  // A small allocation must still fit in the preserved tail of the first 4 KB block.
  char* p3 = arena.Allocate(64);
  ASSERT_NE(p3, nullptr);
  EXPECT_EQ(arena.MemoryUsage(), usage_after_big);

  // Large aligned allocation.
  char* big_aligned = arena.AllocateAligned(4096);
  ASSERT_NE(big_aligned, nullptr);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(big_aligned) % alignof(std::max_align_t),
            0u);
  EXPECT_GE(arena.MemoryUsage(), usage_after_big + 4096u);

  // Zero-byte requests return non-null usable memory.
  EXPECT_NE(arena.Allocate(0), nullptr);
  EXPECT_NE(arena.AllocateAligned(0), nullptr);
}

TEST(SkipListTest, OrderingContainsAndIteratorSeekNextPrev) {
  Arena arena;
  IntComparator cmp;
  SkipList<int, IntComparator> list(cmp, &arena);

  SkipList<int, IntComparator>::Iterator empty_iter(&list);
  EXPECT_FALSE(empty_iter.Valid());
  empty_iter.SeekToFirst();
  EXPECT_FALSE(empty_iter.Valid());
  empty_iter.SeekToLast();
  EXPECT_FALSE(empty_iter.Valid());
  empty_iter.Seek(10);
  EXPECT_FALSE(empty_iter.Valid());

  const std::vector<int> inputs = {42, 7, 19, 3, 99, 19, 0, -5, 12, 88, 7};
  for (int v : inputs) {
    list.Insert(v);
  }

  const std::vector<int> expected = {-5, 0, 3, 7, 12, 19, 42, 88, 99};
  for (int v : expected) {
    EXPECT_TRUE(list.Contains(v)) << "missing " << v;
  }
  EXPECT_FALSE(list.Contains(-100));
  EXPECT_FALSE(list.Contains(8));
  EXPECT_FALSE(list.Contains(100));

  SkipList<int, IntComparator>::Iterator it(&list);
  std::vector<int> forward;
  for (it.SeekToFirst(); it.Valid(); it.Next()) {
    forward.push_back(it.key());
  }
  EXPECT_EQ(forward, expected);

  std::vector<int> backward;
  for (it.SeekToLast(); it.Valid(); it.Prev()) {
    backward.push_back(it.key());
  }
  std::vector<int> expected_rev(expected.rbegin(), expected.rend());
  EXPECT_EQ(backward, expected_rev);

  it.Seek(12);
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), 12);

  it.Seek(13);
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), 19);

  it.Seek(-100);
  ASSERT_TRUE(it.Valid());
  EXPECT_EQ(it.key(), -5);

  it.Seek(1000);
  EXPECT_FALSE(it.Valid());
}

TEST(SkipListTest, ConcurrentSingleWriterAndEightReaders) {
  constexpr int kTotalKeys = 5000;
  constexpr int kReaders = 8;

  Arena arena;
  IntComparator cmp;
  SkipList<int, IntComparator> list(cmp, &arena);

  std::atomic<bool> writer_done{false};
  std::atomic<int> max_inserted{-1};

  std::thread writer([&]() {
    // Insert interleaved pattern so readers hit head, middle, and tail links.
    for (int i = 0; i < kTotalKeys; ++i) {
      const int key = (i * 73) % kTotalKeys;
      list.Insert(key);
      max_inserted.store(i, std::memory_order_release);
    }
    writer_done.store(true, std::memory_order_release);
  });

  std::vector<std::thread> readers;
  readers.reserve(kReaders);
  for (int r = 0; r < kReaders; ++r) {
    readers.emplace_back([&, r]() {
      SkipList<int, IntComparator>::Iterator it(&list);
      int probes = 0;
      while (!writer_done.load(std::memory_order_acquire) || probes < 10) {
        const int target = (probes * 31 + r * 97) % kTotalKeys;
        it.Seek(target);
        if (it.Valid()) {
          int prev = it.key();
          EXPECT_GE(prev, target);
          // Verify local sorted order while concurrent inserts occur.
          for (int step = 0; step < 5; ++step) {
            it.Next();
            if (!it.Valid()) {
              break;
            }
            EXPECT_GT(it.key(), prev);
            prev = it.key();
          }
        }
        (void)list.Contains(target);
        ++probes;
      }

      // Final full scan after writer finishes must contain all keys sorted.
      int count = 0;
      int expected = 0;
      for (it.SeekToFirst(); it.Valid(); it.Next()) {
        EXPECT_EQ(it.key(), expected);
        ++expected;
        ++count;
      }
      EXPECT_EQ(count, kTotalKeys);
    });
  }

  writer.join();
  for (auto& th : readers) {
    th.join();
  }
  EXPECT_EQ(max_inserted.load(std::memory_order_acquire), kTotalKeys - 1);
}

TEST(MemTableTest, MvccSnapshotsTombstonesAndBinaryKeys) {
  MemTable table;
  // Constructing the SkipList sentinel head node allocates the initial 4 KB block.
  EXPECT_GE(table.ApproximateMemoryUsage(), Arena::kBlockSize);

  std::string value;
  EXPECT_TRUE(table.Get("k", 100, &value).IsNotFound());

  // Put(k, v1) -> Put(k, v2) -> Delete(k) -> Put(k, v3)
  ASSERT_TRUE(table.Add(1, OpType::kPut, "k", "v1").ok());
  ASSERT_TRUE(table.Add(3, OpType::kPut, "k", "v2").ok());
  ASSERT_TRUE(table.Add(5, OpType::kDelete, "k", "").ok());
  ASSERT_TRUE(table.Add(8, OpType::kPut, "k", "v3").ok());
  EXPECT_GT(table.ApproximateMemoryUsage(), 0u);

  EXPECT_TRUE(table.Get("k", 0, &value).IsNotFound());
  ASSERT_TRUE(table.Get("k", 1, &value).ok());
  EXPECT_EQ(value, "v1");
  ASSERT_TRUE(table.Get("k", 2, &value).ok());
  EXPECT_EQ(value, "v1");
  ASSERT_TRUE(table.Get("k", 3, &value).ok());
  EXPECT_EQ(value, "v2");
  ASSERT_TRUE(table.Get("k", 4, &value).ok());
  EXPECT_EQ(value, "v2");
  EXPECT_TRUE(table.Get("k", 5, &value).IsNotFound());
  EXPECT_TRUE(table.Get("k", 7, &value).IsNotFound());
  ASSERT_TRUE(table.Get("k", 8, &value).ok());
  EXPECT_EQ(value, "v3");
  ASSERT_TRUE(table.Get("k", 99, &value).ok());
  EXPECT_EQ(value, "v3");

  // Binary keys containing embedded NUL bytes and high-bit bytes (0x80..0xFF).
  std::string key_a("prefix\0a", 8);
  std::string key_b("prefix\0b", 8);
  std::string key_hi("prefix\0", 7);
  key_hi.push_back(static_cast<char>(0xFFu));
  std::string bin_val("val\0data", 8);
  bin_val.push_back(static_cast<char>(0x80u));

  ASSERT_TRUE(table.Add(10, OpType::kPut, key_a, "va").ok());
  ASSERT_TRUE(table.Add(11, OpType::kPut, key_b, bin_val).ok());
  ASSERT_TRUE(table.Add(12, OpType::kPut, key_hi, "vhi").ok());
  ASSERT_TRUE(table.Add(13, OpType::kPut, "empty", "").ok());

  ASSERT_TRUE(table.Get(key_a, 20, &value).ok());
  EXPECT_EQ(value, "va");
  ASSERT_TRUE(table.Get(key_b, 20, &value).ok());
  EXPECT_EQ(value, bin_val);
  ASSERT_TRUE(table.Get(key_hi, 20, &value).ok());
  EXPECT_EQ(value, "vhi");
  ASSERT_TRUE(table.Get("empty", 20, &value).ok());
  EXPECT_TRUE(value.empty());
  EXPECT_TRUE(table.Get(std::string("prefix", 6), 20, &value).IsNotFound());

  // Invalid mutations rejected explicitly.
  EXPECT_TRUE(table.Add(20, OpType::kDelete, "k", "non_empty").IsInvalidArgument());
  EXPECT_TRUE(table.Add(21, static_cast<OpType>(99), "k", "x").IsInvalidArgument());
  EXPECT_TRUE(table.Get("k", 20, nullptr).IsInvalidArgument());
}

}  // namespace
}  // namespace lsm
