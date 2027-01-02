// SPDX-License-Identifier: GPL-2.0-only
/* What ext4's ioctl writes to its caller's memory, for two commands. */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/fs.h>
#include <linux/capability.h>
#include <linux/time.h>
#include <linux/compat.h>
#include <linux/mount.h>
#include <linux/file.h>
#include <linux/quotaops.h>
#include <linux/random.h>
#include <linux/uaccess.h>
#include <linux/delay.h>
#include <linux/iversion.h>
#include <linux/fileattr.h>
#include <linux/uuid.h>
#include "ext4_jbd2.h"
#include "ext4.h"
#include <linux/fsmap.h>
#include "fsmap.h"
#include <trace/events/ext4.h>
/* clang-format on */

#include "caller_memory.h"

#undef lock_buffer
#define lock_buffer(buffer) ((void)ELSEWHERE)
#undef unlock_buffer
#define unlock_buffer(buffer) ((void)ELSEWHERE)
/* It fills the kernel's own copy of the label, not the caller's memory. */
#undef memtostr_pad
#define memtostr_pad(to, from) ((void)ELSEWHERE)

#include "ioctl.c"

/* The header of the kernel says `long`; each file system writes an int. */
OF_IOCTL(getversion_sets_an_int_ext4, ext4_ioctl, FS_IOC_GETVERSION,
         SETS(answer, arg, 4))
/* The label with a 0 after it, and not the 256 bytes of FSLABEL_MAX. */
OF_IOCTL(label_sets_17_ext4, ext4_ioctl, FS_IOC_GETFSLABEL,
         SETS(answer, arg, 17))
/* Each a little wrong, to see that the prover finds it. */
OF_IOCTL(getversion_sets_a_long_ext4, ext4_ioctl, FS_IOC_GETVERSION,
         SETS(answer, arg, 8))
OF_IOCTL(getversion_never_sets_it_ext4, ext4_ioctl, FS_IOC_GETVERSION,
         (answer != 0) & !copied.times)
OF_IOCTL(label_sets_16_ext4, ext4_ioctl, FS_IOC_GETFSLABEL,
         SETS(answer, arg, 16))
OF_IOCTL(label_never_sets_it_ext4, ext4_ioctl, FS_IOC_GETFSLABEL,
         (answer != 0) & !copied.times)
