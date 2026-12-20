#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

#include "lsm/db.h"
#include "lsm/version_set.h"
#include "lsm_crash_protocol.h"

namespace {

using namespace lsm;
using namespace lsm::crash;

struct HarnessConfig {
  std::filesystem::path worker_path;
  std::filesystem::path db_dir;
  bool temp_db{false};
  bool keep_db{false};
  int cycles{100};
  std::string sync_mode{"sync"};
  uint64_t seed{0xC0FFEE1234567890ULL};
  int keys_per_shard{400};
};

struct KeyState {
  bool exists{false};
  std::string value;

  bool operator==(const KeyState& o) const noexcept {
    return exists == o.exists && (!exists || value == o.value);
  }
};

enum class KillStrategy {
  kMidWrite = 0,
  kMidFlush = 1,
  kMidCompaction = 2,
};

struct Oracle {
  std::map<std::string, KeyState> committed;
  std::unordered_map<std::string, KeyState> in_flight;
  uint64_t acked_puts{0};
  uint64_t acked_deletes{0};
  uint64_t latest_flush_count{0};
  uint64_t latest_compaction_count{0};
  bool protocol_error{false};
  std::string error_msg;

  void ApplyFrame(const Frame& f) {
    if (f.type == EventType::kPhase) {
      latest_flush_count = std::max(latest_flush_count, f.counter_a);
      latest_compaction_count = std::max(latest_compaction_count, f.counter_b);
      return;
    }

    KeyState state;
    if (f.op == WireOp::kPut) {
      state.exists = true;
      state.value = f.value;
    } else if (f.op == WireOp::kDelete) {
      state.exists = false;
    } else {
      protocol_error = true;
      error_msg = "invalid WireOp in INTENT/ACK frame";
      return;
    }

    if (f.type == EventType::kIntent) {
      if (in_flight.count(f.key) != 0) {
        protocol_error = true;
        error_msg = "overlapping INTENT for key=" + f.key;
        return;
      }
      committed.try_emplace(f.key, KeyState{});
      in_flight.emplace(f.key, std::move(state));
    } else if (f.type == EventType::kAck) {
      const auto it = in_flight.find(f.key);
      if (it == in_flight.end()) {
        protocol_error = true;
        error_msg = "ACK without prior INTENT for key=" + f.key;
        return;
      }
      if (!(it->second == state)) {
        protocol_error = true;
        error_msg = "ACK payload mismatch with INTENT for key=" + f.key;
        return;
      }
      if (state.exists) {
        ++acked_puts;
      } else {
        ++acked_deletes;
      }
      committed[f.key] = std::move(state);
      in_flight.erase(it);
    }
  }
};

struct Summary {
  int cycles_passed{0};
  int kill_mid_write{0};
  int kill_mid_flush{0};
  int kill_mid_compaction{0};
  uint64_t total_acked_puts_checked{0};
  uint64_t total_acked_deletes_checked{0};
  uint32_t max_level_reached{0};
  uint64_t lost_acks{0};
  uint64_t ghost_resurrections{0};
  uint64_t corrupted_values{0};
  uint64_t leftover_tmp_files{0};
  double elapsed_sec{0.0};
};

std::filesystem::path DetectDefaultWorkerPath(const char* argv0) {
  std::error_code ec;
  const std::filesystem::path self =
      std::filesystem::read_symlink("/proc/self/exe", ec);
  if (!ec && self.has_parent_path()) {
    return self.parent_path() / "lsm_crash_worker";
  }
  const std::filesystem::path p(argv0);
  return p.parent_path() / "lsm_crash_worker";
}

bool ParseArgs(int argc, char** argv, HarnessConfig* cfg) {
  cfg->worker_path = DetectDefaultWorkerPath(argv[0]);
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto next_arg = [&]() -> const char* {
      if (i + 1 >= argc) {
        return nullptr;
      }
      return argv[++i];
    };
    if (arg == "--worker") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->worker_path = v;
    } else if (arg == "--db-dir") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->db_dir = v;
    } else if (arg == "--cycles") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->cycles = std::atoi(v);
    } else if (arg == "--sync-mode") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->sync_mode = v;
    } else if (arg == "--seed") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->seed = std::strtoull(v, nullptr, 10);
    } else if (arg == "--keys-per-shard") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->keys_per_shard = std::atoi(v);
    } else if (arg == "--keep-db") {
      cfg->keep_db = true;
    } else {
      return false;
    }
  }
  if (cfg->cycles <= 0 || cfg->keys_per_shard <= 0) {
    return false;
  }
  if (cfg->sync_mode != "sync" && cfg->sync_mode != "group_commit") {
    return false;
  }
  return true;
}

