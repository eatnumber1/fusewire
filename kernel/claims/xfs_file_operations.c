// SPDX-License-Identifier: GPL-2.0-only
/* Which ioctl the table of a file has: claims for the prover of bedrock. */
#include "xfs_file.c"

bool ioctl_of_xfs_file_operations(void);
bool ioctl_of_xfs_file_operations(void) {
  return xfs_file_operations.unlocked_ioctl == xfs_file_ioctl;
}
bool ioctl_of_xfs_dir_file_operations(void);
bool ioctl_of_xfs_dir_file_operations(void) {
  return xfs_dir_file_operations.unlocked_ioctl == xfs_file_ioctl;
}
/* Each a little wrong, to see that the prover finds it. */
bool no_ioctl_of_xfs_file_operations(void);
bool no_ioctl_of_xfs_file_operations(void) {
  return xfs_file_operations.unlocked_ioctl == NULL;
}
bool open_is_ioctl_of_xfs_file_operations(void);
bool open_is_ioctl_of_xfs_file_operations(void) {
  return xfs_file_operations.unlocked_ioctl == (void *)xfs_file_operations.open;
}
bool no_ioctl_of_xfs_dir_file_operations(void);
bool no_ioctl_of_xfs_dir_file_operations(void) {
  return xfs_dir_file_operations.unlocked_ioctl == NULL;
}
bool open_is_ioctl_of_xfs_dir_file_operations(void);
bool open_is_ioctl_of_xfs_dir_file_operations(void) {
  return xfs_dir_file_operations.unlocked_ioctl ==
         (void *)xfs_dir_file_operations.open;
}
