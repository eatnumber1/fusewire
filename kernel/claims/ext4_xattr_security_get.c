// SPDX-License-Identifier: GPL-2.0-only
/* What ext4 answers for a security module's attribute. */
/* The order is that of the kernel. */
/* clang-format off */
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/security.h>
#include <linux/slab.h>
#include "ext4_jbd2.h"
#include "ext4.h"
/* clang-format on */

#include "ext4_xattr_handler.h"
#include "xattr_security.c"

OF_EXT4_HANDLER(ext4_xattr_security_get)
