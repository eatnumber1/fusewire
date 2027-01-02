// SPDX-License-Identifier: GPL-2.0-only
/* That ioctl(2) asks the handler of the file's table, and nobody else, for two
 * commands: claims for the prover of bedrock.
 */
#include <asm/ioctls.h>
#include <linux/buffer_head.h>
#include <linux/capability.h>
#include <linux/compat.h>
#include <linux/export.h>
#include <linux/falloc.h>
#include <linux/fiemap.h>
#include <linux/file.h>
#include <linux/fileattr.h>
#include <linux/fs.h>
#include <linux/fscrypt.h>
#include <linux/mm.h>
#include <linux/mount.h>
#include <linux/sched/signal.h>
#include <linux/security.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/writeback.h>

#include "caller_memory.h"

/* Stand-in for the unlocked_ioctl of the file's table. */
struct asked {
  unsigned int times;
  const struct file *file;
  unsigned int command;
  unsigned long arg;
  long answer;
} asked;
long any_answer(void);
long any_answer(void) { return 0; }
static long handles(struct file *file, unsigned int command, unsigned long arg);
static const struct file_operations the_table = {.unlocked_ioctl = handles};
/* What is called before and after the handler may change any memory but what
 * the claims know. Owed by fs/file.c: fdget gives an open file, with any of its
 * two bits, or none. Owed by who opens a file: nobody changes its f_op after
 * that.
 */
#define OF_MEANWHILE                                                   \
  unsigned int copies, unsigned long to, unsigned long size,           \
      unsigned long left, unsigned int times, const struct file *file, \
      unsigned int command, unsigned long arg, long answer
int meanwhile(OF_MEANWHILE);
int meanwhile(OF_MEANWHILE) { return 0; }
bool meanwhile_then(OF_MEANWHILE, int returned);
bool meanwhile_then(OF_MEANWHILE, int returned) {
  return (copied.times == copies) & (copied.to == to) & (copied.size == size) &
         (copied.left == left) & (asked.times == times) & (asked.file == file) &
         (asked.command == command) & (asked.arg == arg) &
         (asked.answer == answer);
}
#define MEANWHILE                                                           \
  meanwhile(copied.times, copied.to, copied.size, copied.left, asked.times, \
            asked.file, asked.command, asked.arg, asked.answer)
static noinline long handles(struct file *file, unsigned int command,
                             unsigned long arg) {
  asked.times++;
  asked.file = file;
  asked.command = command;
  asked.arg = arg;
  asked.answer = any_answer();
  (void)MEANWHILE;
  return asked.answer;
}
unsigned long any_word(void);
unsigned long any_word(void) { return 0; }
/* An open file is none of the notes of this claim. */
bool is_a_file(unsigned long returned);
bool is_a_file(unsigned long returned) {
  unsigned long file =
      returned & ~(unsigned long)(FDPUT_FPUT | FDPUT_POS_UNLOCK);

  return ((file != 0) | (returned == 0)) &
         are_apart(file, sizeof(struct file), &copied, sizeof(copied)) &
         are_apart(file, sizeof(struct file), &asked, sizeof(asked));
}
struct fd fdget(unsigned int fd) {
  (void)MEANWHILE;
  return (struct fd){any_word()};
}
void fput(struct file *file) { (void)MEANWHILE; }
#undef security_file_ioctl
#define security_file_ioctl(opened, command, arg) \
  ({                                              \
    int refuses = MEANWHILE;                      \
                                                  \
    (opened)->f_op = &the_table;                  \
    IS_ERROR(refuses) ? refuses : 0;              \
  })
/* A call through a pointer calls the function that the pointer is equal to. So
 * this is the same call, in a form in which the prover sees which one it is.
 */
#define unlocked_ioctl(file, command, arg) \
  unlocked_ioctl == handles ? handles(file, command, arg) : (long)MEANWHILE

/* An identity is no longer than 16 bytes (the claim below), so its copy
 * stays in the struct that is given to the caller.
 */
#undef memcpy
#define memcpy(to, from, size) ((void)MEANWHILE)

#include "ioctl.c"
#undef unlocked_ioctl

/* What ioctl(2) does of these two commands. Either it asks the handler of the
 * file's table once, with what it was given, and gives its answer, but for
 * ENOIOCTLCMD, which becomes ENOTTY. Or it asks nobody and gives an error. It
 * copies nothing itself.
 */
#define OF_WAY unsigned int fd, unsigned int command, unsigned long arg
bool is_one_of_the_two(OF_WAY);
bool is_one_of_the_two(OF_WAY) {
  return !copied.times && !asked.times &&
         (command == FS_IOC_GETVERSION || command == FS_IOC_GETFSLABEL);
}
#define OF_CALL(name, holds)                        \
  bool name(OF_WAY);                                \
  bool name(OF_WAY) {                               \
    long answer = __do_sys_ioctl(fd, command, arg); \
                                                    \
    (void)answer;                                   \
    return holds;                                   \
  }
#define AS_ASKED                                     \
  ((asked.command == command) & (asked.arg == arg) & \
   !((unsigned long)asked.file & (FDPUT_FPUT | FDPUT_POS_UNLOCK)))
OF_CALL(way_asks_the_handler_alone,
        !copied.times & (((asked.times == 1) & AS_ASKED &
                          (answer == ((int)asked.answer == -ENOIOCTLCMD
                                          ? -ENOTTY
                                          : (int)asked.answer))) |
                         (!asked.times & (answer != 0))))
/* Each a little wrong, to see that the prover finds it. */
OF_CALL(way_asks_nobody, (answer != 0) | !asked.times)
OF_CALL(way_gives_the_answer_as_it_is,
        !asked.times | (answer == (int)asked.answer))
OF_CALL(way_always_asks, asked.times == 1)

/* A command that the kernel answers for each file system. */
bool asks_for_the_uuid(OF_WAY);
bool asks_for_the_uuid(OF_WAY) {
  return !copied.times && !asked.times && command == FS_IOC_GETFSUUID;
}
OF_CALL(getfsuuid_sets_its_struct, SETS(answer, arg, 17))
/* Each a little wrong, to see that the prover finds it. */
OF_CALL(getfsuuid_sets_one_byte_less, SETS(answer, arg, 16))
OF_CALL(getfsuuid_never_sets_it, answer != 0)

/* What super_set_uuid stores, whatever it is given. */
#define OF_IDENTITY struct super_block *sb, const u8 *identity, unsigned int len
#define OF_SET(name, holds)            \
  bool name(OF_IDENTITY);              \
  bool name(OF_IDENTITY) {             \
    super_set_uuid(sb, identity, len); \
    return holds;                      \
  }
OF_SET(identity_has_at_most_16_bytes, sb->s_uuid_len <= 16)
/* Each a little wrong, to see that the prover finds it. */
OF_SET(identity_has_at_most_15_bytes, sb->s_uuid_len <= 15)
OF_SET(identity_is_as_long_as_was_said, sb->s_uuid_len == len)
/* These are wrong. */
#define IS_ASKED !are_apart((unsigned long)place, 1, &asked, sizeof(asked))
LEAVES_A_BYTE(fdget_of_ioctl_leaves_a_byte, fdget(0), IS_ASKED)
LEAVES_A_BYTE(handler_leaves_a_byte, handles(NULL, 0, 0), IS_ASKED)
