#pragma once

/* Playlists of disc images (CHANGE_DISC, ps1-mmce/doc/ps1-mmce-disc.md):
   text files (.m3u), one image per line, relative to the playlist or, with a
   leading slash, to the root. Empty lines and lines with # are left out.
   Core 0. */

#include <stdbool.h>
#include <stddef.h>

#include "ps1_mmce_fs.h"

bool ps1_mmce_fs_is_playlist(const char* path);
/* The physical path of image number (from 1) into out; RANGE: the list has
   fewer. */
ps1_mmce_fs_result_t ps1_mmce_fs_playlist_entry(const char* list, unsigned number, char* out, size_t size);
