# PS1 MMCE filesystem protocol

The authoritative **MFS1 1.0 (`0x0100`)** specification is maintained with the SDK
([ps1-mmce](https://github.com/sd2psXtd/ps1-mmce)):

- [Protocol specification](https://github.com/sd2psXtd/ps1-mmce/blob/main/doc/ps1-mmce-fs.md)
- [Implementation guide](https://github.com/sd2psXtd/ps1-mmce/blob/main/doc/impl.md)
- [Control commands](https://github.com/sd2psXtd/ps1-mmce/blob/main/doc/ps1-mmce-control.md)

This firmware implements that contract, including native 64-bit seek
offsets, positions and directory sizes. SDK and firmware must use the same
capability version and byte framing.

## What the firmware implements

| Part | Commands | Status |
|---|---|---|
| Core filesystem | `00`–`0E` | Stable |
| Close all handles (CLOSE_ALL) | `0F` | Stable, optional for clients |
| Positionless read (READ_AT) | `14` | Stable, optional for clients |
| Fast ACK request | reserved header byte `A5` | Stable, optional for clients |
| Disc images | `10`–`13`, `15`–`17` | **Experimental** |
| Disc sectors without /ACK ([READ_SECTORS_BURST](ps1-mmce-burst.md)) | `18`, `1A` | **Experimental**, not in the SDK |
| Sectors of the disc from a blob (SET_DISC_OVERLAY, SDK document `ps1-mmce-disc.md`) | `19` | **Experimental** |
| Games on several discs: `.m3u` playlists for OPEN_DISC, CHANGE_DISC (SDK document `ps1-mmce-disc.md`) | `1B` | **Experimental** |

The disc commands (OPEN_DISC, GET_TOC, READ_SECTORS, CLOSE_DISC, GET_SUBQ,
OPEN_DISC_BLOB, GET_SUBQ_AT) mount a single-file `.mmcd` image and serve its
sectors, table of contents, subchannel Q overrides and tagged blobs. They are
part of protocol 1.0 but not covered by its compatibility promise: they may
change in a 1.x release, including incompatibly. See the SDK documents
`ps1-mmce-disc.md` and `ps1-mmce-image.md`. CUE/BIN sets are not mounted; the
host tool in the SDK (`tools/mmce_disc.py`) packs them into an image.

## Active memory card images

The firmware leaves coordination of the active memory card image to the MMCE
client. Switch away from the image before writing to it, truncating it, or
renaming or removing it or its parent directories. The console can still write
to the active image while an MMCE client reads it, so switch away before taking
a consistent copy.

## Card switches

A memory card or channel switch (buttons, controller combo, or the MMCE switch
and game ID commands) keeps the client's open files, directories and mounted
disc. A transfer in progress at the switch fails; an interrupted read rewinds
to where it started, so the client can retry it. Leaving PS1 mode closes all
handles.

A console reset does not restart the card either, so handles stay open after
it. A client can send CLOSE_ALL (`0F`) when it starts, to release whatever an
earlier program left open.

## Source

All in `src/ps1/mmce/`. Core 1 talks to the console: `ps1_mmce_fs_commands.c` (files,
directories, routing of command `28`), `ps1_mmce_fs_disc_commands.c` (disc images) and
`ps1_mmce_fs_wire.c` (bytes of a selection, the session between transfers). Core 0 does
the storage work: `ps1_mmce_fs.c` (handles, files, directories), `ps1_mmce_fs_views.c`
(blob views), `ps1_mmce_fs_disc_ops.c` (operations on the mounted disc) and
`ps1_mmce_fs_disc.c` with `_overlay.c`, `_burst.c`, `_playlist.c` and `_sound.c` (the image
itself). The host test for the disc
image and blob views is `tests/ps1/mmce_image/run.sh` (it needs the SDK's
`tools/mmce_disc.py`). See the SDK guide for Core 0/Core 1 ownership,
cancellation, confirmed write counts, close-error ownership and read recovery.
