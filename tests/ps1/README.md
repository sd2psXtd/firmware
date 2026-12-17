# PS1 and PS2 backend lifecycle regression tests

Run `sh tests/ps1/run_tests.sh` with a host C compiler. The runner enables
AddressSanitizer and UndefinedBehaviorSanitizer; no SDK checkout or hardware is
required. It uses the existing MCA host headers for common SDK declarations.

- `test_lifecycle.c` runs the production worker and existing enter/exit handshake
  with a mock transport. It checks repeated card switches, transitions to PS2,
  storage, DevLink and MX4SIO, profile changes, re-entry, and interrupted write
  commands. Storage tests preserve the saved MCA setting.
- `test_ps2_lifecycle.c` runs the PS2 worker through a truncated MMCEMAN
  selection and verifies backend shutdown and release when MX4SIO takes over.
- `test_pio.c` runs the production PIO backend with mocked hardware. It enforces
  the SDK's handler-before-enable invariant, both-edge IRQ cleanup, DAT/ACK
  release, temporary resource retention, and complete resource reclamation.
- `test_mode_switch.c` runs both production PIO backends against a shared mock
  registry, checking repeated resource handoffs, PS2 GPIO output guards, FIFO
  cancellation and deselect races, and the MMCEMAN first-byte preload.

These tests do not measure physical SIO timing. On-device checks should cover
ordinary card reads/writes, controller switching, repeated USB storage entry and
exit, PS1/PS2 switching, and both PIO and MCA sessions.
