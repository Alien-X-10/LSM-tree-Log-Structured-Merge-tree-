# LSM-Tree Storage Engine — Engineering Rules

- C++20 (`-std=c++20`), CMake >= 3.20, GoogleTest, compiled with `-Wall -Wextra -Wpedantic -Werror`.
- Every milestone must pass under both AddressSanitizer+UBSan (`-fsanitize=address,undefined`) and ThreadSanitizer (`-fsanitize=thread`).
- No raw struct serialization (`reinterpret_cast`) to/from disk; encode/decode all integers explicitly in little-endian.
- Strict POSIX durability: loop `write()`/`read()` for short I/O and `EINTR`; durable file creation/swaps must do `fsync(file_fd)` -> `rename()` -> `fsync(parent_dir_fd)`; never ignore syscall return codes.
- Use an explicit `Status` return type (`Ok`, `NotFound`, `Corruption`, `IOError`, `InvalidArgument`); no exceptions for control flow.
- Do not auto-implement core engine files (`src/wal/`, `src/memtable/`, `src/storage/`) without presenting a brief plan first and getting approval. Never weaken a failing test.
