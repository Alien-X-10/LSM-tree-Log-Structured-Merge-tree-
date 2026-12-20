# Milestone 2 Specification (`docs/M2_SPEC.md`)

> Scope: On-disk SSTables, custom Bloom filters, checksummed 4 KB blocks, atomic MemTable flushing, multi-SSTable MVCC point reads and range scans, and a 100k-op differential verification gate.
> All code must follow `.agent/rules/lsm-engine.md` (C++20, `-Wall -Wextra -Wpedantic -Werror`, ASan+UBSan, TSan, explicit little-endian encoding with no `reinterpret_cast` disk I/O, strict POSIX durability, explicit `Status` returns).

---

## Component 1: Canonical `InternalKey` & Iterator Interfaces

- **Encoded `InternalKey` (`include/lsm/internal_key.h`, `src/storage/internal_key.cc`)**
  - Binary/NUL-safe encoding with no delimiters:
    ```text
    [user_key bytes | packed_tag:8 (LE)]
    ```
  - `packed_tag = (seq_no << 8) | static_cast<uint8_t>(op_type)` where `seq_no` uses the upper 56 bits (`<= (1ULL << 56) - 1`) and `op_type` uses the low byte (`kPut = 1`, `kDelete = 2`, lookup sentinel `kLookupOpType = 0xFF`).
  - Canonical ordering `CompareInternalKey(a, b)`:
    1. `user_key` ascending (unsigned byte lexicographical comparison via `std::string_view::compare`),
    2. `seq_no` descending (newest version first),
    3. `op_type` descending (deterministic tie-breaker; ensures `(user_key, snapshot_seq, 0xFF)` sorts strictly before any real entry at `snapshot_seq`).
  - Shared identically by `MemTable`, `SSTableBuilder`, `SSTableReader`, and `MergingIterator`.

- **Iterator Interfaces (`include/lsm/iterator.h`)**
  - `InternalIterator`: operates on canonical encoded `InternalKey` byte slices (`Valid()`, `SeekToFirst()`, `Seek(target_internal_key)`, `Next()`, `key()`, `value()`, `status()`).
  - `Iterator` (user-facing): exposes deduplicated, MVCC-filtered live user keys (`Valid()`, `SeekToFirst()`, `Seek(user_key)`, `Next()`, `key()`, `value()`, `status()`).

---

## Component 2: Custom Bloom Filter (`bloom_filter.h` / `bloom_filter.cc`)

- Kirsch-Mitzenmacher double hashing with deterministic 64-bit mixing (MurmurHash3 finalizer / SplitMix64) split into two 32-bit hashes `h1`, `h2` (`h_i = h1 + i * h2`).
- **Critical invariant:** Hash **user keys only** (never `seq_no` or `op_type`) so point reads can filter without knowing stored sequence numbers.
- Default `bits_per_key = 10`, optimal `k = clamp(round(bits_per_key * ln(2)), 1, 30)`.
- `bits_per_key == 0` disables filtering (`MayContain()` always returns `true`) for ablation benchmarks.
- Serialized format: `[num_hashes:1 | bitset_bytes...]`.

---

## Component 3: Checksummed 4 KB Data & Index Blocks (`block.h` / `block.cc`)

- Target block size: `4096` bytes (`kDefaultBlockSize`).
- Block body layout (all integers explicit little-endian):
  ```text
  [entry_0] [entry_1] ... [entry_{N-1}]
  [entry_offset_0:4 | ... | entry_offset_{N-1}:4 | num_entries:4]
  ```
  where each entry is `[key_len:4 | val_len:4 | key_bytes | val_bytes]`.
- Stored on disk immediately followed by a 4-byte little-endian `crc32c` trailer covering the entire block body.
- `BlockReader` verifies `crc32c` and structural bounds (offset monotonicity, lengths within block body) before serving O(log N) binary-search `Seek()` and sequential `Next()`.

---

## Component 4: SSTable Format & Concurrency (`sstable.h` / `sstable.cc`)

- On-disk layout (all integers explicit little-endian):
  ```text
  [Data Block 0 + crc32c:4] ... [Data Block M-1 + crc32c:4]
  [Bloom Filter Block + crc32c:4]
  [Index Block + crc32c:4]   (last InternalKey -> 16-byte BlockHandle [offset:8 | size:8])
  [Fixed 48-byte Footer]
  ```
