// SPDX-License-Identifier: GPL-2.0-only
/* What readlinkat writes to its caller's memory for a link whose inode could
 * not be read: claims for the prover of bedrock.
 */
#include <linux/export.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/namei.h>
#include <linux/poll.h>
#include <linux/stat.h>
#include <linux/time.h>
#include <linux/uaccess.h>

#include "caller_memory.h"

#define OF_LINK struct dentry *dentry, char __user *buffer, int count

#include "bad_inode.c"

#define LINK bad_inode_readlink(dentry, buffer, count)
OF_ANSWER(readlink_of_bad_inode_copies_nothing, LINK, (OF_LINK),
          !copied.times & (answer == -EIO))
/* Each a little wrong, to see that the prover finds it. */
OF_ANSWER(readlink_of_bad_inode_copies, LINK, (OF_LINK),
          (copied.times == 1) & (answer == -EIO))
OF_ANSWER(readlink_of_bad_inode_gives_an_empty_link, LINK, (OF_LINK),
          !copied.times & (answer == 0))
