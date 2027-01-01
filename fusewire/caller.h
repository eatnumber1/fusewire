// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
// Who sent a request, as far as its header and /proc show it.
#ifndef FUSEWIRE_CALLER_H_
#define FUSEWIRE_CALLER_H_

#include <sys/types.h>

#include <cstdint>
#include <optional>
#include <span>

#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "bedrock/capability_set.h"
#include "bedrock/credentials.h"
#include "bedrock/proc_status.h"
#include "fusewire/fuse_wire.h"
#include "fusewire/proc_dir.h"

namespace fusewire {

// The caller of a request. The kernel sends its filesystem uid and gid and its
// thread's id, and no more: the rest is what /proc shows of that thread, read
// through `proc`, the daemon's own. Ask before the reply, since the thread goes
// on then.
//
// /proc is read at the first question that needs it, and what it says of the
// thread's credentials is kept, so all the answers are of one read of one task,
// with no window in which its id could come to name another.
class Caller {
 public:
  // `umask` is the one that a MKNOD, MKDIR, CREATE or TMPFILE carries.
  explicit Caller(const dcfs::RequestHeader &header, mode_t umask = 0)
      : uid_(header.uid),
        gid_(header.gid),
        thread_(header.pid),
        umask_(umask) {}

  // The filesystem uid that the request came with, in the init user namespace.
  uid_t uid() const { return uid_; }
  // The thread that sent the request, or 0 for one in a pid namespace that the
  // daemon cannot see.
  uint32_t thread() const { return thread_; }

  // The caller's filesystem identity: the uid and gid of the request, the
  // umask, and the thread's supplementary groups and capabilities. If those
  // cannot be read (the caller already exited) or the request names no thread,
  // the result has none of them: never more than the caller has, at worst a
  // spurious EACCES for access granted only through one of them. It has none of
  // root's capabilities, but says whether root lacks CAP_SYS_RESOURCE: the
  // calls made for root keep the daemon's.
  bedrock::Credentials ReadCredentials(const dcfs::ProcDir &proc) const {
    return ReadCredentialsShowing(proc, /*root_too=*/false);
  }
  // The same with root's capabilities too, for an operation whose one check is
  // the caller's capability.
  bedrock::Credentials ReadCredentialsWithRootsCapabilities(
      const dcfs::ProcDir &proc) const {
    return ReadCredentialsShowing(proc, /*root_too=*/true);
  }

  // Whether the caller holds CAP_FSETID, as far as /proc can vouch for it: its
  // status file shows the capability for the request's uid, and its user
  // namespace is the daemon's (ProcDir::SharesMyUserNamespace, which needs
  // ptrace access to the caller). Anything else, unreadable included (logged),
  // is false: the safe side for what it decides, whether a write or a chown
  // removes setuid and setgid.
  bool HasCapFsetid(const dcfs::ProcDir &proc) const;

  // Whether the caller holds CAP_FSETID in a user namespace of its own, not the
  // daemon's, that maps an inode's owner `file_uid` and group `file_gid`: what
  // the kernel's capable_wrt_inode_uidgid counts beyond HasCapFsetid's
  // init-namespace capability. False for a caller in the daemon's namespace,
  // one outside its pid namespace, or an unreadable /proc (logged, the safe
  // side).
  bool HasNamespacedCapFsetidOver(const dcfs::ProcDir &proc, uid_t file_uid,
                                  gid_t file_gid) const;

  // CAP_FOWNER and CAP_FSETID, as far as the caller holds them in a user
  // namespace of its own, not the daemon's, that maps an inode's owner
  // `file_uid`, and for CAP_FSETID its group `file_gid`: for a chmod, what the
  // kernel counts beyond the capabilities of ReadCredentials. None where /proc
  // cannot say.
  bedrock::CapabilitySet ModeCapabilitiesOver(const dcfs::ProcDir &proc,
                                              uid_t file_uid,
                                              gid_t file_gid) const;

  // Whether `proc` shows that a thread of a program sent the request: no
  // kernel thread, as nfsd's are. False where it cannot say.
  bool IsShownAProgram(const dcfs::ProcDir &proc) const;

