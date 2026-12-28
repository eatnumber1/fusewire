// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#ifndef EXAMPLES_HELLO_HELLO_H_
#define EXAMPLES_HELLO_HELLO_H_

// A file system with one file in it: the example of docs/tutorial.md.

#include <cstddef>
#include <memory>
#include <span>

#include "absl/base/nullability.h"
#include "absl/status/statusor.h"
#include "examples/hello/read_only_file_system.h"
#include "fusewire/file_system.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/init_choice.h"
#include "fusewire/kernel_holds.h"
#include "ringwork/co.h"

namespace hello {

class Hello final : public ReadOnlyFileSystem {
 public:
  Hello();

  // The node of the directory that the mount shows.
  absl_nonnull std::shared_ptr<fusewire::Node> root() const { return root_; }
  // What to answer the kernel's first message with.
  static absl::StatusOr<dcfs::InitChoice> Init(const dcfs::InitOffer &offer);

  co::Co<absl::StatusOr<fusewire::Entry>> Lookup(
      const Header &header, fusewire::Node &parent,
      const dcfs::LookupRequest &request) override;
  co::Co<absl::StatusOr<fusewire::AttrReply>> Getattr(
      const Header &header, fusewire::Node &node,
      fusewire::OpenFile *absl_nullable file,
      const dcfs::GetattrRequest &request) override;

  co::Co<absl::StatusOr<fusewire::Opened>> Open(
      const Header &header, fusewire::Node &node,
      const dcfs::OpenRequest &request) override;
  co::Co<absl::StatusOr<size_t>> Read(const Header &header,
                                      fusewire::OpenFile &file,
                                      const dcfs::ReadRequest &request,
                                      std::span<char> out) override;

  co::Co<absl::StatusOr<fusewire::Opened>> Opendir(
      const Header &header, fusewire::Node &node,
      const dcfs::OpendirRequest &request) override;
  co::Generator<fusewire::DirEntry> Readdir(
      const Header &header, fusewire::OpenFile &file,
      const dcfs::ReaddirRequest &request) override;

 private:
  const absl_nonnull std::shared_ptr<fusewire::Node> root_;
  const absl_nonnull std::shared_ptr<fusewire::Node> greeting_;
};

}  // namespace hello

#endif  // EXAMPLES_HELLO_HELLO_H_
