<!-- SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 -->
# Lines that no test can run

CI refuses a changed line or branch that no test runs, unless a row here has its
file, a part of its text and the reason. The text `(no coverage record)` stands
for a whole file that no measured program links. Write a `|` in a cell as `\|`.

## Exempt changed lines

| File | Text of the line | Reason |
|---|---|---|
| fusewire/ring_server.cc | TakeWaitingRequest(device, OwnFile::kNode | it fails only if the write to /dev/fuse does, as the kernel keeps the watched file; a seccomp filter that refuses it also refuses the reply to INIT, unless set later on all threads, for the rest of the test process |
