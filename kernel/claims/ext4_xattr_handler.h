/* SPDX-License-Identifier: GPL-2.0-only */
/* What one of ext4's handlers of extended attributes answers, for the claims
 * about each. vfs_getxattr asks it (getxattr.c). After the headers of ext4, and
 * before the source of the handler, which has an xattr.h of its own.
 */
#ifndef CLAIMS_EXT4_XATTR_HANDLER_H
#define CLAIMS_EXT4_XATTR_HANDLER_H

/* None of this copies anything to the caller. */
#define NOTES_ARE_ANY
#include "caller_memory.h"
#include "xattr_value.h"

/* What ext4_xattr_get.c shows. */
int ext4_xattr_get(struct inode *inode, int name_index, const char *name,
                   void *buffer, size_t buffer_size);
int ext4_xattr_get(struct inode *inode, int name_index, const char *name,
                   void *buffer, size_t buffer_size) {
  return 0;
}
#define OF_EXT4                                                        \
  struct inode *inode, int name_index, const char *name, void *buffer, \
      size_t buffer_size
GIVES_VALUE(ext4_xattr_get, buffer, buffer_size, (OF_EXT4),
            (OF_EXT4, int returned))

#define OF_HANDLER                                            \
  const struct xattr_handler *handler, struct dentry *dentry, \
      struct inode *inode, const char *name, void *value, size_t size
#define OF_EXT4_HANDLER(get)                                              \
  GIVES_VALUE(get, value, size, (OF_HANDLER), (OF_HANDLER, int returned)) \
  OF_VALUE(get, size, (OF_HANDLER), (handler, dentry, inode, name, value, size))

#endif