std::string TrimNewline(std::string s) {
  while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
    s.pop_back();
  }
  return s;
}

std::string ReadSmallFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    return {};
  }
  std::string out((std::istreambuf_iterator<char>(in)),
                  std::istreambuf_iterator<char>());
  return TrimNewline(std::move(out));
}

bool EndsWith(std::string_view s, std::string_view suffix) noexcept {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// Consumes all complete framed events from `buf`, leaving any partial tail.
bool ParseFramesFromBuffer(std::string* buf,
                           size_t* offset_io,
                           Oracle* oracle) {
  size_t off = *offset_io;
  while (buf->size() - off >= kFrameHeaderSize) {
    EventType type{};
    WireOp op{};
    uint32_t key_len = 0;
    uint32_t val_len = 0;
    uint64_t ca = 0;
    uint64_t cb = 0;
    if (!DecodeFrameHeader(buf->data() + off, &type, &op, &key_len, &val_len,
                           &ca, &cb)) {
      oracle->protocol_error = true;
      oracle->error_msg = "corrupt frame header on ack pipe";
      return false;
    }
    const size_t total = kFrameHeaderSize + key_len + val_len;
    if (buf->size() - off < total) {
      break;
    }
    Frame f;
    f.type = type;
    f.op = op;
    f.counter_a = ca;
    f.counter_b = cb;
    f.key.assign(buf->data() + off + kFrameHeaderSize, key_len);
    f.value.assign(buf->data() + off + kFrameHeaderSize + key_len, val_len);
    off += total;
    oracle->ApplyFrame(f);
    if (oracle->protocol_error) {
      return false;
    }
  }
  *offset_io = off;
  if (off > 65536u) {
    buf->erase(0, off);
    *offset_io = 0;
  }
  return true;
}

bool ReadPipeOnce(int fd, std::string* buf, size_t* off, Oracle* oracle,
                  bool* eof_out) {
  char chunk[65536];
  while (true) {
    const ssize_t n = ::read(fd, chunk, sizeof(chunk));
    if (n > 0) {
      buf->append(chunk, static_cast<size_t>(n));
      if (!ParseFramesFromBuffer(buf, off, oracle)) {
        return false;
      }
      if (static_cast<size_t>(n) < sizeof(chunk)) {
        return true;
      }
      continue;
    }
    if (n == 0) {
      *eof_out = true;
      return true;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return true;
    }
    oracle->protocol_error = true;
    oracle->error_msg = std::string("read ack pipe failed: ") +
                        std::strerror(errno);
    return false;
  }
}

void PrintSummary(const HarnessConfig& cfg, const Summary& s) {
  std::printf("\n=== lsm_crash_harness summary (%s) ===\n",
              cfg.sync_mode.c_str());
  std::printf("  cycles_passed:          %d / %d\n", s.cycles_passed, cfg.cycles);
  std::printf("  kills_mid_write:        %d\n", s.kill_mid_write);
  std::printf("  kills_mid_flush:        %d\n", s.kill_mid_flush);
  std::printf("  kills_mid_compaction:   %d\n", s.kill_mid_compaction);
  std::printf("  total_acked_puts:       %llu\n",
              static_cast<unsigned long long>(s.total_acked_puts_checked));
  std::printf("  total_acked_deletes:    %llu\n",
              static_cast<unsigned long long>(s.total_acked_deletes_checked));
  std::printf("  max_level_reached:      L%u\n", s.max_level_reached);
  std::printf("  lost_acks:              %llu\n",
              static_cast<unsigned long long>(s.lost_acks));
  std::printf("  ghost_resurrections:    %llu\n",
              static_cast<unsigned long long>(s.ghost_resurrections));
  std::printf("  corrupted_values:       %llu\n",
              static_cast<unsigned long long>(s.corrupted_values));
  std::printf("  leftover_tmp_files:     %llu\n",
              static_cast<unsigned long long>(s.leftover_tmp_files));
  std::printf("  elapsed_seconds:        %.2f\n", s.elapsed_sec);
  std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
  HarnessConfig cfg;
  if (!ParseArgs(argc, argv, &cfg)) {
    std::fprintf(stderr,
                 "Usage: %s [--worker path] [--db-dir path] [--cycles N] "
                 "[--sync-mode sync|group_commit] [--seed S] "
                 "[--keys-per-shard K] [--keep-db]\n",
                 argv[0]);
    return 2;
  }

  if (!std::filesystem::exists(cfg.worker_path)) {
    std::fprintf(stderr, "Worker binary not found: %s\n",
                 cfg.worker_path.c_str());
    return 2;
  }

  if (cfg.db_dir.empty()) {
    char tmpl[] = "/tmp/lsm_crash_harness_XXXXXX";
    char* created = ::mkdtemp(tmpl);
    if (created == nullptr) {
      std::fprintf(stderr, "mkdtemp failed: %s\n", std::strerror(errno));
      return 2;
    }
    cfg.db_dir = created;
    cfg.temp_db = true;
  } else {
    std::error_code ec;
    std::filesystem::create_directories(cfg.db_dir, ec);
    if (ec) {
      std::fprintf(stderr, "create_directories failed: %s\n",
                   ec.message().c_str());
      return 2;
    }
  }

  const auto start_wall = std::chrono::steady_clock::now();
  std::mt19937_64 rng(cfg.seed);
  std::uniform_int_distribution<int> write_jitter_ms(5, 150);
  std::uniform_int_distribution<int> flush_jitter_ms(0, 5);
  std::uniform_int_distribution<int> compact_jitter_ms(0, 10);

  Oracle oracle;
  Summary summary;
  bool failed = false;

  const SyncMode sync_mode = (cfg.sync_mode == "group_commit")
                                 ? SyncMode::kGroupCommit
                                 : SyncMode::kSync;

  for (int cycle = 0; cycle < cfg.cycles; ++cycle) {
    const int mod = cycle % 4;
    KillStrategy strategy = KillStrategy::kMidWrite;
    if (mod == 2) {
      strategy = KillStrategy::kMidFlush;
    } else if (mod == 3) {
      strategy = KillStrategy::kMidCompaction;
    }
    const bool delete_wave = (cycle > 0 && (cycle % 5 == 4));
    const uint64_t cycle_seed = rng();
    const uint64_t base_flushes = oracle.latest_flush_count;
    const uint64_t base_compacts = oracle.latest_compaction_count;
    bool phase_initialized = false;
    uint64_t cycle_start_flushes = base_flushes;
    uint64_t cycle_start_compacts = base_compacts;

    int pipe_fds[2] = {-1, -1};
    if (::pipe(pipe_fds) != 0) {
      std::fprintf(stderr, "cycle %d: pipe() failed: %s\n", cycle,
                   std::strerror(errno));
      failed = true;
      break;
    }
    const int read_fd = pipe_fds[0];
    const int write_fd = pipe_fds[1];
    // Mark read end close-on-exec and non-blocking; leave write end inheritable.
    ::fcntl(read_fd, F_SETFD, FD_CLOEXEC);
    const int flags = ::fcntl(read_fd, F_GETFL, 0);
    if (flags >= 0) {
      ::fcntl(read_fd, F_SETFL, flags | O_NONBLOCK);
    }

    const std::string worker_str = cfg.worker_path.string();
    const std::string db_dir_str = cfg.db_dir.string();
    const std::string ack_fd_str = std::to_string(write_fd);
    const std::string seed_str = std::to_string(cycle_seed);
    const std::string del_wave_str = delete_wave ? "1" : "0";
    const std::string kps_str = std::to_string(cfg.keys_per_shard);

    const pid_t pid = ::fork();
    if (pid < 0) {
      std::fprintf(stderr, "cycle %d: fork() failed: %s\n", cycle,
                   std::strerror(errno));
      ::close(read_fd);
      ::close(write_fd);
      failed = true;
      break;
    }
    if (pid == 0) {
      // Child process: immediately execv worker (no threads exist yet).
      ::close(read_fd);
      const char* args[] = {
          worker_str.c_str(),
          "--db-dir",
          db_dir_str.c_str(),
          "--ack-fd",
          ack_fd_str.c_str(),
          "--sync-mode",
          cfg.sync_mode.c_str(),
          "--seed",
          seed_str.c_str(),
          "--delete-wave",
          del_wave_str.c_str(),
          "--keys-per-shard",
          kps_str.c_str(),
          nullptr,
      };
      ::execv(worker_str.c_str(), const_cast<char* const*>(args));
      std::_Exit(127);
    }

    // Parent closes write end immediately so EOF is observed on child death.
    ::close(write_fd);

    const uint64_t cycle_acked_puts_before = oracle.acked_puts;
    const uint64_t cycle_acked_deletes_before = oracle.acked_deletes;
    std::string pipe_buf;
    size_t pipe_off = 0;
    bool eof = false;
    bool kill_deadline_armed = false;
    KillStrategy actual_kill = KillStrategy::kMidWrite;
    auto kill_deadline = std::chrono::steady_clock::now();
    const auto cycle_start = std::chrono::steady_clock::now();
    const auto fallback_deadline =
        cycle_start + std::chrono::milliseconds(
                          strategy == KillStrategy::kMidCompaction ? 1500 : 900);

    if (strategy == KillStrategy::kMidWrite && cycle > 0) {
      kill_deadline_armed = true;
      actual_kill = KillStrategy::kMidWrite;
      kill_deadline =
          cycle_start + std::chrono::milliseconds(write_jitter_ms(rng));
    }

    bool child_died_early = false;
    while (!eof) {
      const auto now = std::chrono::steady_clock::now();
      if (kill_deadline_armed && now >= kill_deadline) {
        break;
      }
      if (!kill_deadline_armed && now >= fallback_deadline) {
        actual_kill = KillStrategy::kMidWrite;
        break;
      }

      int poll_ms = 5;
      if (kill_deadline_armed) {
        const auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                             kill_deadline - now)
                             .count();
        poll_ms = static_cast<int>(std::clamp<long long>(rem, 0, 5));
      }

      struct pollfd pfd {};
      pfd.fd = read_fd;
      pfd.events = POLLIN;
      const int pr = ::poll(&pfd, 1, poll_ms);
      if (pr < 0 && errno != EINTR) {
        oracle.protocol_error = true;
        oracle.error_msg = std::string("poll failed: ") + std::strerror(errno);
        break;
      }

      if (pr > 0 || (pfd.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        if (!ReadPipeOnce(read_fd, &pipe_buf, &pipe_off, &oracle, &eof)) {
          break;
        }
        if (!phase_initialized &&
            (oracle.latest_flush_count != base_flushes ||
             oracle.latest_compaction_count != base_compacts ||
             oracle.acked_puts != cycle_acked_puts_before ||
             oracle.acked_deletes != cycle_acked_deletes_before)) {
          // Worker sends initial PHASE before starting writers.
          phase_initialized = true;
          cycle_start_flushes = oracle.latest_flush_count;
          cycle_start_compacts = oracle.latest_compaction_count;
        }
        if (phase_initialized && !kill_deadline_armed) {
          if (strategy == KillStrategy::kMidWrite) {
            // Cycle 0 waits for initial DB::Open() PHASE before arming kill
            // jitter so the DB directory finishes creating CURRENT first.
            kill_deadline_armed = true;
            actual_kill = KillStrategy::kMidWrite;
            kill_deadline =
                std::chrono::steady_clock::now() +
                std::chrono::milliseconds(write_jitter_ms(rng));
          } else if (strategy == KillStrategy::kMidFlush &&
              oracle.latest_flush_count > cycle_start_flushes) {
            kill_deadline_armed = true;
            actual_kill = KillStrategy::kMidFlush;
            kill_deadline =
                std::chrono::steady_clock::now() +
                std::chrono::milliseconds(flush_jitter_ms(rng));
          } else if (strategy == KillStrategy::kMidCompaction &&
                     oracle.latest_compaction_count > cycle_start_compacts) {
            kill_deadline_armed = true;
            actual_kill = KillStrategy::kMidCompaction;
            kill_deadline =
                std::chrono::steady_clock::now() +
                std::chrono::milliseconds(compact_jitter_ms(rng));
          }
        }
        if (eof) {
          child_died_early = true;
          break;
        }
      }
    }

    if (!child_died_early) {
      ::kill(pid, SIGKILL);
    }

    // Drain any bytes buffered in the pipe before SIGKILL took effect.
    const auto drain_deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!eof && !oracle.protocol_error &&
           std::chrono::steady_clock::now() < drain_deadline) {
      struct pollfd pfd {};
      pfd.fd = read_fd;
      pfd.events = POLLIN;
      const int pr = ::poll(&pfd, 1, 100);
      if (pr < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (pr == 0) {
        continue;
      }
      if (!ReadPipeOnce(read_fd, &pipe_buf, &pipe_off, &oracle, &eof)) {
        break;
      }
    }
    ::close(read_fd);

    int wstatus = 0;
    while (::waitpid(pid, &wstatus, 0) < 0) {
      if (errno != EINTR) {
        std::fprintf(stderr, "cycle %d: waitpid failed: %s\n", cycle,
                     std::strerror(errno));
        failed = true;
        break;
      }
    }
    if (failed) {
      break;
    }

    if (oracle.protocol_error) {
      std::fprintf(stderr, "cycle %d: oracle protocol error: %s\n", cycle,
                   oracle.error_msg.c_str());
      failed = true;
      break;
    }

    if (!WIFSIGNALED(wstatus) || WTERMSIG(wstatus) != SIGKILL) {
      std::fprintf(stderr,
                   "cycle %d: worker did not terminate via SIGKILL "
                   "(exited=%d code=%d signaled=%d sig=%d)\n",
                   cycle, WIFEXITED(wstatus) ? 1 : 0,
                   WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : -1,
                   WIFSIGNALED(wstatus) ? 1 : 0,
                   WIFSIGNALED(wstatus) ? WTERMSIG(wstatus) : -1);
      failed = true;
      break;
    }

    // Reset per-worker counters baseline for the next freshly-spawned worker.
    oracle.latest_flush_count = 0;
    oracle.latest_compaction_count = 0;

    switch (actual_kill) {
      case KillStrategy::kMidWrite:
        ++summary.kill_mid_write;
        break;
      case KillStrategy::kMidFlush:
        ++summary.kill_mid_flush;
        break;
      case KillStrategy::kMidCompaction:
        ++summary.kill_mid_compaction;
        break;
    }

    // Reopen the DB and verify every touched key against the linearizable oracle.
    Options reopen_opts;
    reopen_opts.create_if_missing = (cycle == 0);
    reopen_opts.wal_sync_mode = sync_mode;
    reopen_opts.memtable_size_bytes = 32u * 1024u;
    reopen_opts.l0_compaction_trigger = 4u;
    reopen_opts.l1_max_bytes = 128u * 1024u;
    reopen_opts.level_size_multiplier = 4u;
    reopen_opts.max_sstable_bytes = 32u * 1024u;

    std::unique_ptr<DB> db;
    const Status open_s = DB::Open(reopen_opts, cfg.db_dir, &db);
    if (!open_s.ok()) {
      std::fprintf(stderr, "cycle %d: DB::Open failed after SIGKILL: %s\n",
                   cycle, open_s.ToString().c_str());
      failed = true;
      break;
    }

    // Verify zero leftover *.tmp files and single active MANIFEST-*.
    std::string active_manifest = ReadSmallFile(cfg.db_dir / "CURRENT");
    size_t manifest_count = 0;
    for (const auto& entry : std::filesystem::directory_iterator(cfg.db_dir)) {
      const std::string name = entry.path().filename().string();
      if (EndsWith(name, ".tmp")) {
        std::fprintf(stderr, "cycle %d: leftover tmp file: %s\n", cycle,
                     name.c_str());
        ++summary.leftover_tmp_files;
      }
      uint64_t mid = 0;
      if (VersionSet::ParseManifestFileName(name, &mid)) {
        ++manifest_count;
        if (name != active_manifest) {
          std::fprintf(stderr,
                       "cycle %d: unreferenced manifest file: %s (CURRENT=%s)\n",
                       cycle, name.c_str(), active_manifest.c_str());
          ++summary.corrupted_values;
        }
      }
    }
    if (manifest_count != 1u) {
      std::fprintf(stderr, "cycle %d: expected 1 MANIFEST file, got %zu\n",
                   cycle, manifest_count);
      ++summary.corrupted_values;
    }

    // Point-read every key ever touched and resolve in-flight ops.
    ReadOptions ropts;
    std::string val;
    for (auto& [key, committed_state] : oracle.committed) {
      const Status gs = db->Get(ropts, key, &val);
      KeyState actual;
      if (gs.ok()) {
        if (!VerifyCheckedValue(val)) {
          std::fprintf(stderr, "cycle %d: corrupted value bytes for key=%s\n",
                       cycle, key.c_str());
          ++summary.corrupted_values;
          continue;
        }
        actual.exists = true;
        actual.value = val;
      } else if (gs.IsNotFound()) {
        actual.exists = false;
      } else {
        std::fprintf(stderr, "cycle %d: DB::Get error for key=%s: %s\n", cycle,
                     key.c_str(), gs.ToString().c_str());
        ++summary.corrupted_values;
        continue;
      }

      const auto inf_it = oracle.in_flight.find(key);
      if (inf_it == oracle.in_flight.end()) {
        if (!(actual == committed_state)) {
          if (committed_state.exists && !actual.exists) {
            std::fprintf(stderr, "cycle %d: LOST ACKED PUT key=%s\n", cycle,
                         key.c_str());
            ++summary.lost_acks;
          } else if (!committed_state.exists && actual.exists) {
            std::fprintf(stderr, "cycle %d: GHOST RESURRECTED DELETE key=%s\n",
                         cycle, key.c_str());
            ++summary.ghost_resurrections;
          } else {
            std::fprintf(stderr,
                         "cycle %d: CORRUPTED/STALE VALUE key=%s\n", cycle,
                         key.c_str());
            ++summary.corrupted_values;
          }
        }
      } else {
        const KeyState& inf_state = inf_it->second;
        if (actual == committed_state || actual == inf_state) {
          committed_state = actual;
        } else if (actual.exists && !committed_state.exists &&
                   !inf_state.exists) {
          std::fprintf(stderr,
                       "cycle %d: GHOST RESURRECTED DELETE (in-flight) key=%s\n",
                       cycle, key.c_str());
          ++summary.ghost_resurrections;
        } else {
          std::fprintf(stderr,
                       "cycle %d: INVALID IN-FLIGHT STATE key=%s\n", cycle,
                       key.c_str());
          ++summary.corrupted_values;
        }
      }
    }
    oracle.in_flight.clear();

    // Full iterator scan: must match recovered committed live state exactly.
    std::map<std::string, std::string> expected_live;
    for (const auto& [k, st] : oracle.committed) {
      if (st.exists) {
        expected_live.emplace(k, st.value);
      }
    }
    std::map<std::string, std::string> scanned;
    auto it = db->NewIterator(ropts);
    std::string prev_key;
    bool has_prev = false;
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      const std::string_view k = it->key();
      const std::string_view v = it->value();
      if (has_prev && k <= prev_key) {
        std::fprintf(stderr, "cycle %d: iterator out-of-order key=%.*s\n",
                     cycle, static_cast<int>(k.size()), k.data());
        ++summary.corrupted_values;
      }
      if (!VerifyCheckedValue(v)) {
        std::fprintf(stderr, "cycle %d: iterator corrupt value key=%.*s\n",
                     cycle, static_cast<int>(k.size()), k.data());
        ++summary.corrupted_values;
      }
      scanned.emplace(std::string(k), std::string(v));
      prev_key.assign(k.data(), k.size());
      has_prev = true;
    }
    if (!it->status().ok()) {
      std::fprintf(stderr, "cycle %d: iterator error: %s\n", cycle,
                   it->status().ToString().c_str());
      ++summary.corrupted_values;
    }
    if (scanned != expected_live) {
      for (const auto& [ek, ev] : expected_live) {
        const auto sit = scanned.find(ek);
        if (sit == scanned.end()) {
          std::fprintf(stderr, "cycle %d: scan MISSING key=%s\n", cycle,
                       ek.c_str());
          ++summary.lost_acks;
        } else if (sit->second != ev) {
          std::fprintf(stderr, "cycle %d: scan MISMATCH key=%s\n", cycle,
                       ek.c_str());
          ++summary.corrupted_values;
        }
      }
      for (const auto& [sk, sv] : scanned) {
        (void)sv;
        if (expected_live.count(sk) == 0) {
          std::fprintf(stderr, "cycle %d: scan EXTRA/GHOST key=%s\n", cycle,
                       sk.c_str());
          ++summary.ghost_resurrections;
        }
      }
    }

    const DBStats stats = db->GetLevelStats();
    for (const auto& ls : stats.levels) {
      if (ls.file_count > 0 && ls.level > summary.max_level_reached) {
        summary.max_level_reached = ls.level;
      }
    }

    db.reset();

    if (summary.lost_acks > 0 || summary.ghost_resurrections > 0 ||
        summary.corrupted_values > 0 || summary.leftover_tmp_files > 0) {
      failed = true;
      break;
    }
    ++summary.cycles_passed;
  }

  summary.total_acked_puts_checked = oracle.acked_puts;
  summary.total_acked_deletes_checked = oracle.acked_deletes;
  summary.elapsed_sec =
      std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                    start_wall)
          .count();

  PrintSummary(cfg, summary);

  if (cfg.temp_db && !cfg.keep_db) {
    std::error_code ec;
    std::filesystem::remove_all(cfg.db_dir, ec);
  }

  return failed ? 1 : 0;
}
