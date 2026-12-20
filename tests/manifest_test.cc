#include <gtest/gtest.h>

#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "lsm/internal_key.h"
#include "lsm/sstable.h"
#include "lsm/version_set.h"

namespace lsm {
namespace {

std::string ReadWholeFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  EXPECT_TRUE(in.is_open());
  const std::streamsize size = in.tellg();
  std::string out(static_cast<size_t>(size), '\0');
  in.seekg(0, std::ios::beg);
  if (size > 0) {
    EXPECT_TRUE(in.read(out.data(), size).good());
  }
  return out;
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

class ManifestTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/lsm_manifest_test_XXXXXX";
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

  FileMetaData CreateTinySst(uint64_t file_id,
                             uint32_t level,
                             const std::string& min_key,
                             const std::string& max_key,
                             uint64_t seq) const {
    const auto path = dir_ / VersionSet::NumberedFileName(file_id, ".sst");
    std::unique_ptr<SSTableBuilder> builder;
    EXPECT_TRUE(SSTableBuilder::Open(path, 10, &builder).ok());
    EXPECT_TRUE(
        builder
            ->Add(EncodeInternalKey(min_key, seq, static_cast<uint8_t>(OpType::kPut)),
                  "val_" + min_key)
            .ok());
    if (max_key != min_key) {
      EXPECT_TRUE(
          builder
              ->Add(EncodeInternalKey(max_key, seq, static_cast<uint8_t>(OpType::kPut)),
                    "val_" + max_key)
              .ok());
    }
    EXPECT_TRUE(builder->Finish().ok());
    std::unique_ptr<SSTableReader> reader;
    EXPECT_TRUE(SSTableReader::Open(path, &reader).ok());

    FileMetaData meta;
    meta.file_id = file_id;
    meta.level = level;
    meta.file_size = builder->file_size();
    meta.min_user_key = min_key;
    meta.max_user_key = max_key;
    meta.min_seq = seq;
    meta.max_seq = seq;
    meta.reader = std::shared_ptr<SSTableReader>(std::move(reader));
    return meta;
  }

