#include "lsm/version_set.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <map>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "lsm/coding.h"
#include "lsm/fault_injection.h"
#include "lsm/sstable.h"

namespace lsm {
namespace {

constexpr size_t kManifestHeaderSize = 8;  // crc32c (4) + payload_len (4)
constexpr size_t kManifestMaxRecordSize = 64u * 1024u * 1024u;
constexpr const char* kCurrentFileName = "CURRENT";
constexpr const char* kCurrentTmpFileName = "CURRENT.tmp";
constexpr const char* kManifestPrefix = "MANIFEST-";

enum class EditTag : uint8_t {
  kNextFileId = 1,
  kLastSequence = 2,
  kLogNumber = 3,
  kAddFile = 4,
  kDeleteFile = 5,
};

Status MakeIOError(const std::string& context, int err) {
  return Status::IOError(context + ": " + std::system_category().message(err));
}

bool ParseWalFileName(const std::string& filename, uint64_t* id_out) noexcept {
  constexpr std::string_view kExt = ".wal";
  if (filename.size() <= kExt.size() ||
      filename.compare(filename.size() - kExt.size(), kExt.size(), kExt) != 0) {
    return false;
  }
  const std::string_view digits(filename.data(), filename.size() - kExt.size());
  uint64_t value = 0;
  for (char ch : digits) {
    if (!std::isdigit(static_cast<unsigned char>(ch))) {
      return false;
    }
    const uint64_t digit = static_cast<uint64_t>(ch - '0');
    if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
      return false;
    }
    value = value * 10u + digit;
  }
  *id_out = value;
  return true;
}

Status WriteAll(int fd, const char* data, size_t len) {
  size_t total = 0;
  while (total < len) {
    const ssize_t n = ::write(fd, data + total, len - total);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      return MakeIOError("manifest write failed", errno);
    }
    if (n == 0) {
      return Status::IOError("manifest write returned 0 bytes");
    }
    total += static_cast<size_t>(n);
  }
  return Status::Ok();
}

Status ReadAll(int fd, char* dst, size_t len, size_t* bytes_read) {
  size_t total = 0;
  while (total < len) {
    const ssize_t n = ::read(fd, dst + total, len - total);
    if (n < 0) {
      if (errno == EINTR) {
        continue;
      }
      *bytes_read = total;
      return MakeIOError("manifest read failed", errno);
    }
    if (n == 0) {
      break;
    }
    total += static_cast<size_t>(n);
  }
  *bytes_read = total;
  return Status::Ok();
}

Status FsyncFile(int fd) {
  while (::fsync(fd) != 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("manifest fsync failed", errno);
  }
  return Status::Ok();
}

Status CloseFd(int fd) {
  if (fd < 0) {
    return Status::Ok();
  }
  while (::close(fd) != 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("manifest close failed", errno);
  }
  return Status::Ok();
}

Status FsyncDir(const std::filesystem::path& dir_path) {
  const std::filesystem::path target =
      dir_path.empty() ? std::filesystem::path(".") : dir_path;
  int dir_fd = -1;
  while ((dir_fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)) <
         0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("open directory failed for " + target.string(), errno);
  }
  const Status sync_status = FsyncFile(dir_fd);
  const Status close_status = CloseFd(dir_fd);
  if (!sync_status.ok()) {
    return sync_status;
  }
  return close_status;
}

Status TruncateAndSync(int fd, uint64_t offset) {
  if (offset > static_cast<uint64_t>(std::numeric_limits<off_t>::max())) {
    return Status::InvalidArgument("manifest truncate offset exceeds off_t");
  }
  while (::ftruncate(fd, static_cast<off_t>(offset)) != 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("manifest ftruncate failed", errno);
  }
  return FsyncFile(fd);
}

