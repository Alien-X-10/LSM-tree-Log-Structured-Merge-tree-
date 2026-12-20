# Milestone 1 Specification (`docs/M1_SPEC.md`)

> Scope: Specification only. All components must follow `.agent/rules/lsm-engine.md` (C++20, CMake >= 3.20, GoogleTest, `-Wall -Wextra -Wpedantic -Werror`, ASan+UBSan, TSan, explicit little-endian coding, strict POSIX durability, explicit `Status` return type, plan approval before core engine implementation).

---

## Component 1: Encoding & Checksum (`coding.h`)

- **Little-Endian Integer Encoding / Decoding**
  - Explicit little-endian encode/decode routines for fixed-width unsigned integers (`uint32_t`, `uint64_t`, and any smaller fixed-width fields as needed).
  - No raw struct serialization (`reinterpret_cast`) or host-endian assumptions.
- **Pure C++20 CRC32C**
  - Castagnoli reflected polynomial: `0x82F63B78`.
  - Standard Castagnoli parameters (init `0xFFFFFFFF`, xorout `0xFFFFFFFF`, pure C++20 implementation with no hardware-only requirement).
  - Required test vector: `"123456789" -> 0xE3069283`.

---

## Component 2: Write-Ahead Log (`wal.h`)

- **Self-Framed Record Format (25-byte header + variable body)**

  ```text
  [crc32c:4 | payload_len:4 | op_type:1 | seq_no:8 | key_len:4 | val_len:4 | key | value]
  ```

  | Field         | Size (bytes) | Encoding      | Description                                   |
  |---------------|--------------|---------------|-----------------------------------------------|
  | `crc32c`      | 4            | Little-endian | CRC32C checksum over bytes `[4 .. end)` (`[payload_len .. value]`) |
  | `payload_len` | 4            | Little-endian | Length of `[op_type..value]` (`17 + key_len + val_len`) |
  | `op_type`     | 1            | uint8         | Operation type (e.g. put vs. tombstone/delete)|
  | `seq_no`      | 8            | Little-endian | Monotonic sequence number                     |
  | `key_len`     | 4            | Little-endian | Byte length of `key`                          |
  | `val_len`     | 4            | Little-endian | Byte length of `value`                        |
  | `key`         | `key_len`    | Raw bytes     | User key bytes                                |
  | `value`       | `val_len`    | Raw bytes     | Value bytes (empty for tombstones)            |

  **Confirmed convention:** `crc32c` is computed over `[payload_len | op_type | seq_no | key_len | val_len | key | value]` (bytes `[4 .. end)`), ensuring bit-flips in `payload_len` are detected directly alongside payload corruption.

- **Safety Cap**
  - Maximum record size cap: **64 MiB** (67,108,864 bytes).
  - Records exceeding the cap must not trigger unbounded allocations; reject with an explicit `Status` (`InvalidArgument` on append, `Corruption` or torn-tail handling on replay).

- **Sync Modes**
  - `kNone`: Write to OS page cache without forcing `fsync()` per append.
  - `kSync`: Flush and `fsync()` the WAL file descriptor on every append before returning `Status::Ok`.
  - `kGroupCommit`: Batch concurrent writers so a single `fsync()` covers multiple appended records before notifying waiting callers.

- **POSIX Durability & I/O Discipline**
  - Loop `write()` and `read()` to handle short transfers and `EINTR`.
  - Check and propagate every syscall return code via `Status::IOError` (never ignore return codes).
  - Perform `fsync(parent_dir_fd)` when creating a new WAL file (and follow `fsync(file_fd)` -> `rename()` -> `fsync(parent_dir_fd)` for durable file swaps).

- **Recovery & Corruption Semantics**
  - **Torn-tail truncation**: When replay encounters an incomplete or corrupt record at the trailing end (tail) of the file, truncate the file back to the last valid record offset using `ftruncate()` followed by `fsync()`, preserving all prior committed records.
  - **Mid-file corruption**: When replay detects corruption (CRC mismatch, invalid header/lengths, `key_len`/`val_len` inconsistency with `payload_len`, or record exceeding 64 MiB) that is not strictly a torn tail, return `Status::Corruption`.

---

## Component 3: In-Memory Storage (`arena.h`, `skiplist.h`, `memtable.h`)

- **Arena (`arena.h`)**
  - Bump-pointer allocator backed by **4 KB** (4,096-byte) chunks.
  - Supports aligned allocations for SkipList nodes and raw byte storage for encoded entries.
  - Releases all allocated chunks cleanly on destruction (no leaks under ASan).

- **SkipList (`skiplist.h`)**
  - Lock-free **multi-reader / single-writer** ordered SkipList.
  - Maximum tower height: **12**.
  - Atomic `next` pointers using explicit `std::memory_order_acquire` (loads/reads) and `std::memory_order_release` (stores/link publications) so concurrent readers observe fully initialized nodes without data races under TSan.

- **MemTable (`memtable.h`)**
  - Wraps `Arena` and `SkipList` to store versioned key-value mutations and tombstones.
  - Ordered by `InternalKey(user_key ASC, seq_no DESC, op_type)`:
    - `user_key` ascending (lexicographical byte comparison),
    - `seq_no` descending (newest version first for snapshot lookups),
    - `op_type` as tie-breaker.
  - Supports MVCC snapshot reads at a given sequence number, returning `NotFound` when the newest visible entry for `user_key` is a tombstone or when no entry with `seq_no <= snapshot_seq` exists.

---

## Verification Gates

All gates below must pass under **both**:
- AddressSanitizer + UndefinedBehaviorSanitizer (`-fsanitize=address,undefined`)
- ThreadSanitizer (`-fsanitize=thread`)

1. **CRC32C test vector**: Verify `"123456789"` produces `0xE3069283`.
2. **Exhaustive torn-tail WAL truncation**: Truncate the final WAL record at **every single byte offset** across the entire last record; verify recovery truncates (`ftruncate` + `fsync`) cleanly to the end of the preceding valid record and preserves all earlier records.
3. **Mid-file bit-flip corruption detection**: Flip bits inside a non-trailing WAL record (header and payload); verify replay returns `Status::Corruption`.
4. **MVCC / tombstone snapshot reads**: Verify reads across multiple sequence numbers, overwrites, and deletes/tombstones return the exact value (or `NotFound`) visible to each snapshot.
5. **Concurrency + crash replay test**: 8 writers / 8 readers exercising `kGroupCommit` concurrently alongside crash replay verification (no races under TSan, no leaks/UB under ASan+UBSan, all acknowledged durable records survive replay).
