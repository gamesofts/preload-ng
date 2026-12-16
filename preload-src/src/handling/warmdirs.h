/* warmdirs.h - Read-only hot cache directory warming (e.g. Chromium/CEF/IDE caches)
 *
 * Pre-warms recently modified files in user-configured cache directories into
 * spare Linux page cache without persisting thousands of transient files into
 * preload.state. Reuses preload_readahead_budget() for mincore() cooldowns,
 * FIEMAP physical-block sorting, IOPRIO_CLASS_IDLE, and disk contention yield.
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#ifndef PRELOAD_WARMDIRS_H
#define PRELOAD_WARMDIRS_H

#include <stddef.h>
#include <stdint.h>
#include <glib.h>
#include "readahead.h"

/* Scan (infrequently) and gently warm cold files from configured conf->system.warmdirs
 * using at most remaining_io_budget_bytes of cold disk I/O and staying within 25% of
 * spare_ram_budget_kb (and conf->system.warmdirs_maxmb).
 * Returns number of cold files prefetched in this cycle. */
int preload_warmdirs_tick (int64_t spare_ram_budget_kb,
                           size_t remaining_io_budget_bytes,
                           preload_readahead_stats_t *out_stats);

/* Force a fresh directory scan on the next tick (e.g. after SIGHUP config reload). */
void preload_warmdirs_invalidate (void);

/* Release all in-memory warmdir structures on daemon shutdown or test cleanup. */
void preload_warmdirs_cleanup (void);

/* Returns current number of tracked hot files across configured warmdirs. */
uint32_t preload_warmdirs_file_count (void);

#endif /* PRELOAD_WARMDIRS_H */
