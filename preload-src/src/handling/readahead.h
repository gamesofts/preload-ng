/* readahead.h - Page-cache residency inspection and HDD-safe readahead
 *
 * Copyright (C) 2005,2008  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#ifndef READAHEAD_H
#define READAHEAD_H

#include <stddef.h>
#include <stdint.h>
#include <glib.h>
#include "map.h"

typedef struct _preload_readahead_stats_t
{
  int files_processed;              /* number of cold file ranges actually issued to disk */
  int files_skipped_resident;       /* number of ranges skipped because already in page cache */
  int files_probed_mincore;         /* number of ranges actually probed via mincore() this cycle */
  uint64_t prefetched_bytes;        /* cold bytes issued via readahead/fadvise */
  uint64_t already_resident_bytes;  /* bytes confirmed already resident in page cache */
  gboolean yielded_to_disk;         /* TRUE if stopped early due to foreground disk activity */
} preload_readahead_stats_t;

/* Measure how many bytes of [offset, offset+length) in path are currently
 * resident in the Linux page cache using mincore() (performs ZERO disk I/O).
 * Returns TRUE on success, FALSE if file cannot be inspected. */
gboolean preload_measure_residency (const char *path,
                                    size_t offset,
                                    size_t length,
                                    size_t *out_resident_bytes,
                                    size_t *out_total_bytes);

/* Resolve 64-bit physical disk offset via FS_IOC_FIEMAP (fallback FIBMAP -> inode). */
int64_t preload_resolve_disk_block (const char *path, size_t offset, gboolean use_inode,
                                    uint64_t *out_dev, uint64_t *out_ino, int64_t *out_mtime);

/* HDD-safe, residency-aware, disk-yielding, I/O-budgeted readahead.
 * Returns number of cold file ranges prefetched. */
int preload_readahead_budget (preload_map_t **files,
                              int file_count,
                              size_t io_budget_bytes,
                              preload_readahead_stats_t *out_stats);

/* Legacy wrapper using conf->system.iobudget. */
int preload_readahead (preload_map_t **files, int file_count);

#endif /* READAHEAD_H */
