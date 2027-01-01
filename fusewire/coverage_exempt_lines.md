<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Lines that no test can run

CI refuses a changed line or branch that no test runs, unless a row here has its
file, a part of its text and the reason. The text `(no coverage record)` stands
for a whole file that no measured program links. Write a `|` in a cell as `\|`.

## Exempt changed lines

| File | Text of the line | Reason |
|---|---|---|
| fusewire/ring_server.cc | TakeWaitingRequest(device, OwnFile::kNode | it fails only if the write to /dev/fuse does, as the kernel keeps the watched file; a seccomp filter that refuses it also refuses the reply to INIT, unless set later on all threads, for the rest of the test process |
| fusewire/ring_server.cc | TakeWaitingRequest(device_, OwnFile::kNode, NextNoOp()).ok()) ++asked | as the row above |
| fusewire/ring_server.cc | held != most && slot->AnswerNoOp() | a no-op more than the thread asked for comes only if the kernel gives it that of another thread, which asks at the same moment: nothing outside the kernel can order the two |
| fusewire/ring_server.cc | while (noops != 0 && MayGetMore(mine)) | as the row above: the thread runs out of no-ops only if other threads get all of them |
| fusewire/ring_server.cc | place >= co::Ring::kMostBuffers)) { | a ring has 16384 places, so the kernel would have to have that many requests at once at the queues of one thread; the other limit, that of a pool, is tested |
| fusewire/ring_threads.cc | ASSIGN_OR_RETURN(int count, PossibleCpus()); | it fails only if /sys/devices/system/cpu/possible cannot be read, which each Linux with a sysfs has for every user |