- **48-byte Footer:**
  ```text
  [filter_offset:8 | filter_size:8 | index_offset:8 | index_size:8 | magic:8 | footer_crc32c:4 | reserved:4]
  ```
  - `magic = 0x4C534D5452454531ULL` (`"LSMTREE1"`).
  - `footer_crc32c` covers bytes `[0 .. 40)`.
- **Atomic durable creation (`SSTableBuilder`):**
  - Enforces strictly increasing `InternalKey` order.
  - Tracks `min_user_key`, `max_user_key`, `max_seq_no`, and `entry_count`.
  - Writes to `<path>.tmp`, executes `WriteAll` → `fsync(tmp_fd)` → `close(tmp_fd)` → `rename(<path>.tmp, <path>)` → `fsync(parent_dir)`.
- **Thread-safe reading (`SSTableReader`):**
  - Opens `O_RDONLY | O_CLOEXEC`, validates file size `>= 48`, Footer magic & CRC32C, and loads/verifies Index Block and Bloom Filter Block in memory.
  - Uses POSIX `::pread()` in an `EINTR`/short-read loop for all Data Block reads so multiple reader threads share one `SSTableReader` concurrently with zero data races under TSan.
  - Atomic counters (`bloom_checks`, `bloom_negatives`, `data_block_reads`).
  - `Get(user_key, read_seq)`: checks Bloom filter on `user_key` first (skipping disk I/O if negative), binary-searches Index Block, `pread`s target Data Block (verifying CRC32C), and resolves `kPut` / `kDelete` / `NotFound`.
  - `NewIterator()`: lazy two-level `InternalIterator` over Index Block + `pread` Data Blocks.

---

## Component 5: Merging Iterator & DB Integration

- **`MergingIterator` (`src/storage/merging_iterator.cc`):** Min-heap over arbitrary `InternalIterator` sources ordered by canonical `InternalKey` (reusable in M3 compaction).
- **`DBIterator`:** Wraps `MergingIterator`, filters entries to `seq_no <= read_seq`, collapses duplicate `user_key` versions to the newest visible entry, and skips `kDelete` tombstones.
- **`DB` flushing & recovery (`src/db.cc`):**
  - `Options`: `memtable_size_bytes = 4 * 1024 * 1024`, `bloom_bits_per_key = 10`.
  - Auto-flush when active `MemTable::ApproximateMemoryUsage() >= options.memtable_size_bytes`, plus explicit `DB::Flush()`.
  - Flush protocol: allocate next file ID, write `<id>.sst` atomically, publish new `SSTableReader` snapshot (`std::shared_ptr`), create new `<next_id>.wal` + `fsync(db_dir)`, swap fresh active `MemTable`, unlink old WAL + `fsync(db_dir)`.
  - `DB::Open`: remove orphan `*.sst.tmp` (+ `fsync(db_dir)` if any removed), open all `*.sst` newest-ID-first, replay all `*.wal` oldest-ID-first into active `MemTable`, restore `next_seq_no` and `next_file_id` above all recovered state.
  - `DB::Get`: probe active `MemTable`, then SSTables newest-to-oldest, stopping immediately on the first visible match for `user_key`.
  - `DB::NewIterator(options)`: snapshot `latest_seq` (or `options.snapshot_seq`), `shared_ptr` to active `MemTable`, and `shared_ptr` to current immutable SSTable list so concurrent flushes never invalidate active iterators.

---

## Verification Gates (ASan+UBSan and TSan)

1. **Bloom filter gate:** 100k inserted keys at 10 bits/key → 0 false negatives, empirical false positive rate `< 2.0%` on 100k disjoint negative keys; disabled filter (`bits_per_key = 0`) always returns `true`.
2. **Block gate:** round-trip build/read, O(log N) `Seek()` (exact, between, before-first, after-last, binary `\0` keys), single-bit-flip `Status::Corruption`.
3. **SSTable gate:** multi-block round-trip, negative-lookup Bloom ablation (`> 98%` `data_block_reads` reduction at 10 bits/key vs 0), bit-flip `Status::Corruption` in Data/Filter/Index/Footer, 8-thread concurrent `pread` + iterator TSan stress test.
4. **100k-op differential gate:** `memtable_size_bytes = 64 KiB` forcing dozens of flushes, 100k randomized `Put`/`Delete`/`Get`/range `Scan` ops with periodic `Flush()` and Close/Reopen verified against `std::map<std::string, std::string>`.
5. **Multi-SSTable MVCC/tombstone & concurrent flush gate:** tombstones mask older SSTables across `Get` and `NewIterator`, historical snapshots remain intact, and concurrent readers/scanners race cleanly with active flushes under TSan.
