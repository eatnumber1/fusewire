// SPDX-License-Identifier: GPL-2.0-only
/* Which ioctl the table of a file that is a directory has: claims for the
 * prover of bedrock. */
#include "dir.c"

bool ioctl_of_ext4_dir_operations(void);
bool ioctl_of_ext4_dir_operations(void) {
  return ext4_dir_operations.unlocked_ioctl == ext4_ioctl;
}
/* Each a little wrong, to see that the prover finds it. */
bool no_ioctl_of_ext4_dir_operations(void);
bool no_ioctl_of_ext4_dir_operations(void) {
  return ext4_dir_operations.unlocked_ioctl == NULL;
}
bool open_is_ioctl_of_ext4_dir_operations(void);
bool open_is_ioctl_of_ext4_dir_operations(void) {
  return ext4_dir_operations.unlocked_ioctl == (void *)ext4_dir_operations.open;
}
