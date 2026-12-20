#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "lsm/db.h"
#include "lsm_crash_protocol.h"

namespace {

using namespace lsm;
using namespace lsm::crash;

constexpr int kNumWriters = 4;
constexpr int kNumReaders = 2;

struct WorkerConfig {
  std::filesystem::path db_dir;
  int ack_fd{-1};
  SyncMode sync_mode{SyncMode::kSync};
  uint64_t seed{0x123456789ABCDEF0ULL};
  bool delete_wave{false};
  int keys_per_shard{400};
};

void Die(const char* msg, const std::string& detail = {}) {
  std::fprintf(stderr, "lsm_crash_worker fatal: %s", msg);
  if (!detail.empty()) {
    std::fprintf(stderr, ": %s", detail.c_str());
  }
  std::fprintf(stderr, "\n");
  std::fflush(stderr);
  std::_Exit(2);
}

bool ParseArgs(int argc, char** argv, WorkerConfig* cfg) {
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    auto next_arg = [&]() -> const char* {
      if (i + 1 >= argc) {
        return nullptr;
      }
      return argv[++i];
    };
    if (arg == "--db-dir") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->db_dir = v;
    } else if (arg == "--ack-fd") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->ack_fd = std::atoi(v);
    } else if (arg == "--sync-mode") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      if (std::strcmp(v, "sync") == 0) {
        cfg->sync_mode = SyncMode::kSync;
      } else if (std::strcmp(v, "group_commit") == 0) {
        cfg->sync_mode = SyncMode::kGroupCommit;
      } else {
        return false;
      }
    } else if (arg == "--seed") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->seed = std::strtoull(v, nullptr, 10);
    } else if (arg == "--delete-wave") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->delete_wave = (std::atoi(v) != 0);
    } else if (arg == "--keys-per-shard") {
      const char* v = next_arg();
      if (v == nullptr) return false;
      cfg->keys_per_shard = std::atoi(v);
    } else {
      return false;
    }
  }
  return !cfg->db_dir.empty() && cfg->ack_fd >= 0 && cfg->keys_per_shard > 0;
}

class PipeEmitter {
 public:
  explicit PipeEmitter(int fd) : fd_(fd) {}

  void Send(const std::string& frame) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!WriteAllFd(fd_, frame.data(), frame.size())) {
      // Parent closed pipe during shutdown/crash race; exit quietly.
      std::_Exit(3);
    }
  }

 private:
  int fd_{-1};
  std::mutex mu_;
};

}  // namespace