std::string FrameManifestRecord(std::string_view payload) {
  std::string framed;
  framed.reserve(kManifestHeaderSize + payload.size());
  framed.resize(4, '\0');
  PutFixed32(&framed, static_cast<uint32_t>(payload.size()));
  if (!payload.empty()) {
    framed.append(payload.data(), payload.size());
  }
  const uint32_t crc = Crc32c(framed.data() + 4, framed.size() - 4);
  EncodeFixed32(framed.data(), crc);
  return framed;
}

bool ReadBytes(const char* data,
               size_t size,
               size_t* offset,
               size_t need,
               const char** ptr_out) noexcept {
  if (need > size - *offset) {
    return false;
  }
  *ptr_out = data + *offset;
  *offset += need;
  return true;
}

bool ReadLengthPrefixed(const char* data,
                        size_t size,
                        size_t* offset,
                        std::string* out) {
  const char* len_ptr = nullptr;
  if (!ReadBytes(data, size, offset, 4, &len_ptr)) {
    return false;
  }
  const uint32_t len = DecodeFixed32(len_ptr);
  const char* str_ptr = nullptr;
  if (!ReadBytes(data, size, offset, len, &str_ptr)) {
    return false;
  }
  out->assign(str_ptr, len);
  return true;
}

Status ReadCurrentManifestName(const std::filesystem::path& current_path,
                               std::string* name_out) {
  int fd = -1;
  while ((fd = ::open(current_path.c_str(), O_RDONLY | O_CLOEXEC)) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("open CURRENT failed", errno);
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size < 0 || st.st_size > 4096) {
    const int err = errno;
    const Status close_status = CloseFd(fd);
    (void)close_status;
    if (st.st_size > 4096) {
      return Status::Corruption("CURRENT file unexpectedly large");
    }
    return MakeIOError("fstat CURRENT failed", err);
  }
  std::string content(static_cast<size_t>(st.st_size), '\0');
  size_t bytes_read = 0;
  const Status read_status =
      ReadAll(fd, content.data(), content.size(), &bytes_read);
  const Status close_status = CloseFd(fd);
  if (!read_status.ok()) {
    return read_status;
  }
  if (!close_status.ok()) {
    return close_status;
  }
  content.resize(bytes_read);
  while (!content.empty() &&
         (content.back() == '\n' || content.back() == '\r')) {
    content.pop_back();
  }
  uint64_t parsed_id = 0;
  if (!VersionSet::ParseManifestFileName(content, &parsed_id)) {
    return Status::Corruption("CURRENT contains invalid manifest filename: " +
                              content);
  }
  *name_out = std::move(content);
  return Status::Ok();
}

}  // namespace

std::string VersionEdit::EncodeTo() const {
  std::string out;
  if (next_file_id.has_value()) {
    out.push_back(static_cast<char>(EditTag::kNextFileId));
    PutFixed64(&out, *next_file_id);
  }
  if (last_sequence.has_value()) {
    out.push_back(static_cast<char>(EditTag::kLastSequence));
    PutFixed64(&out, *last_sequence);
  }
  if (log_number.has_value()) {
    out.push_back(static_cast<char>(EditTag::kLogNumber));
    PutFixed64(&out, *log_number);
  }
  for (const auto& f : added_files) {
    out.push_back(static_cast<char>(EditTag::kAddFile));
    PutFixed32(&out, f.level);
    PutFixed64(&out, f.file_id);
    PutFixed64(&out, f.file_size);
    PutFixed32(&out, static_cast<uint32_t>(f.min_user_key.size()));
    if (!f.min_user_key.empty()) {
      out.append(f.min_user_key.data(), f.min_user_key.size());
    }
    PutFixed32(&out, static_cast<uint32_t>(f.max_user_key.size()));
    if (!f.max_user_key.empty()) {
      out.append(f.max_user_key.data(), f.max_user_key.size());
    }
    PutFixed64(&out, f.min_seq);
    PutFixed64(&out, f.max_seq);
  }
  for (const auto& [level, file_id] : deleted_files) {
    out.push_back(static_cast<char>(EditTag::kDeleteFile));
    PutFixed32(&out, level);
    PutFixed64(&out, file_id);
  }
  return out;
}

