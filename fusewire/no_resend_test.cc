// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
//
// Nothing of fusewire, its examples included, sends FUSE_NOTIFY_RESEND, on
// which kernel/extract/end_unproved.txt rests for kernels without ed9c881f3b49.
//
// No proof: it is about every program built here, also those that no proof
// runs. So this reads the sources. A notification is a fuse_out_header whose
// `unique` is 0 and whose `error` is its code: this looks at each that is made,
// and at each name of a code. Bytes put together without either are not found.
// None tried.
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "absl/base/no_destructor.h"
#include "absl/base/nullability.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/status/status_matchers.h"
#include "absl/status/statusor.h"
#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "bedrock/span_of.h"
#include "bedrock/testonly/files.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"

namespace dcfs {
namespace {

using ::testing::ElementsAre;
using ::testing::Pair;

// What one source has of notifications.
struct Notifications {
  // The codes that it names, without FUSE_.
  absl::btree_set<std::string> codes = {};
  int headers = 0;  // the fuse_out_header that it makes
  int numbers = 0;  // the uses of the type of a code, as to make one of a number
};

// The paths that main was given.
std::vector<std::string> &Sources() {
  static absl::NoDestructor<std::vector<std::string>> sources;
  return *sources;
}

bool IsOfName(char c) {
  return absl::ascii_isalnum(static_cast<unsigned char>(c)) || c == '_';
}

Notifications NotificationsOf(std::string_view source) {
  Notifications found;
  while (!source.empty()) {
    size_t size = 0;
    while (size < source.size() && IsOfName(source[size])) ++size;
    std::string name = absl::AsciiStrToUpper(source.substr(0, size));
    source.remove_prefix(size == 0 ? 1 : size);
    if (name == "FUSE_NOTIFY_CODE") {
      ++found.numbers;
    } else if (name.starts_with("FUSE_") && absl::StrContains(name, "NOTIFY_") &&
               !name.ends_with("_IN") && !name.ends_with("_OUT")) {
      found.codes.insert(name.substr(name.find("NOTIFY_")));
    } else if (name == "FUSE_OUT_HEADER" && source.size() > 1 &&
               ((source[0] == ' ' && IsOfName(source[1])) ||
                source[0] == '{')) {
      ++found.headers;
    }
  }
  return found;
}

TEST(NoResendTest, FindsEachWayToNotify) {
  EXPECT_THAT(NotificationsOf("Notification(FUSE_NOTIFY_RESEND, body)").codes,
              ElementsAre("NOTIFY_RESEND"));
  // libfuse's
  EXPECT_THAT(NotificationsOf("fuse_lowlevel_notify_resend(se);").codes,
              ElementsAre("NOTIFY_RESEND"));
  EXPECT_EQ(NotificationsOf("static_cast<fuse_notify_code>(7)").numbers, 1);
  EXPECT_EQ(NotificationsOf("fuse_out_header h = {.error = 7};").headers, 1);
  EXPECT_EQ(NotificationsOf("Send(fuse_out_header{.error = 7});").headers, 1);
  EXPECT_EQ(NotificationsOf("sizeof(fuse_out_header)").headers, 0);
}

TEST(NoResendTest, NoSourceSendsIt) {
  absl::btree_set<std::string> codes;
  absl::btree_map<std::string, int> headers;
  absl::btree_map<std::string, int> numbers;
  int read = 0;
  for (const std::string &path : Sources()) {
    if ((!path.ends_with(".cc") && !path.ends_with(".h")) ||
        path.ends_with("/no_resend_test.cc")) {
      continue;
    }
    ++read;
    absl::StatusOr<std::string> source = bedrock::ReadFileToString(path);
    ASSERT_THAT(source, absl_testing::IsOk()) << path;
    Notifications found = NotificationsOf(*source);
    codes.merge(found.codes);
    if (found.headers > 0) headers[path] = found.headers;
    if (found.numbers > 0) numbers[path] = found.numbers;
  }
  EXPECT_GT(read, 100);
  EXPECT_THAT(codes, ElementsAre("NOTIFY_INVAL_ENTRY", "NOTIFY_INVAL_INODE",
                                 "NOTIFY_POLL", "NOTIFY_POLL_WAKEUP",
                                 "NOTIFY_REPLY", "NOTIFY_RETRIEVE"));
  // Each of these answers a request, is read from a reply, or has the code
  // that Notification is given or FUSE_NOTIFY_RETRIEVE.
  EXPECT_THAT(headers,
              ElementsAre(Pair("examples/loopback/guest/loopback_test.cc", 1),
                          Pair("fusewire/fuse_wire.cc", 3),
                          Pair("fusewire/guest/ring_connection_test.cc", 1),
                          Pair("fusewire/init_answer_test.cc", 1),
                          Pair("fusewire/ring_slot.cc", 1),
                          Pair("fusewire/ring_slot_test.cc", 1),
                          Pair("fusewire/testonly/fake_queue.h", 1)));
  // The parameter of Notification
  EXPECT_THAT(numbers, ElementsAre(Pair("fusewire/fuse_wire.cc", 1)));
}

}  // namespace
}  // namespace dcfs

int main(int argc, char *absl_nonnull *absl_nonnull argv) {
  testing::InitGoogleTest(&argc, argv);
  std::span<char *> all = dcfs::SpanOf(argv, static_cast<size_t>(argc));
  dcfs::Sources().assign(all.begin() + 1, all.end());
  return RUN_ALL_TESTS();
}