int main(int argc, char** argv) {
  WorkerConfig cfg;
  if (!ParseArgs(argc, argv, &cfg)) {
    Die("invalid command-line arguments");
  }

  Options opts;
  opts.create_if_missing = true;
  opts.wal_sync_mode = cfg.sync_mode;
  opts.memtable_size_bytes = 32u * 1024u;
  opts.l0_compaction_trigger = 4u;
  opts.l1_max_bytes = 128u * 1024u;
  opts.level_size_multiplier = 4u;
  opts.max_sstable_bytes = 32u * 1024u;

  std::unique_ptr<DB> db;
  const Status open_status = DB::Open(opts, cfg.db_dir, &db);
  if (!open_status.ok()) {
    Die("DB::Open failed", open_status.ToString());
  }

  PipeEmitter emitter(cfg.ack_fd);
  const DBStats initial_stats = db->GetLevelStats();
  emitter.Send(EncodeFrame(EventType::kPhase, WireOp::kNone, {}, {},
                           initial_stats.flush_count,
                           initial_stats.compaction_count));

  std::atomic<bool> stop{false};

  // Monitor thread emits PHASE events whenever flush or compaction counters advance.
  std::thread monitor([&]() {
    uint64_t last_flush = initial_stats.flush_count;
    uint64_t last_compact = initial_stats.compaction_count;
    while (!stop.load(std::memory_order_acquire)) {
      const DBStats stats = db->GetLevelStats();
      if (stats.flush_count != last_flush ||
          stats.compaction_count != last_compact) {
        last_flush = stats.flush_count;
        last_compact = stats.compaction_count;
        emitter.Send(EncodeFrame(EventType::kPhase, WireOp::kNone, {}, {},
                                 last_flush, last_compact));
      }
      std::this_thread::sleep_for(std::chrono::microseconds(250));
    }
  });

  // 4 writer threads owning strictly disjoint key shards k_w<tid>_<idx>.
  std::vector<std::thread> writers;
  writers.reserve(kNumWriters);
  for (int tid = 0; tid < kNumWriters; ++tid) {
    writers.emplace_back([&, tid]() {
      std::mt19937_64 rng(cfg.seed ^ (0xA5A5A5A5A5A5A5A5ULL *
                                      static_cast<uint64_t>(tid + 1)));
      std::uniform_int_distribution<int> key_dist(0, cfg.keys_per_shard - 1);
      std::uniform_int_distribution<int> op_dist(0, 99);
      std::uniform_int_distribution<size_t> val_len_dist(32u, 1024u);

      WriteOptions wopts;
      wopts.sync_mode = cfg.sync_mode;

      const int delete_pct = cfg.delete_wave ? 70 : 25;
      uint64_t local_seq = 0;
      while (!stop.load(std::memory_order_acquire)) {
        const int idx = key_dist(rng);
        const std::string key = MakeShardKey(tid, idx);
        const bool is_delete = (op_dist(rng) < delete_pct);
        ++local_seq;

        if (is_delete) {
          emitter.Send(EncodeFrame(EventType::kIntent, WireOp::kDelete, key, {},
                                   static_cast<uint64_t>(tid), local_seq));
          const Status s = db->Delete(wopts, key);
          if (!s.ok()) {
            Die("DB::Delete failed", s.ToString());
          }
          emitter.Send(EncodeFrame(EventType::kAck, WireOp::kDelete, key, {},
                                   static_cast<uint64_t>(tid), local_seq));
        } else {
          const size_t val_len = val_len_dist(rng);
          const std::string val =
              MakeCheckedValue(val_len - 12u, rng());
          emitter.Send(EncodeFrame(EventType::kIntent, WireOp::kPut, key, val,
                                   static_cast<uint64_t>(tid), local_seq));
          const Status s = db->Put(wopts, key, val);
          if (!s.ok()) {
            Die("DB::Put failed", s.ToString());
          }
          emitter.Send(EncodeFrame(EventType::kAck, WireOp::kPut, key, val,
                                   static_cast<uint64_t>(tid), local_seq));
        }
      }
    });
  }

  // 2 concurrent reader/range-scanner threads checking live invariants.
  std::vector<std::thread> readers;
  readers.reserve(kNumReaders);
  readers.emplace_back([&]() {
    std::mt19937_64 rng(cfg.seed ^ 0x1111222233334444ULL);
    std::uniform_int_distribution<int> w_dist(0, kNumWriters - 1);
    std::uniform_int_distribution<int> key_dist(0, cfg.keys_per_shard - 1);
    ReadOptions ropts;
    std::string val;
    while (!stop.load(std::memory_order_acquire)) {
      const std::string key = MakeShardKey(w_dist(rng), key_dist(rng));
      const Status s = db->Get(ropts, key, &val);
      if (s.ok()) {
        if (!VerifyCheckedValue(val)) {
          Die("live point read returned corrupted value", key);
        }
      } else if (!s.IsNotFound()) {
        Die("live point read failed", s.ToString());
      }
    }
  });

  readers.emplace_back([&]() {
    ReadOptions ropts;
    while (!stop.load(std::memory_order_acquire)) {
      auto it = db->NewIterator(ropts);
      std::string prev_key;
      bool has_prev = false;
      for (it->SeekToFirst(); it->Valid(); it->Next()) {
        const std::string_view k = it->key();
        if (has_prev && k <= prev_key) {
          Die("live range scan out-of-order key", std::string(k));
        }
        if (!VerifyCheckedValue(it->value())) {
          Die("live range scan returned corrupted value", std::string(k));
        }
        prev_key.assign(k.data(), k.size());
        has_prev = true;
      }
      if (!it->status().ok()) {
        Die("live range scan failed", it->status().ToString());
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  });

  for (auto& w : writers) {
    w.join();
  }
  stop.store(true, std::memory_order_release);
  for (auto& r : readers) {
    r.join();
  }
  monitor.join();
  return 0;
}
