/* state.h - Preload state declarations (orchestrator)
 *
 * Copyright (C) 2005,2008  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#ifndef STATE_H
#define STATE_H

#include <stdio.h>
#include <time.h>
#include <stdint.h>
#include <glib.h>
#include "proc.h"
#include "map.h"
#include "exe.h"
#include "markov.h"

/* Expert indices in the Adaptive Ensemble Predictor */
enum {
  PRELOAD_EXPERT_VOMM    = 0,  /* Bounded Suffix-Tree VOMM (PPM-C) */
  PRELOAD_EXPERT_COOCCUR = 1,  /* Sparse co-running working-set affinity */
  PRELOAD_EXPERT_BURST   = 2,  /* Short-term task burst & reuse-interval working set */
  PRELOAD_EXPERT_HABIT   = 3   /* Long-term aged frequency & runtime habit model */
};

/* Persistent & runtime learning telemetry */
typedef struct _preload_metrics_t
{
  /* Online Hedge meta-learner weights (sum to 1.0, persisted) */
  double expert_weights[PRELOAD_NUM_EXPERTS];
  double expert_ema_loss[PRELOAD_NUM_EXPERTS];

  /* Lifetime & rolling hit-rate telemetry (persisted) */
  uint64_t total_launches;
  uint64_t predicted_hits;           /* app launched while actively prefetched / top-predicted */
  uint64_t cache_hit_bytes;          /* bytes already resident in page cache at launch */
  uint64_t cache_total_bytes;        /* total known map bytes at launch */
  double ema_launch_hit_rate;        /* rolling EMA launch hit rate [0..1] */
  double ema_byte_hit_rate;          /* rolling EMA byte-level page cache hit rate [0..1] */

  /* Runtime session telemetry */
  uint64_t session_prefetched_bytes;
  uint64_t session_skipped_resident_bytes;
  uint64_t session_yielded_cycles;
  uint64_t current_resident_cache_bytes;
  uint32_t warmdirs_file_count;
  uint64_t warmdirs_warm_bytes;
  uint64_t warmdirs_prefetched_bytes;
  int64_t last_decay_time;           /* state->time of last global decay step */
  int64_t boot_session_start;        /* state->time when current session started */
  int64_t last_boottime_sec;         /* CLOCK_BOOTTIME seconds at last tick */
  int64_t last_save_wall_time;       /* wall-clock epoch seconds when state was last saved */
} preload_metrics_t;

/* preload_state_t: persistent state (the model) */
typedef struct _preload_state_t
{
  /* total seconds that preload has been running,
   * from the beginning of the persistent state. */
  int64_t time;

  /* maps applications known by preload, indexed by
   * exe name, to a preload_exe_t structure. */
  GHashTable *exes;

  /* set of applications that preload is not interested
   * in (e.g., too small). mapped value is the size. */
  GHashTable *bad_exes;

  /* set of maps used by known executables, indexed by
   * preload_map_t structures. */
  GHashTable *maps;

  /* runtime: */
  GSList *running_exes; /* set of exe structs currently running. */
  GPtrArray *maps_arr;  /* set of maps again, in a sortable array. */

  gint64 map_seq; /* increasing sequence of unique numbers to assign to maps. */
  gint64 exe_seq; /* increasing sequence of unique numbers to assign to exes. */

  int64_t last_running_timestamp;    /* last time we checked for processes running. */
  int64_t last_accounting_timestamp; /* last time we did accounting on running times, etc. */

  gboolean dirty;       /* whether new scan has been performed since last save */
  gboolean model_dirty; /* whether new scan has been performed but no model update yet */

  preload_memory_t memstat; /* system memory stats. */
  int64_t memstat_timestamp; /* last time we updated memory stats. */

  preload_metrics_t metrics; /* adaptive meta-learner weights & hit-rate telemetry */

} preload_state_t;

/* Global state singleton */
extern preload_state_t state[1];

/* State lifecycle */
void preload_state_load (const char *statefile);
void preload_state_save (const char *statefile);
void preload_state_dump_log (void);
void preload_state_print_stats (FILE *out);
void preload_state_run (const char *statefile);
void preload_state_free (void);

/* Initialize default metrics/expert weights */
void preload_metrics_init (preload_metrics_t *m);

#endif /* STATE_H */