  // Whether `proc` shows that a signal ends the caller's program once the
  // request is answered (ProcDir::HasADeadlySignal): what tells a cancellation
  // that nobody waits behind from one by a signal that the program handles.
  // Each call reads /proc again. The kernel sends one INTERRUPT for a request,
  // at the first signal, so a deadly one that follows is seen only by asking.
  // Ask until the reply: the thread cannot leave its request before that. False
  // where `proc` cannot say, as for a caller outside the daemon's pid
  // namespace.
  // Pinned: KernelFactsFuseInterruptTest.ADeadlySignalAfterAHarmlessOneQueuesNothingNew
  bool IsShownKilled(const dcfs::ProcDir &proc) const;

  // Whether `proc` shows that the caller holds `capability` nowhere that counts
  // over an inode of owner `file_uid` and group `file_gid`: not in the daemon's
  // user namespace, nor in one of its own that maps them (for CAP_FOWNER, the
  // owner). False, unlike those above, wherever /proc does not show the
  // request's own credentials: a caller in another pid namespace, or a task
  // acting with others', as overlayfs does with its mounter's. False too where
  // the caller's mount table lists an overlayfs with an id map (Linux 7.3), or
  // cannot be read: such an overlayfs asks the caller about an owner it has
  // mapped, lets it through, and sends the caller's own task here, where the
  // inode's owner is another.
  bool IsShownWithout(const dcfs::ProcDir &proc, int capability, uid_t file_uid,
                      gid_t file_gid) const;

  // Whether `proc` shows that the caller's effective set lacks `capability`,
  // whatever user namespace it is of. False where /proc does not show the
  // request's own credentials, as for IsShownWithout.
  bool IsShownWithoutAnywhere(const dcfs::ProcDir &proc, int capability) const;

  // Whether `proc` shows that the request is of a chown(2), or one of its
  // family, that names neither an owner nor a group
  // (ProcDir::IsInAChownOfNobodyNew): what tells its SETATTR from the one that
  // the kernel sends before a write. False where `proc` cannot say (logged): a
  // caller outside the daemon's pid namespace, or one that a security module
  // hides.
  bool IsShownInAChownOfNobodyNew(const dcfs::ProcDir &proc) const;

  // Fills `out` from `address` in the memory of the caller's thread, with
  // process_vm_readv(2), which reads only what the thread may: for an ioctl
  // whose argument FUSE sends as a pointer alone. The thread waits for the
  // reply (fs/fuse/dev.c:request_wait_answer, Linux v7.3-rc7), so its memory is
  // the call's. OUT_OF_RANGE where it does not hold all of `out` there; else
  // the read's error (ESRCH, EPERM, ENOSYS). The request must name a thread.
  // Pinned: FuseShutdownFactsTest.TheServerGetsOnlyThePointerAndReadsTheFlagThere
  absl::Status ReadMemory(uint64_t address, std::span<char> out) const;

 private:
  // The thread, or none for the pid 0 the kernel sends for a caller outside the
  // pid namespace the daemon mounted in (fuse_request_init's pid_nr_ns,
  // fs/fuse/req.c, Linux v7.3-rc7), which names no process.
  // Pinned: KernelFactsFuseInterruptTest.ACallerOutsideTheServersPidNamespaceHasPidZero
  std::optional<pid_t> Pid() const;

  // What `proc` says of `pid`, the caller's thread, read at the first call and
  // kept.
  const absl::StatusOr<bedrock::ProcCredentials> &Shown(
      const dcfs::ProcDir &proc, pid_t pid) const;

  // ReadCredentials and ReadCredentialsWithRootsCapabilities: `root_too` reads
  // root's capabilities as well.
  bedrock::Credentials ReadCredentialsShowing(const dcfs::ProcDir &proc,
                                              bool root_too) const;

  // An owner and group of a file.
  struct Owners {
    uid_t uid = 0;
    gid_t gid = 0;
  };
  // HasCapFsetid, or with `over` set, the namespaced variant over those; the
  // one place either is logged.
  bool CapFsetid(const dcfs::ProcDir &proc, std::optional<Owners> over) const;

  uid_t uid_ = 0;
  gid_t gid_ = 0;
  uint32_t thread_ = 0;
  mode_t umask_ = 0;
  mutable std::optional<absl::StatusOr<bedrock::ProcCredentials>> shown_;
};

}  // namespace fusewire

#endif  // FUSEWIRE_CALLER_H_
