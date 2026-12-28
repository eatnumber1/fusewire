// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_HELLO_HELLO_H_
#define EXAMPLES_HELLO_HELLO_H_

// A file system with one file in it: the example of docs/tutorial.md.

#include <sys/stat.h>

#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "ringwork/co.h"

namespace hello {

// A file or directory of this file system.
struct HelloNode final {
  explicit HelloNode(const struct stat &st) : attr(st) {}
  const struct stat attr;
};

// A file or directory that a program has open.
struct HelloFile final {
  explicit HelloFile(std::string_view data) : text(data) {}
  const std::string text;
};

using Entry = fusewire::Entry<HelloNode>;
using Opened = fusewire::Opened<HelloFile>;

class Hello final {
 public:
  using Node = HelloNode;
  using OpenFile = HelloFile;
  using Header = fusewire::Header;

  Hello();

  // The node of the directory that the mount shows.
  absl_nonnull std::shared_ptr<HelloNode> root() const { return root_; }
  // What to answer the kernel's first message with.
  static absl::StatusOr<dcfs::InitChoice> Init(const dcfs::InitOffer &offer);

  co::Co<absl::StatusOr<Entry>> Lookup(const Header &header, HelloNode &parent,
                                       const dcfs::LookupRequest &request);
  static co::Co<absl::StatusOr<fusewire::AttrReply>> Getattr(
      const Header &header, HelloNode &node, HelloFile *absl_nullable file,
      const dcfs::GetattrRequest &request);

  static co::Co<absl::StatusOr<Opened>> Open(const Header &header,
                                             HelloNode &node,
                                             const dcfs::OpenRequest &request);
  static co::Co<absl::StatusOr<size_t>> Read(const Header &header,
                                             HelloFile &file,
                                             const dcfs::ReadRequest &request,
                                             std::span<char> out);

  static co::Co<absl::StatusOr<Opened>> Opendir(
      const Header &header, HelloNode &node,
      const dcfs::OpendirRequest &request);
  static co::Generator<fusewire::DirEntry> Readdir(
      const Header &header, HelloFile &file,
      const dcfs::ReaddirRequest &request);

 private:
  const absl_nonnull std::shared_ptr<HelloNode> root_;
  const absl_nonnull std::shared_ptr<HelloNode> greeting_;
};

// A misspelt method would be left out without a word.
static_assert(fusewire::ServesOnly<Hello>({"Lookup", "Getattr", "Open", "Read",
                                           "Opendir", "Readdir"}));

}  // namespace hello

#endif  // EXAMPLES_HELLO_HELLO_H_
