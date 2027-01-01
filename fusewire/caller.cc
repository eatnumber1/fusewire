// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "fusewire/caller.h"

#include <linux/capability.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "bedrock/capability_set.h"
#include "bedrock/credentials.h"
#include "bedrock/proc_status.h"
#include "bedrock/ret_check.h"
#include "bedrock/status.h"
#include "bedrock/syscalls.h"
#include "fusewire/proc_dir.h"

namespace fusewire {

using ::bedrock::CapabilitySet;
using ::bedrock::ProcCredentials;
using ::dcfs::ProcDir;

namespace {

// Which of `wanted` `proc`, the status of thread `pid`, shows for `uid`, the
// request's: the task's own, which are not the request's where a kernel caller
// overrides its credentials (nfsd's fsuid there is not its client's). They
// count only in the daemon's user namespace, taken to be the init one, where
// capable() and, for an inode of any ids, kernel/capability.c:
// capable_wrt_inode_uidgid (Linux v7.3-rc7) ask for them. The namespace is
// looked up only for a nonempty answer.
// Pinned: StatusFactsTest.AStatusShowsUidsGroupsAndCapabilities
// Pinned: SetidFactsTest.ANamespacedCapFsetidNeedsBothIdsMapped
absl::StatusOr<CapabilitySet> CapabilitiesShown(
    const ProcDir &proc_dir, const absl::StatusOr<ProcCredentials> &proc,
    pid_t pid, uid_t uid, CapabilitySet wanted) {
  RETURN_IF_ERROR(proc.status());
  if (proc->fsuid != uid) return CapabilitySet();
  CapabilitySet shown = CapabilitySet::FromKernel(
      proc->cap_effective.ToKernel() & wanted.ToKernel());
  if (shown.ToKernel() == 0) return shown;
  ASSIGN_OR_RETURN(bool shared, proc_dir.SharesMyUserNamespace(pid));
  if (!shared) return CapabilitySet();
  return shown;
}

// Whether `proc` shows that `uid`, the request's, lacks CAP_SYS_RESOURCE
// (CapabilitiesShown). Not where it shows another's credentials, or cannot be
// read (Credentials::lacks_cap_sys_resource).
bool IsShownWithoutCapSysResource(const ProcDir &proc_dir,
                                  const absl::StatusOr<ProcCredentials> &proc,
                                  pid_t pid, uid_t uid) {
  if (!proc.ok() || proc->fsuid != uid) return false;
  CapabilitySet wanted;
  wanted.Add(CAP_SYS_RESOURCE);
  absl::StatusOr<CapabilitySet> shown =
      CapabilitiesShown(proc_dir, proc, pid, uid, wanted);
  if (shown.ok()) return !shown->Has(CAP_SYS_RESOURCE);
  // Rate limited: one per request while it lasts.
  LOG_EVERY_N_SEC(WARNING, 60)
      << "pid " << pid << ": CAP_SYS_RESOURCE unverifiable (" << shown.status()
      << "); taken as held";
  return false;
}

// Whether `proc` shows CAP_FSETID for `uid` (CapabilitiesShown), as
// setattr_should_drop_suidgid's capable(CAP_FSETID) asks for it (fs/attr.c,
// Linux v7.3-rc7).
// Pinned: SetidFactsTest.AChangeClearsSetidBitsByTheCallersCapFsetid
absl::StatusOr<bool> CapFsetidShown(const ProcDir &proc_dir,
                                    const absl::StatusOr<ProcCredentials> &proc,
                                    pid_t pid, uid_t uid) {
  CapabilitySet fsetid;
  fsetid.Add(CAP_FSETID);
  ASSIGN_OR_RETURN(CapabilitySet shown,
                   CapabilitiesShown(proc_dir, proc, pid, uid, fsetid));
  return shown.Has(CAP_FSETID);
}

// Which of `wanted` `proc` shows for `uid` in a user namespace of its own,
// not the daemon's, that maps the inode's owner, and for any but CAP_FOWNER its
// group too: what fs/inode.c:inode_owner_or_capable and kernel/capability.c:
// capable_wrt_inode_uidgid (Linux v7.3-rc7) count beyond the init namespace's.
// None for a caller in the daemon's own namespace, whose answer comes from
// ReadCredentials() for a chmod, from CapFsetidShown for a chown or an access
// ACL's set, and from the kernel's FATTR_KILL_SUIDGID for a truncate or write.
// Pinned: SetidFactsTest.ANamespacedCapFownerNeedsTheOwnerMapped
// Pinned: SetidFactsTest.ANamespacedCapFsetidNeedsBothIdsMapped
absl::StatusOr<CapabilitySet> NamespacedCapabilitiesShownOver(
    const ProcDir &proc_dir, const absl::StatusOr<ProcCredentials> &proc,
    pid_t pid, uid_t uid, CapabilitySet wanted, uid_t file_uid,
    gid_t file_gid) {
  RETURN_IF_ERROR(proc.status());
  if (proc->fsuid != uid) return CapabilitySet();
  CapabilitySet shown = CapabilitySet::FromKernel(
      proc->cap_effective.ToKernel() & wanted.ToKernel());
  if (shown.ToKernel() == 0) return shown;
  ASSIGN_OR_RETURN(bool shared, proc_dir.SharesMyUserNamespace(pid));
  if (shared) return CapabilitySet();
  ASSIGN_OR_RETURN(bool maps_owner, proc_dir.MapsUid(pid, file_uid));
  if (!maps_owner) return CapabilitySet();
  ASSIGN_OR_RETURN(bool maps_group, proc_dir.MapsGid(pid, file_gid));
  if (maps_group) return shown;
  CapabilitySet of_the_owner_alone;
  if (shown.Has(CAP_FOWNER)) of_the_owner_alone.Add(CAP_FOWNER);
  return of_the_owner_alone;
}

absl::StatusOr<bool> NamespacedCapFsetidShownOver(
    const ProcDir &proc_dir, const absl::StatusOr<ProcCredentials> &proc,
    pid_t pid, uid_t uid, uid_t file_uid, gid_t file_gid) {
  CapabilitySet fsetid;
  fsetid.Add(CAP_FSETID);
  ASSIGN_OR_RETURN(CapabilitySet shown,
                   NamespacedCapabilitiesShownOver(proc_dir, proc, pid, uid,
                                                   fsetid, file_uid, file_gid));
  return shown.Has(CAP_FSETID);
}

}  // namespace

std::optional<pid_t> Caller::Pid() const {
  if (thread_ == 0) return std::nullopt;
  return static_cast<pid_t>(thread_);
}

const absl::StatusOr<ProcCredentials> &Caller::Shown(const ProcDir &proc,
                                                     pid_t pid) const {
  if (!shown_.has_value()) {
    shown_ = proc.ReadCredentials(pid);
  }
  return *shown_;
}

bedrock::Credentials Caller::ReadCredentialsShowing(const ProcDir &proc_dir,
                                                    bool root_too) const {
  bedrock::Credentials caller{.uid = uid_,
                              .gid = gid_,
                              .groups = {},
                              .umask = umask_,
                              .capabilities = {}};
  std::optional<pid_t> pid = Pid();
  if (!pid.has_value()) {
    caller.groups_unknown = true;
    // Rate limited: one per request while it lasts.
    LOG_EVERY_N_SEC(WARNING, 60) << "A caller outside dcfs's pid namespace: no "
                                    "supplementary groups known; using none";
    return caller;
  }
  // A caller that already exited has no /proc entry any more.
  const absl::StatusOr<ProcCredentials> &proc = Shown(proc_dir, *pid);
  if (proc.ok()) caller.groups = proc->groups;
  caller.groups_unknown = !proc.ok() || proc->fsuid != caller.uid;
  // Calls made for root keep every capability but CAP_SYS_RESOURCE, so nothing
  // asks for another, unless `root_too`.
  if (caller.uid == 0) {
    caller.lacks_cap_sys_resource =
        IsShownWithoutCapSysResource(proc_dir, proc, *pid, caller.uid);
  }
  absl::StatusOr<CapabilitySet> capabilities = CapabilitiesShown(
      proc_dir, proc, *pid, caller.uid,
      caller.uid == 0 && !root_too ? CapabilitySet()
                                   : bedrock::kEveryCapability);
  if (!capabilities.ok()) {
    // Rate limited: one per request while it lasts.
    LOG_EVERY_N_SEC(WARNING, 60)
        << "pid " << *pid << ": "
        << (proc.ok() ? "capabilities unverifiable ("
                      : "supplementary groups unreadable (")
        << capabilities.status() << "); using none";
    return caller;
  }
  caller.capabilities = *capabilities;
  return caller;
}

absl::Status Caller::ReadMemory(uint64_t address, std::span<char> out) const {
  std::optional<pid_t> pid = Pid();
  RET_CHECK(pid.has_value()) << "no thread to read: pid 0";
  absl::StatusOr<size_t> n =
      bedrock::syscalls::process_vm_readv(*pid, out, address);
  if (!n.ok() && bedrock::StatusToErrno(n.status()) == EFAULT) {
    return bedrock::OutOfRangeErrorBuilder()
           << "nothing readable at " << address << " in thread " << *pid
           << "'s memory";
  }
  RETURN_IF_ERROR(n.status());
  if (*n != out.size()) {
    return bedrock::OutOfRangeErrorBuilder()
           << "only " << *n << " of " << out.size() << " bytes readable at "
           << address << " in thread " << *pid << "'s memory";
  }
  return absl::OkStatus();
}

bool Caller::HasCapFsetid(const ProcDir &proc) const {
  return CapFsetid(proc, std::nullopt);
}

bool Caller::HasNamespacedCapFsetidOver(const ProcDir &proc, uid_t file_uid,
                                        gid_t file_gid) const {
  return CapFsetid(proc, Owners{.uid = file_uid, .gid = file_gid});
}

bool Caller::IsShownAProgram(const ProcDir &proc) const {
  std::optional<pid_t> pid = Pid();
  if (!pid.has_value()) return false;
  absl::StatusOr<bool> kernel_thread = proc.IsKernelThread(*pid);
  return kernel_thread.ok() && !*kernel_thread;
}

bool Caller::IsShownKilled(const ProcDir &proc) const {
  std::optional<pid_t> pid = Pid();
  // ReadCredentials() has logged this.
  if (!pid.has_value()) return false;
  absl::StatusOr<bool> killed = proc.HasADeadlySignal(*pid);
  if (killed.ok()) return *killed;
  // Rate limited: one per question while it lasts.
  LOG_EVERY_N_SEC(WARNING, 60)
      << "pid " << *pid << ": its signals are not shown (" << killed.status()
      << "); taken as not killed";
  return false;
}

bool Caller::IsShownWithout(const ProcDir &proc_dir, int capability,
                            uid_t file_uid, gid_t file_gid) const {
  std::optional<pid_t> pid = Pid();
  // ReadCredentials() has logged both of these.
  if (!pid.has_value()) return false;
  const absl::StatusOr<ProcCredentials> &proc = Shown(proc_dir, *pid);
  if (!proc.ok() || proc->fsuid != uid_) return false;
  CapabilitySet wanted;
  wanted.Add(capability);
  absl::StatusOr<CapabilitySet> shown =
      CapabilitiesShown(proc_dir, proc, *pid, uid_, wanted);
  if (shown.ok() && !shown->Has(capability)) {
    shown = NamespacedCapabilitiesShownOver(proc_dir, proc, *pid, uid_, wanted,
                                            file_uid, file_gid);
  }
  if (shown.ok() && shown->Has(capability)) return false;
  absl::StatusOr<bool> through_overlay =
      shown.ok() ? proc_dir.SeesAnIdmappedOverlay(*pid) : shown.status();
  if (through_overlay.ok()) return !*through_overlay;
  // Rate limited: one per request while it lasts.
  LOG_EVERY_N_SEC(WARNING, 60)
      << "pid " << *pid << ": capability " << capability << " unverifiable ("
      << through_overlay.status() << "); taken as held";
  return false;
}

bool Caller::IsShownWithoutAnywhere(const ProcDir &proc_dir,
                                    int capability) const {
  std::optional<pid_t> pid = Pid();
  // ReadCredentials() has logged both of these.
  if (!pid.has_value()) return false;
  const absl::StatusOr<ProcCredentials> &proc = Shown(proc_dir, *pid);
  return proc.ok() && proc->fsuid == uid_ &&
         !proc->cap_effective.Has(capability);
}

bool Caller::IsShownInAChownOfNobodyNew(const ProcDir &proc) const {
  std::optional<pid_t> pid = Pid();
  // ReadCredentials() has logged this.
  if (!pid.has_value()) return false;
  absl::StatusOr<bool> chown = proc.IsInAChownOfNobodyNew(*pid);
  if (chown.ok()) return *chown;
  // Rate limited: one per request while it lasts.
  LOG_EVERY_N_SEC(WARNING, 60)
      << "pid " << *pid << ": its system call is not shown (" << chown.status()
      << "); a chown of nobody new is taken for a write";
  return false;
}

CapabilitySet Caller::ModeCapabilitiesOver(const ProcDir &proc_dir,
                                           uid_t file_uid,
                                           gid_t file_gid) const {
  std::optional<pid_t> pid = Pid();
  // Calls made for uid 0 keep every capability. ReadCredentials() has logged a
  // caller without a pid.
  if (uid_ == 0 || !pid.has_value()) return {};
  CapabilitySet wanted;
  wanted.Add(CAP_FOWNER);
  wanted.Add(CAP_FSETID);
  absl::StatusOr<CapabilitySet> shown = NamespacedCapabilitiesShownOver(
      proc_dir, Shown(proc_dir, *pid), *pid, uid_, wanted, file_uid, file_gid);
  if (shown.ok()) return *std::move(shown);
  // Rate limited: one per request while it lasts.
  LOG_EVERY_N_SEC(WARNING, 60)
      << "pid " << *pid
      << ": the caller's capabilities over the file's owner are "
         "unverifiable ("
      << shown.status() << "); taken as absent";
  return {};
}

bool Caller::CapFsetid(const ProcDir &proc_dir,
                       std::optional<Owners> over) const {
  // The request carries no capabilities (its header has the ids and the
  // pid), so only /proc can vouch for CAP_FSETID; a kernel that sent its own
  // verdict would make this exact.
  std::optional<pid_t> pid = Pid();
  if (!pid.has_value()) {
    // Rate limited: one per request while it lasts.
    LOG_EVERY_N_SEC(WARNING, 60) << "A caller outside dcfs's pid namespace: "
                                    "CAP_FSETID unverifiable; taken as absent";
    return false;
  }
  const absl::StatusOr<ProcCredentials> &proc = Shown(proc_dir, *pid);
  absl::StatusOr<bool> shown =
      over.has_value() ? NamespacedCapFsetidShownOver(
                             proc_dir, proc, *pid, uid_, over->uid, over->gid)
                       : CapFsetidShown(proc_dir, proc, *pid, uid_);
  if (shown.ok()) return *shown;
  // Rate limited: one per request while it lasts.
  LOG_EVERY_N_SEC(WARNING, 60)
      << "pid " << *pid << ": CAP_FSETID unverifiable (" << shown.status()
      << "); taken as absent";
  return false;
}

}  // namespace fusewire
