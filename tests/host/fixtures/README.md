# Fixtures for device_log_replay_test.c (ioswine 020, lane 07)

Trimmed verbatim excerpts from the 019 device round (task 053).
The test embeds the same lines as string literals and asserts the
failure signatures on them; these files are the checkable source
of those literals.

- `touch-019-selftest.txt`: the first two self-test taps (original lines 1–13).
- `touch-019-interactive.txt`: six lines from the interactive IPC trace
  (original lines 2, 9, 23, 24, 25 and 423), with NUL bytes stripped.

The wq_trampoline line (slot=0 wlh=0x50694c800 flags=0x464005
nevents=1) does NOT appear in the saved interactive log; it is
recorded separately in the test as a string literal.