Status VersionEdit::DecodeFrom(const char* data, size_t size) {
  Clear();
  size_t offset = 0;
  while (offset < size) {
    const char* tag_ptr = nullptr;
    if (!ReadBytes(data, size, &offset, 1, &tag_ptr)) {
      return Status::Corruption("VersionEdit truncated tag");
    }
    const auto tag = static_cast<EditTag>(static_cast<uint8_t>(tag_ptr[0]));
    const char* p = nullptr;
    switch (tag) {
      case EditTag::kNextFileId:
        if (!ReadBytes(data, size, &offset, 8, &p)) {
          return Status::Corruption("VersionEdit truncated kNextFileId");
        }
        next_file_id = DecodeFixed64(p);
        break;
      case EditTag::kLastSequence:
        if (!ReadBytes(data, size, &offset, 8, &p)) {
          return Status::Corruption("VersionEdit truncated kLastSequence");
        }
        last_sequence = DecodeFixed64(p);
        break;
      case EditTag::kLogNumber:
        if (!ReadBytes(data, size, &offset, 8, &p)) {
          return Status::Corruption("VersionEdit truncated kLogNumber");
        }
        log_number = DecodeFixed64(p);
        break;
      case EditTag::kAddFile: {
        FileMetaData f;
        if (!ReadBytes(data, size, &offset, 4 + 8 + 8, &p)) {
          return Status::Corruption("VersionEdit truncated kAddFile header");
        }
        f.level = DecodeFixed32(p);
        f.file_id = DecodeFixed64(p + 4);
        f.file_size = DecodeFixed64(p + 12);
        if (!ReadLengthPrefixed(data, size, &offset, &f.min_user_key) ||
            !ReadLengthPrefixed(data, size, &offset, &f.max_user_key)) {
          return Status::Corruption("VersionEdit truncated kAddFile key bounds");
        }
        if (!ReadBytes(data, size, &offset, 16, &p)) {
          return Status::Corruption("VersionEdit truncated kAddFile seq range");
        }
        f.min_seq = DecodeFixed64(p);
        f.max_seq = DecodeFixed64(p + 8);
        if (f.min_user_key > f.max_user_key) {
          return Status::Corruption("VersionEdit kAddFile min_key > max_key");
        }
        if (f.min_seq > f.max_seq) {
          return Status::Corruption("VersionEdit kAddFile min_seq > max_seq");
        }
        added_files.push_back(std::move(f));
        break;
      }
      case EditTag::kDeleteFile: {
        if (!ReadBytes(data, size, &offset, 4 + 8, &p)) {
          return Status::Corruption("VersionEdit truncated kDeleteFile");
        }
        const uint32_t level = DecodeFixed32(p);
        const uint64_t file_id = DecodeFixed64(p + 4);
        deleted_files.emplace_back(level, file_id);
        break;
      }
      default:
        return Status::Corruption("VersionEdit unknown field tag");
    }
  }
  return Status::Ok();
}

uint64_t Version::LevelBytes(uint32_t level) const noexcept {
  if (level >= levels.size()) {
    return 0;
  }
  uint64_t total = 0;
  for (const auto& f : levels[level]) {
    total += f->file_size;
  }
  return total;
}

std::shared_ptr<FileMetaData> Version::FindFileInSortedLevel(
    uint32_t level,
    std::string_view user_key) const noexcept {
  if (level == 0 || level >= levels.size()) {
    return nullptr;
  }
  const auto& files = levels[level];
  size_t left = 0;
  size_t right = files.size();
  while (left < right) {
    const size_t mid = left + (right - left) / 2;
    if (files[mid]->max_user_key < user_key) {
      left = mid + 1;
    } else {
      right = mid;
    }
  }
  if (left < files.size() && files[left]->min_user_key <= user_key) {
    return files[left];
  }
  return nullptr;
}

