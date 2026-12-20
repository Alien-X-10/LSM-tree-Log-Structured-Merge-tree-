#include <gtest/gtest.h>

#include "lsm/status.h"

namespace lsm {
namespace {

TEST(StatusSanityTest, OkStatus) {
  const Status status = Status::Ok();
  EXPECT_TRUE(status.ok());
  EXPECT_FALSE(status.IsNotFound());
  EXPECT_FALSE(status.IsCorruption());
  EXPECT_FALSE(status.IsIOError());
  EXPECT_FALSE(status.IsInvalidArgument());
  EXPECT_EQ(status.code(), StatusCode::kOk);
  EXPECT_TRUE(status.message().empty());
  EXPECT_EQ(status.ToString(), "OK");
}

TEST(StatusSanityTest, NotFoundStatus) {
  const Status status = Status::NotFound("key missing");
  EXPECT_FALSE(status.ok());
  EXPECT_TRUE(status.IsNotFound());
  EXPECT_FALSE(status.IsCorruption());
  EXPECT_FALSE(status.IsIOError());
  EXPECT_FALSE(status.IsInvalidArgument());
  EXPECT_EQ(status.code(), StatusCode::kNotFound);
  EXPECT_EQ(status.message(), "key missing");
  EXPECT_EQ(status.ToString(), "NotFound: key missing");
}

}  // namespace
}  // namespace lsm
