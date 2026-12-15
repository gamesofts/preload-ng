/* map.h - Memory map declarations
 *
 * Copyright (C) 2005,2008  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#ifndef PRELOAD_HANDLING_MAP_H
#define PRELOAD_HANDLING_MAP_H

#include <stdint.h>
#include <time.h>
#include <glib.h>

/* Forward declaration */
typedef struct _preload_state_t preload_state_t;

/* preload_map_t: structure holding information
 * about a mapped section or read-only asset file range. */
typedef struct _preload_map_t
{
  char *path;              /* absolute path of the mapped file. */
  size_t offset;           /* in bytes. */
  size_t length;           /* in bytes. */
  time_t update_time;      /* last time it was probed. */

  /* File identity for upgrade/staleness detection */
  uint64_t dev;            /* st_dev */
  uint64_t ino;            /* st_ino */
  int64_t mtime;           /* st_mtime */

  /* runtime: */
  int refcount;            /* number of exes linking to this. */
  double lnprob;           /* log-probability of NOT being needed (<= 0). */
  double prob;             /* aggregated probability of being needed [0, 1). */
  double score;            /* HDD value-density score for knapsack selection. */
  gint64 seq;              /* unique map sequence number. */
  int64_t block;           /* 64-bit physical disk offset (FIEMAP/FIBMAP) or inode; -1 = unknown. */
  int priv;                /* for private local use of functions. */

  /* Page-cache residency & prefetch state */
  double resident_ratio;   /* last measured fraction [0.0, 1.0] resident via mincore() */
  int64_t last_prefetched; /* boottime sec when last prefetched */
  int64_t last_checked;    /* boottime sec when residency was last probed */
  gboolean is_open_file;   /* TRUE if discovered via /proc/<pid>/fd */
} preload_map_t;


/* Functions */

/* duplicates path */
preload_map_t * preload_map_new (const char *path, size_t offset, size_t length);
void preload_map_free (preload_map_t *map);
void preload_map_ref (preload_map_t *map);
void preload_map_unref (preload_map_t *map);
size_t preload_map_get_size (preload_map_t *map);
guint preload_map_hash (preload_map_t *map);
gboolean preload_map_equal (preload_map_t *a, preload_map_t *b);

#endif /* PRELOAD_HANDLING_MAP_H */