bool Version::HasOverlapInDeeperLevels(
    uint32_t target_level,
    std::string_view user_key) const noexcept {
  for (uint32_t level = target_level + 1; level < levels.size(); ++level) {
    if (FindFileInSortedLevel(level, user_key) != nullptr) {
      return true;
    }
  }
  return false;
}

std::vector<std::shared_ptr<FileMetaData>> Version::GetOverlappingInputs(
    uint32_t level,
    std::string_view min_key,
    std::string_view max_key) const {
  std::vector<std::shared_ptr<FileMetaData>> out;
  if (level >= levels.size()) {
    return out;
  }
  for (const auto& f : levels[level]) {
    if (f->min_user_key <= max_key && min_key <= f->max_user_key) {
      out.push_back(f);
    }
  }
  return out;
}

Status Version::ValidateInvariants() const {
  if (levels.empty()) {
    return Status::Corruption("Version has zero levels");
  }
  for (size_t i = 1; i < levels[0].size(); ++i) {
    if (levels[0][i - 1]->file_id <= levels[0][i]->file_id) {
      return Status::Corruption("L0 files not strictly descending by file_id");
    }
  }
  for (size_t level = 1; level < levels.size(); ++level) {
    const auto& files = levels[level];
    for (size_t i = 0; i < files.size(); ++i) {
      if (files[i]->min_user_key > files[i]->max_user_key) {
        return Status::Corruption("sorted level file has min_key > max_key");
      }
      if (i > 0 && files[i - 1]->max_user_key >= files[i]->min_user_key) {
        return Status::Corruption(
            "sorted level violates non-overlapping key range invariant");
      }
    }
  }
  return Status::Ok();
}

VersionSet::VersionSet(std::filesystem::path db_dir, uint32_t num_levels)
    : db_dir_(std::move(db_dir)),
      num_levels_(std::max<uint32_t>(num_levels, 2u)),
      current_(std::make_shared<Version>(num_levels_)) {}

VersionSet::~VersionSet() {
  if (manifest_fd_ >= 0) {
    const Status close_status = CloseFd(manifest_fd_);
    (void)close_status;
    manifest_fd_ = -1;
  }
}

std::string VersionSet::ManifestFileName(uint64_t file_id) {
  std::ostringstream oss;
  oss << kManifestPrefix << std::setw(6) << std::setfill('0') << file_id;
  return oss.str();
}

std::string VersionSet::NumberedFileName(uint64_t file_id, const char* ext) {
  std::ostringstream oss;
  oss << std::setw(6) << std::setfill('0') << file_id << ext;
  return oss.str();
}

bool VersionSet::ParseManifestFileName(const std::string& filename,
                                       uint64_t* id_out) noexcept {
  const std::string_view prefix(kManifestPrefix);
  if (filename.size() <= prefix.size() ||
      filename.compare(0, prefix.size(), prefix) != 0) {
    return false;
  }
  const std::string_view digits(filename.data() + prefix.size(),
                                filename.size() - prefix.size());
  uint64_t value = 0;
  for (char ch : digits) {
    if (!std::isdigit(static_cast<unsigned char>(ch))) {
      return false;
    }
    const uint64_t digit = static_cast<uint64_t>(ch - '0');
    if (value > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
      return false;
    }
    value = value * 10u + digit;
  }
  *id_out = value;
  return true;
}

std::set<uint64_t> VersionSet::LiveFileIds() const {
  std::set<uint64_t> live;
  for (const auto& level : current_->levels) {
    for (const auto& f : level) {
      live.insert(f->file_id);
    }
  }
  return live;
}