  std::filesystem::path dir_;
};

TEST_F(ManifestTest, MultiEditRoundTripAcrossL0L1L2AndBinarySearch) {
  {
    VersionSet vs(dir_, 4);
    ASSERT_TRUE(vs.Recover().ok());
    EXPECT_EQ(vs.log_number(), 1u);

    const uint64_t f1 = vs.AllocateFileId();
    const uint64_t f2 = vs.AllocateFileId();
    VersionEdit e1;
    e1.last_sequence = 10;
    e1.log_number = 5;
    e1.added_files.push_back(CreateTinySst(f1, 0, "a", "f", 10));
    e1.added_files.push_back(CreateTinySst(f2, 0, "c", "h", 12));
    ASSERT_TRUE(vs.LogAndApply(&e1).ok());

    // Compact L0 f1 into L1 non-overlapping files f3, f4 and add L2 file f5.
    const uint64_t f3 = vs.AllocateFileId();
    const uint64_t f4 = vs.AllocateFileId();
    const uint64_t f5 = vs.AllocateFileId();
    VersionEdit e2;
    e2.last_sequence = 25;
    e2.deleted_files.emplace_back(0, f1);
    e2.added_files.push_back(CreateTinySst(f3, 1, "a", "c", 15));
    e2.added_files.push_back(CreateTinySst(f4, 1, "d", "f", 20));
    e2.added_files.push_back(CreateTinySst(f5, 2, "m", "z", 25));
    ASSERT_TRUE(vs.LogAndApply(&e2).ok());
  }

  VersionSet recovered(dir_, 4);
  ASSERT_TRUE(recovered.Recover().ok());
  EXPECT_EQ(recovered.last_sequence(), 25u);
  EXPECT_EQ(recovered.log_number(), 5u);

  const auto v = recovered.current();
  ASSERT_TRUE(v->ValidateInvariants().ok());
  EXPECT_EQ(v->levels[0].size(), 1u);
  EXPECT_EQ(v->levels[1].size(), 2u);
  EXPECT_EQ(v->levels[2].size(), 1u);

  // Binary search in sorted L1 and L2.
  auto hit1 = v->FindFileInSortedLevel(1, "b");
  ASSERT_NE(hit1, nullptr);
  EXPECT_EQ(hit1->min_user_key, "a");

  auto hit2 = v->FindFileInSortedLevel(1, "e");
  ASSERT_NE(hit2, nullptr);
  EXPECT_EQ(hit2->min_user_key, "d");

  EXPECT_EQ(v->FindFileInSortedLevel(1, "c1"), nullptr);  // gap between "c" and "d"
  EXPECT_EQ(v->FindFileInSortedLevel(1, "z"), nullptr);

  EXPECT_TRUE(v->HasOverlapInDeeperLevels(1, "p"));
  EXPECT_FALSE(v->HasOverlapInDeeperLevels(1, "b"));
}

TEST_F(ManifestTest, RejectsOverlappingSortedLevelInvariant) {
  VersionSet vs(dir_, 4);
  ASSERT_TRUE(vs.Recover().ok());

  const uint64_t f1 = vs.AllocateFileId();
  const uint64_t f2 = vs.AllocateFileId();
  VersionEdit edit;
  edit.added_files.push_back(CreateTinySst(f1, 1, "a", "m", 1));
  edit.added_files.push_back(CreateTinySst(f2, 1, "m", "z", 2));  // overlaps at "m"
  EXPECT_TRUE(vs.LogAndApply(&edit).IsCorruption());
}

TEST_F(ManifestTest, TornTailRecoveryAndMidFileCorruption) {
  std::filesystem::path manifest_path;
  std::string full_bytes;
  uint64_t first_edit_id = 0;

  {
    VersionSet vs(dir_, 4);
    ASSERT_TRUE(vs.Recover().ok());
    manifest_path =
        dir_ / VersionSet::ManifestFileName(vs.manifest_file_number());

    first_edit_id = vs.AllocateFileId();
    VersionEdit e1;
    e1.last_sequence = 5;
    e1.added_files.push_back(CreateTinySst(first_edit_id, 0, "a", "b", 5));
    ASSERT_TRUE(vs.LogAndApply(&e1).ok());

    const uint64_t second_id = vs.AllocateFileId();
    VersionEdit e2;
    e2.last_sequence = 9;
    e2.added_files.push_back(CreateTinySst(second_id, 1, "c", "d", 9));
    ASSERT_TRUE(vs.LogAndApply(&e2).ok());
  }

  full_bytes = ReadWholeFile(manifest_path);
  ASSERT_GT(full_bytes.size(), 40u);

  // 1. Torn tail: truncate last 7 bytes -> recovers e1 cleanly.
  WriteWholeFile(manifest_path, full_bytes.substr(0, full_bytes.size() - 7));
  {
    VersionSet recovered(dir_, 4);
    ASSERT_TRUE(recovered.Recover().ok());
    EXPECT_EQ(recovered.last_sequence(), 5u);
    EXPECT_EQ(recovered.current()->levels[0].size(), 1u);
    EXPECT_EQ(recovered.current()->levels[0][0]->file_id, first_edit_id);
    EXPECT_TRUE(recovered.current()->levels[1].empty());
  }

  // 2. Corrupt final edit (bit flip in last byte) -> truncates torn tail, recovers snapshot.
  std::filesystem::path new_manifest_path;
  {
    VersionSet vs(dir_, 4);
    ASSERT_TRUE(vs.Recover().ok());
    new_manifest_path =
        dir_ / VersionSet::ManifestFileName(vs.manifest_file_number());
    const uint64_t extra_id = vs.AllocateFileId();
    VersionEdit e_extra;
    e_extra.last_sequence = 77;
    e_extra.added_files.push_back(CreateTinySst(extra_id, 1, "x", "z", 77));
    ASSERT_TRUE(vs.LogAndApply(&e_extra).ok());
  }
  std::string tail_corrupt = ReadWholeFile(new_manifest_path);
  tail_corrupt.back() =
      static_cast<char>(static_cast<uint8_t>(tail_corrupt.back()) ^ 0x01u);
  WriteWholeFile(new_manifest_path, tail_corrupt);
  {
    VersionSet recovered(dir_, 4);
    ASSERT_TRUE(recovered.Recover().ok());
    EXPECT_EQ(recovered.last_sequence(), 5u);
    EXPECT_TRUE(recovered.current()->levels[1].empty());
  }

  // 3. Mid-file bit-flip in the first edit (with a second edit following) -> Corruption.
  std::filesystem::path mid_manifest_path;
  {
    VersionSet vs(dir_, 4);
    ASSERT_TRUE(vs.Recover().ok());
    mid_manifest_path =
        dir_ / VersionSet::ManifestFileName(vs.manifest_file_number());
    const uint64_t extra_id = vs.AllocateFileId();
    VersionEdit e_mid;
    e_mid.last_sequence = 99;
    e_mid.added_files.push_back(CreateTinySst(extra_id, 1, "m", "n", 99));
    ASSERT_TRUE(vs.LogAndApply(&e_mid).ok());
  }
  std::string mid_corrupt = ReadWholeFile(mid_manifest_path);
  mid_corrupt[10] =
      static_cast<char>(static_cast<uint8_t>(mid_corrupt[10]) ^ 0x04u);
  WriteWholeFile(mid_manifest_path, mid_corrupt);
  {
    VersionSet bad(dir_, 4);
    EXPECT_TRUE(bad.Recover().IsCorruption());
  }
}

}  // namespace
}  // namespace lsm
