# PS1 MMCE filesystem protocol

The authoritative **MFS1 1.0 (`0x0100`)** specification is maintained with the SDK:

- [Protocol specification](https://github.com/sd2psXtd/ps1-mmce/blob/main/doc/ps1-mmce-fs.md)
- [Implementation guide](https://github.com/sd2psXtd/ps1-mmce/blob/main/doc/impl.md)

This firmware implements that initial contract, including native 64-bit seek
offsets, positions and directory sizes. SDK and firmware must use the same
capability version and byte framing.

Device handlers are in `src/ps1/mmce/ps1_mmce_fs_commands.c`; storage operations and
typed public handles are in `src/ps1/mmce/ps1_mmce_fs.c`. The host regression test is
`misc/tests/mmce_fs_test.c`. See the SDK guide for Core 0/Core 1 ownership,
cancellation, confirmed write counts, close-error ownership and read recovery.
