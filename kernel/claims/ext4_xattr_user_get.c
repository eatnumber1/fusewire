// SPDX-License-Identifier: GPL-2.0-only
/* What ext4 answers for an attribute of a user's. */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/string.h>
#include <linux/fs.h>
#include "ext4_jbd2.h"
#include "ext4.h"
/* clang-format on */

#include "ext4_xattr_handler.h"
#include "xattr_user.c"

OF_EXT4_HANDLER(ext4_xattr_user_get)
