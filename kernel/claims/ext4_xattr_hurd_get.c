// SPDX-License-Identifier: GPL-2.0-only
/* What ext4 answers for an attribute of the Hurd's. */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/init.h>
#include <linux/string.h>
#include "ext4.h"
/* clang-format on */

#include "ext4_xattr_handler.h"
#include "xattr_hurd.c"

OF_EXT4_HANDLER(ext4_xattr_hurd_get)
