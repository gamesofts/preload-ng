/* exe.h - Executable and exemap declarations
 *
 * Copyright (C) 2005,2008  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#ifndef EXE_H
#define EXE_H

#include <stdint.h>
#include <time.h>
#include <glib.h>
#include "map.h"

#define PRELOAD_MAX_COOCCUR  32
#define PRELOAD_NUM_EXPERTS  4

/* Forward declarations */
typedef struct _preload_state_t preload_state_t;
typedef struct _preload_markov_t preload_markov_t;
typedef struct _preload_exe_t preload_exe_t;

/* preload_exemap_t: structure holding information
 * about a mapped section in an exe. */
typedef struct _preload_exemap_t
{
  preload_map_t *map;
  double prob; /* learned probability [0.0..1.0] that this map is actually used when exe runs. */
} preload_exemap_t;

/* Sparse co-occurrence edge: when owner exe is running, target exe tends to launch. */
typedef struct _preload_cooccur_t
{
  preload_exe_t *target;
  double weight; /* exponentially decayed co-launch count */
} preload_cooccur_t;

/* preload_exe_t: structure holding information
 * about an executable. */
struct _preload_exe_t
{
  char *path; /* absolute path of the executable. */
  time_t time; /* total time that this has been running, ever. */
  time_t update_time; /* last time it was probed. */
  GPtrArray *markovs; /* legacy markov chains (populated in Markov mode). */
  GPtrArray *exemaps; /* set of exemap structures. */

  /* Adaptive long-term & short-term learning features (persisted) */
  double launch_score;                         /* long-term exponentially decayed launch frequency */
  uint64_t launch_count;                       /* total observed launches */
  int64_t last_launch_time;                    /* state->time of last launch */
  double burst_score;                          /* short-term working-set burst heat (2h half-life) */
  double ema_reuse_interval;                   /* EMA of inter-launch reuse interval (seconds) */
  double boot_score;                           /* decayed launches during fresh boot/session start */

  /* Closed-loop feedback calibration (persisted) */
  double prefetch_hits;                        /* decayed count: launched while prefetched */
  double prefetch_misses;                      /* decayed count: prefetched but did not launch */
  uint64_t ino;                                /* binary inode for upgrade detection */
  int64_t mtime;                               /* binary mtime for upgrade detection */

  /* Sparse co-occurrence graph: exes that launched while this exe was running */
  GPtrArray *cooccurs;                         /* array of preload_cooccur_t* */

  /* runtime: */
  size_t size; /* sum of the size of the maps, in bytes. */
  time_t running_timestamp; /* last time it was running. */
  time_t change_timestamp; /* time started/stopped running. */
  int64_t maps_refresh_time; /* state->time when maps were last refreshed */
  double lnprob; /* log-probability of NOT being needed in next period (<= 0). */
  double predicted_prob; /* combined probability P(needed) in [0, 1) from last cycle */
  double expert_probs[PRELOAD_NUM_EXPERTS]; /* per-expert predictions from last cycle */
  gboolean was_prefetched; /* TRUE if prefetched in recent prediction window */
  int64_t prefetched_at; /* state->time when marked prefetched */
  gint64 seq; /* unique exe sequence number. */
};

/* Check if executable is currently running */
gboolean exe_is_running (preload_exe_t *exe);

/* Exe functions */
preload_exe_t * preload_exe_new (const char *path, gboolean running, GPtrArray *exemaps);
void preload_exe_free (preload_exe_t *exe);
preload_exemap_t * preload_exemap_new_from_exe (preload_exe_t *exe, preload_map_t *map);
void preload_exe_recalc_size (preload_exe_t *exe);

/* Merge newly discovered maps into an existing exe, updating exemap usage probabilities */
void preload_exe_merge_exemaps (preload_exe_t *exe, GPtrArray *fresh_exemaps);

/* Sparse co-occurrence management */
void preload_exe_record_cooccur (preload_exe_t *running_exe, preload_exe_t *launched_exe, double delta);
void preload_exe_forget_cooccur (preload_exe_t *removed_exe);

/* Apply exponential aging factor (0 < factor <= 1) to exe learning counters */
void preload_exe_apply_decay (preload_exe_t *exe, double factor);

/* Exemap functions */
preload_exemap_t * preload_exemap_new (preload_map_t *map);
void preload_exemap_free (gpointer data, gpointer user_data);
void preload_exe_foreach_exemap (preload_exe_t *exe, GFunc func, gpointer user_data);

/* Registration */
void preload_state_register_exe (preload_exe_t *exe, gboolean create_markovs);
void preload_state_unregister_exe (preload_exe_t *exe);

#endif /* EXE_H */