Status VersionSet::WriteSnapshotManifest(uint64_t manifest_id,
                                         const Version& version,
                                         uint64_t next_file_id,
                                         uint64_t last_sequence,
                                         uint64_t log_number,
                                         int* fd_out) const {
  const std::filesystem::path manifest_path =
      db_dir_ / ManifestFileName(manifest_id);
  std::filesystem::path tmp_path = manifest_path;
  tmp_path += ".tmp";
  int fd = -1;
  while ((fd = ::open(tmp_path.c_str(),
                      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                      0644)) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("open manifest tmp failed for " + tmp_path.string(),
                       errno);
  }

  VersionEdit snapshot;
  snapshot.next_file_id = next_file_id;
  snapshot.last_sequence = last_sequence;
  snapshot.log_number = log_number;
  for (const auto& level_files : version.levels) {
    for (const auto& f : level_files) {
      snapshot.added_files.push_back(*f);
    }
  }

  const std::string framed = FrameManifestRecord(snapshot.EncodeTo());
  Status s = WriteAll(fd, framed.data(), framed.size());
  if (s.ok()) {
    s = FsyncFile(fd);
  }
  if (!s.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return s;
  }

  if (::rename(tmp_path.c_str(), manifest_path.c_str()) != 0) {
    const int err = errno;
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return MakeIOError("rename manifest tmp failed for " + manifest_path.string(),
                       err);
  }

  // Ensure the new manifest directory entry is durable before CURRENT swap.
  s = FsyncDir(db_dir_);
  if (!s.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return s;
  }

  s = MaybeInjectFault(FaultPoint::kAfterManifestSync, manifest_path.string());
  if (!s.ok()) {
    const Status close_status = CloseFd(fd);
    (void)close_status;
    return s;
  }

  *fd_out = fd;
  return Status::Ok();
}

Status VersionSet::SetCurrentFile(uint64_t manifest_id) const {
  const std::filesystem::path tmp_path = db_dir_ / kCurrentTmpFileName;
  const std::filesystem::path final_path = db_dir_ / kCurrentFileName;
  const std::string content = ManifestFileName(manifest_id) + "\n";

  int fd = -1;
  while ((fd = ::open(tmp_path.c_str(),
                      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC,
                      0644)) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("open CURRENT.tmp failed", errno);
  }

  Status s = WriteAll(fd, content.data(), content.size());
  if (s.ok()) {
    s = FsyncFile(fd);
  }
  const Status close_status = CloseFd(fd);
  if (!s.ok()) {
    return s;
  }
  if (!close_status.ok()) {
    return close_status;
  }

  if (::rename(tmp_path.c_str(), final_path.c_str()) != 0) {
    return MakeIOError("rename CURRENT.tmp -> CURRENT failed", errno);
  }
  return FsyncDir(db_dir_);
}

Status VersionSet::BuildNextVersion(
    const Version& base,
    const VersionEdit& edit,
    std::shared_ptr<const Version>* out) const {
  auto next = std::make_shared<Version>(num_levels_);
  std::set<std::pair<uint32_t, uint64_t>> deleted;
  for (const auto& d : edit.deleted_files) {
    if (d.first >= num_levels_) {
      return Status::Corruption("VersionEdit delete references invalid level");
    }
    deleted.insert(d);
  }

  for (uint32_t level = 0; level < num_levels_; ++level) {
    for (const auto& f : base.levels[level]) {
      if (deleted.count({level, f->file_id}) == 0) {
        next->levels[level].push_back(f);
      }
    }
  }

  for (const auto& added : edit.added_files) {
    if (added.level >= num_levels_) {
      return Status::Corruption("VersionEdit add references invalid level");
    }
    auto meta = std::make_shared<FileMetaData>(added);
    next->levels[added.level].push_back(std::move(meta));
  }

  // L0: descending by file_id (newest first).
  std::sort(next->levels[0].begin(), next->levels[0].end(),
            [](const auto& a, const auto& b) {
              return a->file_id > b->file_id;
            });

  // L1+: ascending by min_user_key (strictly non-overlapping).
  for (uint32_t level = 1; level < num_levels_; ++level) {
    std::sort(next->levels[level].begin(), next->levels[level].end(),
              [](const auto& a, const auto& b) {
                if (a->min_user_key != b->min_user_key) {
                  return a->min_user_key < b->min_user_key;
                }
                return a->file_id < b->file_id;
              });
  }

  const Status valid = next->ValidateInvariants();
  if (!valid.ok()) {
    return valid;
  }

  *out = std::move(next);
  return Status::Ok();
}

