#include "lsm/db.h"

namespace lsm {

struct DB::Impl {};

DB::DB(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

DB::~DB() = default;

Status DB::Open(const Options& /*options*/,
                const std::filesystem::path& /*db_path*/,
                std::unique_ptr<DB>* /*db_out*/) {
  // TODO(M1): Open WAL, replay into MemTable, and initialize DB.
  return Status::InvalidArgument("DB::Open not implemented");
}

Status DB::Put(const WriteOptions& /*options*/,
               std::string_view /*key*/,
               std::string_view /*value*/) {
  // TODO(M1): Append Put record to WAL and insert into MemTable.
  return Status::InvalidArgument("DB::Put not implemented");
}

Status DB::Delete(const WriteOptions& /*options*/,
                  std::string_view /*key*/) {
  // TODO(M1): Append Delete tombstone to WAL and insert into MemTable.
  return Status::InvalidArgument("DB::Delete not implemented");
}

Status DB::Get(const ReadOptions& /*options*/,
               std::string_view /*key*/,
               std::string* /*value*/) const {
  // TODO(M1): Lookup key at snapshot sequence in MemTable.
  return Status::NotFound("DB::Get not implemented");
}

uint64_t DB::LatestSequence() const noexcept {
  // TODO(M1): Return latest committed sequence number.
  return 0;
}

}  // namespace lsm
