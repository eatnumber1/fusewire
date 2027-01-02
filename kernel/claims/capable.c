// SPDX-License-Identifier: GPL-2.0-only
/* What the kernel answers if it is asked whether a task has a capability: a
 * claim for the prover of bedrock.
 */
/* With all headers of the source, as they have functions with BUG. */
#include <linux/audit.h>
#include <linux/bug.h>
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/export.h>
#include <linux/mm.h>
#include <linux/pid_namespace.h>
#include <linux/sched.h>
#include <linux/security.h>
#include <linux/syscalls.h>
#include <linux/uaccess.h>
#include <linux/user_namespace.h>

#include "caller_memory.h"

/* The task that asks, which notes that it used a capability. */
struct task_struct asks;
#undef current
#define current (&asks)
#undef current_cred
#define current_cred() ((const struct cred *)any_memory())
/* Owed by kernel/printk: it writes nothing to the caller's memory. */
#undef printk
#define printk(...) ((void)ELSEWHERE)
/* Nothing runs after it. Here the function that has it, ns_capable_common,
 * answers then, so that a claim about each answer is also about this.
 */
#undef BUG
#define BUG() return false

/* The claim of security_capable.c, which has to be asked for a capability that
 * there is.
 */
#define OF_CAPABLE                                                        \
  const struct cred *cred, struct user_namespace *spaces, int capability, \
      unsigned int options
int asks_modules(OF_CAPABLE);
int asks_modules(OF_CAPABLE) { return 0; }
GIVES_ONLY(asks_modules, (OF_CAPABLE), (OF_CAPABLE, int returned),
           cap_valid(capability))
#define security_capable(cred, spaces, capability, options) \
  asks_modules(cred, spaces, capability, options)

#include "capability.c"

/* The ways to ask it of the task itself. */
static __always_inline bool asks_by(unsigned int way,
                                    struct user_namespace *spaces,
                                    int capability) {
  switch (way) {
    case 0:
      return capable(capability);
    case 1:
      return ns_capable(spaces, capability);
    case 2:
      return ns_capable_noaudit(spaces, capability);
    default:
      return ns_capable_setid(spaces, capability);
  }
}
/* For any number, as each of them sees to it that there is such a capability.
 * The two after that are a little wrong, to see that the prover finds it.
 */
#define OF_ASKS unsigned int way, struct user_namespace *spaces, int capability
#define ASKS(name, holds) \
  OF_ANSWER(name, asks_by(way, spaces, capability), (OF_ASKS), holds)
ASKS(capable_copies_nothing, !copied.times & ((answer == 0) | (answer == 1)))
ASKS(capable_never_fails, !copied.times & (answer == 1))
ASKS(capable_always_fails, !copied.times & (answer == 0))