Status VersionSet::Recover() {
  if (manifest_fd_ >= 0) {
    const Status close_status = CloseFd(manifest_fd_);
    manifest_fd_ = -1;
    if (!close_status.ok()) {
      return close_status;
    }
  }

  const std::filesystem::path current_path = db_dir_ / kCurrentFileName;
  std::error_code ec;
  const bool has_current = std::filesystem::exists(current_path, ec);
  if (ec) {
    return Status::IOError("stat CURRENT failed: " + ec.message());
  }

  if (!has_current) {
    // Fresh DB: initialize MANIFEST-000001 + CURRENT while reserving file ID 1
    // for the initial WAL `000001.wal` (matching M1 file naming).
    manifest_file_number_ = 1;
    log_number_ = 1;
    next_file_id_ = 2;
    last_sequence_ = 0;
    current_ = std::make_shared<Version>(num_levels_);

    int fd = -1;
    Status s = WriteSnapshotManifest(manifest_file_number_, *current_,
                                     next_file_id_, last_sequence_, log_number_,
                                     &fd);
    if (!s.ok()) {
      return s;
    }
    s = SetCurrentFile(manifest_file_number_);
    if (!s.ok()) {
      const Status close_status = CloseFd(fd);
      (void)close_status;
      return s;
    }
    manifest_fd_ = fd;
    return Status::Ok();
  }

  std::string manifest_name;
  Status s = ReadCurrentManifestName(current_path, &manifest_name);
  if (!s.ok()) {
    return s;
  }
  uint64_t old_manifest_id = 0;
  if (!ParseManifestFileName(manifest_name, &old_manifest_id)) {
    return Status::Corruption("invalid manifest filename in CURRENT");
  }

  const std::filesystem::path old_manifest_path = db_dir_ / manifest_name;
  int read_fd = -1;
  while ((read_fd = ::open(old_manifest_path.c_str(), O_RDWR | O_CLOEXEC)) < 0) {
    if (errno == EINTR) {
      continue;
    }
    return MakeIOError("open MANIFEST failed for " + old_manifest_path.string(),
                       errno);
  }

  struct stat st {};
  if (::fstat(read_fd, &st) != 0 || st.st_size < 0) {
    const int err = errno;
    const Status close_status = CloseFd(read_fd);
    (void)close_status;
    return MakeIOError("fstat MANIFEST failed", err);
  }
  const uint64_t file_size = static_cast<uint64_t>(st.st_size);

  // Replay edits with torn-tail truncation vs. mid-file corruption semantics.
  uint64_t offset = 0;
  uint64_t recovered_next_file_id = 2;
  uint64_t recovered_last_seq = 0;
  uint64_t recovered_log_number = 1;
  std::vector<std::map<uint64_t, FileMetaData>> live_meta(num_levels_);

  while (offset < file_size) {
    const uint64_t remaining = file_size - offset;
    if (remaining < kManifestHeaderSize) {
      s = TruncateAndSync(read_fd, offset);
      if (!s.ok()) {
        const Status close_status = CloseFd(read_fd);
        (void)close_status;
        return s;
      }
      break;
    }

    char hdr[kManifestHeaderSize];
    size_t bytes_read = 0;
    s = ReadAll(read_fd, hdr, kManifestHeaderSize, &bytes_read);
    if (!s.ok()) {
      const Status close_status = CloseFd(read_fd);
      (void)close_status;
      return s;
    }
    if (bytes_read < kManifestHeaderSize) {
      s = TruncateAndSync(read_fd, offset);
      if (!s.ok()) {
        const Status close_status = CloseFd(read_fd);
        (void)close_status;
        return s;
      }
      break;
    }

    const uint32_t stored_crc = DecodeFixed32(hdr);
    const uint32_t payload_len = DecodeFixed32(hdr + 4);
    const uint64_t record_size =
        kManifestHeaderSize + static_cast<uint64_t>(payload_len);
    if (record_size > kManifestMaxRecordSize) {
      const Status close_status = CloseFd(read_fd);
      (void)close_status;
      return Status::Corruption("MANIFEST record exceeds 64 MiB cap");
    }
    if (record_size > remaining) {
      s = TruncateAndSync(read_fd, offset);
      if (!s.ok()) {
        const Status close_status = CloseFd(read_fd);
        (void)close_status;
        return s;
      }
      break;
    }

    std::string payload(payload_len, '\0');
    if (payload_len > 0) {
      s = ReadAll(read_fd, payload.data(), payload.size(), &bytes_read);
      if (!s.ok()) {
        const Status close_status = CloseFd(read_fd);
        (void)close_status;
        return s;
      }
      if (bytes_read < payload.size()) {
        s = TruncateAndSync(read_fd, offset);
        if (!s.ok()) {
          const Status close_status = CloseFd(read_fd);
          (void)close_status;
          return s;
        }
        break;
      }
    }

    uint32_t computed_crc = Crc32c(hdr + 4, 4);
    if (!payload.empty()) {
      computed_crc = Crc32cExtend(computed_crc, payload.data(), payload.size());
    }
    if (computed_crc != stored_crc) {
      if (offset + record_size == file_size) {
        // Corrupt final edit at tail: truncate to last valid offset.
        s = TruncateAndSync(read_fd, offset);
        if (!s.ok()) {
          const Status close_status = CloseFd(read_fd);
          (void)close_status;
          return s;
        }
        break;
      }
      const Status close_status = CloseFd(read_fd);
      (void)close_status;
      return Status::Corruption("MANIFEST mid-file record CRC32C mismatch");
    }

    VersionEdit edit;
    s = edit.DecodeFrom(payload.data(), payload.size());
    if (!s.ok()) {
      const Status close_status = CloseFd(read_fd);
      (void)close_status;
      return s;
    }

    if (edit.next_file_id.has_value()) {
      recovered_next_file_id =
          std::max(recovered_next_file_id, *edit.next_file_id);
    }
    if (edit.last_sequence.has_value()) {
      recovered_last_seq = std::max(recovered_last_seq, *edit.last_sequence);
    }
    if (edit.log_number.has_value()) {
      recovered_log_number = std::max(recovered_log_number, *edit.log_number);
    }
    for (const auto& [level, file_id] : edit.deleted_files) {
      if (level >= num_levels_) {
        const Status close_status = CloseFd(read_fd);
        (void)close_status;
        return Status::Corruption("MANIFEST delete references invalid level");
      }
      live_meta[level].erase(file_id);
    }
    for (auto& added : edit.added_files) {
      if (added.level >= num_levels_) {
        const Status close_status = CloseFd(read_fd);
        (void)close_status;
        return Status::Corruption("MANIFEST add references invalid level");
      }
      const uint32_t level = added.level;
      const uint64_t fid = added.file_id;
      live_meta[level][fid] = std::move(added);
    }

    offset += record_size;
  }

  const Status close_old = CloseFd(read_fd);
  if (!close_old.ok()) {
    return close_old;
  }

  // Open SSTableReader for every surviving live file and build the recovered Version.
  VersionEdit materialized;
  uint64_t max_seen_id = std::max(old_manifest_id, recovered_log_number);
  for (uint32_t level = 0; level < num_levels_; ++level) {
    for (auto& [fid, meta] : live_meta[level]) {
      max_seen_id = std::max(max_seen_id, fid);
      const std::filesystem::path sst_path =
          db_dir_ / NumberedFileName(fid, ".sst");
      std::unique_ptr<SSTableReader> raw_reader;
      s = SSTableReader::Open(sst_path, &raw_reader);
      if (!s.ok()) {
        return s;
      }
      meta.reader = std::shared_ptr<SSTableReader>(std::move(raw_reader));
      materialized.added_files.push_back(std::move(meta));
    }
  }

  std::shared_ptr<const Version> recovered_version;
  s = BuildNextVersion(Version(num_levels_), materialized, &recovered_version);
  if (!s.ok()) {
    return s;
  }

  // Account for any live WAL files (id >= recovered_log_number) that were
  // created before a crash (e.g. concurrent compaction allocated SSTable IDs
  // before FreezeMemTableLocked allocated a higher WAL ID, and neither edit
  // committed to MANIFEST yet). Otherwise next_file_id_ could wrap back onto
  // an active WAL ID and cause ExecuteFlush to unlink the active WAL.
  for (const auto& entry : std::filesystem::directory_iterator(db_dir_, ec)) {
    if (ec) {
      return Status::IOError("directory iteration failed during manifest recover: " +
                             ec.message());
    }
    uint64_t wal_id = 0;
    if (ParseWalFileName(entry.path().filename().string(), &wal_id) &&
        wal_id >= recovered_log_number) {
      max_seen_id = std::max(max_seen_id, wal_id);
    }
  }
  if (ec) {
    return Status::IOError("directory iteration failed during manifest recover: " +
                           ec.message());
  }

  if (max_seen_id >= std::numeric_limits<uint64_t>::max() - 1u) {
    return Status::Corruption("file ID space exhausted during manifest recovery");
  }
  const uint64_t safe_next_id =
      std::max(recovered_next_file_id, max_seen_id + 1);
  const uint64_t new_manifest_id = safe_next_id;
  const uint64_t final_next_id = new_manifest_id + 1;

  int new_fd = -1;
  s = WriteSnapshotManifest(new_manifest_id, *recovered_version, final_next_id,
                            recovered_last_seq, recovered_log_number, &new_fd);
  if (!s.ok()) {
    return s;
  }
  s = SetCurrentFile(new_manifest_id);
  if (!s.ok()) {
    const Status close_status = CloseFd(new_fd);
    (void)close_status;
    return s;
  }

  manifest_fd_ = new_fd;
  manifest_file_number_ = new_manifest_id;
  next_file_id_ = final_next_id;
  last_sequence_ = recovered_last_seq;
  log_number_ = recovered_log_number;
  current_ = std::move(recovered_version);
  return Status::Ok();
}

Status VersionSet::LogAndApply(VersionEdit* edit) {
  if (edit == nullptr) {
    return Status::InvalidArgument("VersionSet::LogAndApply edit is null");
  }
  if (manifest_fd_ < 0) {
    return Status::InvalidArgument("VersionSet is not open");
  }

  const uint64_t new_next_file_id =
      std::max(next_file_id_, edit->next_file_id.value_or(next_file_id_));
  const uint64_t new_last_seq =
      std::max(last_sequence_, edit->last_sequence.value_or(last_sequence_));
  const uint64_t new_log_number =
      std::max(log_number_, edit->log_number.value_or(log_number_));

  edit->next_file_id = new_next_file_id;
  edit->last_sequence = new_last_seq;
  edit->log_number = new_log_number;

  // Validate new Version invariants before persisting invalid metadata.
  std::shared_ptr<const Version> next_version;
  Status s = BuildNextVersion(*current_, *edit, &next_version);
  if (!s.ok()) {
    return s;
  }

  // Persist and fsync the manifest record BEFORE exposing the new Version.
  const std::string framed = FrameManifestRecord(edit->EncodeTo());
  s = WriteAll(manifest_fd_, framed.data(), framed.size());
  if (s.ok()) {
    s = FsyncFile(manifest_fd_);
  }
  if (!s.ok()) {
    return s;
  }

  next_file_id_ = new_next_file_id;
  last_sequence_ = new_last_seq;
  log_number_ = new_log_number;
  current_ = std::move(next_version);
  return Status::Ok();
}

}  // namespace lsm
