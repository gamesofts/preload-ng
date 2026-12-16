/* prophet.c - Inference, value-density knapsack selection, and spare-RAM budgeter
 *
 * Copyright (C) 2005  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "prophet.h"
#include "log.h"
#include "conf.h"
#include "state.h"
#include "readahead.h"
#include "warmdirs.h"
#include "vomm.h"
#include "adaptive.h"
#include "exe.h"
#include "markov.h"

#include <math.h>

/* Legacy Markov bidding (used when prediction_algorithm = Markov) */
static void
markov_bid_for_exe (preload_markov_t *markov,
                    preload_exe_t *y,
                    int ystate,
                    double correlation)
{
  int mstate = markov->state;
  double p_state_change, p_y_runs_next, p_runs;

  if (!markov->weight[mstate][mstate] || !(markov->time_to_leave[mstate] > 1))
    return;

  p_state_change = 1.0 - exp (-conf->model.cycle * 1.5 / markov->time_to_leave[mstate]);
  p_y_runs_next = (double)(markov->weight[mstate][ystate] + markov->weight[mstate][3])
                / ((double)markov->weight[mstate][mstate] + 0.01);

  correlation = fabs (correlation);
  p_runs = correlation * p_state_change * p_y_runs_next;
  if (p_runs > 0.99) p_runs = 0.99;

  y->lnprob += log (1.0 - p_runs);
}

static void
markov_bid_in_exes (gpointer data, gpointer G_GNUC_UNUSED user_data)
{
  preload_markov_t *markov = (preload_markov_t *)data;
  double correlation;

  if (!markov->weight[markov->state][markov->state])
    return;

  correlation = conf->model.usecorrelation ? preload_markov_correlation (markov) : 1.0;

  if ((markov->state & 1) == 0)
    markov_bid_for_exe (markov, markov->a, 1, correlation);
  if ((markov->state & 2) == 0)
    markov_bid_for_exe (markov, markov->b, 2, correlation);
}

static void
map_zero_prob (preload_map_t *map, gpointer G_GNUC_UNUSED data)
{
  map->lnprob = 0.0;
  map->prob = 0.0;
  map->score = 0.0;
}

static void
exe_zero_prob (gpointer G_GNUC_UNUSED key, preload_exe_t *exe, gpointer G_GNUC_UNUSED data)
{
  exe->lnprob = 0.0;
  exe->predicted_prob = 0.0;
}

/*
 * Propagate executable probabilities to maps cleanly using learned exemap->prob:
 *
 *   P(M needed) = 1 - Π_{e not running, e uses M} (1 - P(e) * exemap->prob)
 *   lnprob(M)   = Σ log(1 - P(e) * exemap->prob)   (always <= 0)
 *
 * Unlike legacy preload, running exes do NOT corrupt lnprob with "+= 1".
 * Instead, mincore() in readahead.c checks actual RAM residency so shared libraries
 * already in RAM cost zero disk I/O while still scoring properly if evicted.
 */
static void
exemap_bid_in_maps (gpointer key, gpointer user_data)
{
  preload_exemap_t *exemap = (preload_exemap_t *)key;
  preload_exe_t *exe = (preload_exe_t *)user_data;

  if (!exemap || !exemap->map || !exe || exe_is_running (exe))
    return;

  if (exe->lnprob >= 0.0)
    return;

  double p_exe = 1.0 - exp (exe->lnprob);
  double p_map_given_exe = exemap->prob;
  if (p_map_given_exe <= 0.0)
    return;
  if (p_map_given_exe > 1.0)
    p_map_given_exe = 1.0;

  double p_contrib = p_exe * p_map_given_exe;
  if (p_contrib > 0.995)
    p_contrib = 0.995;
  if (p_contrib > 1e-7)
    exemap->map->lnprob += log (1.0 - p_contrib);
}

static void
bid_in_exe_exemaps (gpointer G_GNUC_UNUSED key, preload_exe_t *exe, gpointer G_GNUC_UNUSED data)
{
  if (!exe || exe_is_running (exe))
    return;
  preload_exe_foreach_exemap (exe, (GFunc)exemap_bid_in_maps, exe);
}

/*
 * HDD Value-Density Score (Fractional Knapsack for Spare RAM):
 *
 * On a spinning HDD, cold-reading a file costs ~10ms seek + size / (100 MB/s).
 * Dividing expected saved HDD time by size^0.7 strongly rewards small/medium shared
 * libraries, binaries, fonts, and caches (huge seek savings per MB of RAM) while
 * still allowing high-probability large libraries (like libxul.so) to be prefetched
 * whenever spare RAM permits.
 */
double
preload_prophet_map_value_density (double prob, size_t length)
{
  if (prob <= 0.0 || length == 0)
    return 0.0;

  /* Expected HDD cold-load latency saved in milliseconds: 10ms seek + 100 MB/s read */
  double expected_ms_saved = prob * (10.0 + ((double)length / (100.0 * 1024.0 * 1024.0)) * 1000.0);

  /* True fractional knapsack cost: megabytes of RAM spent (floor 64KB to avoid tiny-file noise).
   * Result is expected HDD latency saved per MB of RAM (ms / MB). */
  double eff_mb = fmax ((double)length, 65536.0) / (1024.0 * 1024.0);
  return expected_ms_saved / eff_mb;
}

static void
map_compute_score (preload_map_t *map, gpointer G_GNUC_UNUSED data)
{
  if (!map || map->lnprob >= 0.0) {
    if (map) {
      map->prob = 0.0;
      map->score = 0.0;
    }
    return;
  }
  map->prob = 1.0 - exp (map->lnprob);
  map->score = preload_prophet_map_value_density (map->prob, map->length);
}

/* Sort maps descending by value-density score (highest value-per-byte first) */
static int
map_score_compare (const preload_map_t **pa, const preload_map_t **pb)
{
  const preload_map_t *a = *pa, *b = *pb;
  if (a->score > b->score) return -1;
  if (a->score < b->score) return 1;
  /* Tie-break by higher probability (more negative lnprob) */
  if (a->lnprob < b->lnprob) return -1;
  if (a->lnprob > b->lnprob) return 1;
  return 0;
}

#define clamp_percent(v) ((v) > 100 ? 100 : (v) < -100 ? -100 : (v))
#define kb_ceil(v) ((int64_t)(((v) + 1023ULL) / 1024ULL))

/*
 * Spare-RAM Budget Calculation (returns KiB):
 *
 * Uses 64-bit /proc/meminfo stats + memory pressure brake:
 *  - Pauses immediately if memory PSI (some avg10) >= 10.0%
 *  - Enforces hard safety floor: MemAvailable must exceed memreserve (MB)
 *  - Scales cleanly with spare RAM (MemAvailable) up to maxcachepct % of MemTotal
 */
int64_t
preload_prophet_compute_mem_budget_kb (const preload_memory_t *memstat)
{
  int64_t memavail_kb;
  int64_t reserve_kb;
  int64_t max_cap_kb;

  if (!memstat || memstat->total <= 0)
    return 0;

  /* Safety brake 1: Pause under kernel memory pressure (PSI) */
  if (memstat->mem_psi_some10 >= 10.0) {
    g_debug ("[Prophet] Memory PSI high (avg10=%.1f%%), pausing prefetch",
             memstat->mem_psi_some10);
    return 0;
  }

  /* Safety brake 2: Absolute reserved RAM floor */
  reserve_kb = (int64_t)(conf->model.memreserve > 0 ? conf->model.memreserve : 256) * 1024LL;

  if (memstat->available > 0) {
    if (memstat->available <= reserve_kb)
      return 0;

    int64_t usable = memstat->available - reserve_kb;
    int64_t pct_total = clamp_percent (conf->model.memtotal);
    int64_t pct_free  = clamp_percent (conf->model.memfree);

    memavail_kb = (pct_total * (memstat->total / 100LL))
                + (pct_free  * (memstat->available / 100LL));

    /* Never exceed available RAM above absolute reserve */
    if (memavail_kb > usable)
      memavail_kb = usable;
  } else {
    /* Fallback for pre-3.14 kernels without MemAvailable */
    memavail_kb = (clamp_percent (conf->model.memtotal)  * (memstat->total   / 100LL))
                + (clamp_percent (conf->model.memfree)   * (memstat->free    / 100LL))
                + (clamp_percent (conf->model.memcached) * (memstat->cached  / 100LL))
                + (clamp_percent (conf->model.membuffers)* (memstat->buffers / 100LL));
  }

  /* Legacy additive cached/buffers if explicitly configured > 0 */
  if (memstat->available > 0) {
    if (conf->model.memcached > 0)
      memavail_kb += clamp_percent (conf->model.memcached) * (memstat->cached / 100LL);
    if (conf->model.membuffers > 0)
      memavail_kb += clamp_percent (conf->model.membuffers) * (memstat->buffers / 100LL);
  }

  if (memavail_kb < 0)
    memavail_kb = 0;

  /* Safety brake 3: Hard cap at maxcachepct % of total RAM */
  int64_t max_pct = conf->model.maxcachepct > 0 ? conf->model.maxcachepct : 75;
  if (max_pct > 90) max_pct = 90;
  max_cap_kb = (memstat->total * max_pct) / 100LL;
  if (memavail_kb > max_cap_kb)
    memavail_kb = max_cap_kb;

  /* Safety brake 4: If heavy dirty writeback is pending (> 15% of available), throttle back */
  if (memstat->available > 0 && (memstat->dirty + memstat->writeback) > (memstat->available / 6)) {
    memavail_kb /= 2;
  }

  return memavail_kb;
}

/* Mark executables that have at least one selected map as actively prefetched/warmed */
static void
mark_selected_exes_prefetched (GHashTable *selected_maps)
{
  GHashTableIter iter;
  gpointer key, value;

  if (!state->exes || !selected_maps || g_hash_table_size (selected_maps) == 0)
    return;

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)value;
    if (!exe || exe_is_running (exe) || exe->predicted_prob <= 1e-6 || !exe->exemaps)
      continue;

    guint matched = 0;
    for (guint i = 0; i < exe->exemaps->len; i++) {
      preload_exemap_t *em = g_ptr_array_index (exe->exemaps, i);
      if (em && em->map && g_hash_table_contains (selected_maps, em->map))
        matched++;
    }

    /* Consider exe prefetched if >= 40% of its maps are in the warm/selected cache set */
    if (exe->exemaps->len > 0 && matched * 5 >= exe->exemaps->len * 2) {
      adaptive_mark_exe_prefetched (exe);
    }
  }
}

void
preload_prophet_readahead (GPtrArray *maps_arr)
{
  preload_memory_t memstat;
  int64_t budget_kb;
  int64_t remaining_kb;
  int selected = 0;
  GHashTable *selected_set;
  preload_readahead_stats_t ra_stats;

  proc_get_memstat (&memstat);
  memcpy (&(state->memstat), &memstat, sizeof (memstat));
  state->memstat_timestamp = state->time;

  budget_kb = preload_prophet_compute_mem_budget_kb (&memstat);
  remaining_kb = budget_kb;

  if (budget_kb <= 0) {
    g_debug ("[Prophet] Spare RAM budget=%" G_GINT64_FORMAT " KiB; skipping readahead", budget_kb);
    return;
  }

  /* Adaptive per-cycle cold I/O budget: slightly faster during initial boot warm-up */
  size_t io_budget_mb = (conf->system.iobudget > 0) ? (size_t)conf->system.iobudget : 32;
  if (state->time - state->metrics.boot_session_start <= 300)
    io_budget_mb = io_budget_mb * 2;
  size_t io_budget_bytes = io_budget_mb * 1024UL * 1024UL;

  if (!maps_arr || maps_arr->len == 0) {
    if (conf->system.warmdirs && conf->system.warmdirs[0])
      preload_warmdirs_tick (budget_kb, io_budget_bytes, NULL);
    return;
  }

  selected_set = g_hash_table_new (g_direct_hash, g_direct_equal);

  while (selected < (int)maps_arr->len) {
    preload_map_t *map = g_ptr_array_index (maps_arr, selected);
    int64_t map_kb;

    if (!map || map->score <= 0.0 || map->lnprob >= 0.0)
      break;

    map_kb = kb_ceil (map->length);
    if (map_kb > remaining_kb) {
      /* Skip oversized map? Stop when remaining budget is nearly exhausted,
       * or break to keep top-N contiguous prefix for readahead. */
      break;
    }

    remaining_kb -= map_kb;
    g_hash_table_add (selected_set, map);
    selected++;
  }

  g_debug ("[Prophet] Spare RAM cache target: %" G_GINT64_FORMAT " MB, selected %d maps (%" G_GINT64_FORMAT " MB)",
           (gint64)(budget_kb / 1024), selected, (gint64)((budget_kb - remaining_kb) / 1024));

  memset (&ra_stats, 0, sizeof (ra_stats));
  if (selected > 0) {
    preload_readahead_budget ((preload_map_t **)maps_arr->pdata, selected, io_budget_bytes, &ra_stats);

    state->metrics.session_prefetched_bytes += ra_stats.prefetched_bytes;
    state->metrics.session_skipped_resident_bytes += (ra_stats.files_probed_mincore > 0)
                                                       ? ra_stats.already_resident_bytes : 0;
    state->metrics.current_resident_cache_bytes = ra_stats.already_resident_bytes + ra_stats.prefetched_bytes;
    if (ra_stats.yielded_to_disk)
      state->metrics.session_yielded_cycles++;

    mark_selected_exes_prefetched (selected_set);

    g_debug ("[Prophet] Readahead: %d cold extents (%.1f MB read), %d resident (%.1f MB warm, %d probed)%s",
             ra_stats.files_processed,
             (double)ra_stats.prefetched_bytes / (1024.0 * 1024.0),
             ra_stats.files_skipped_resident,
             (double)ra_stats.already_resident_bytes / (1024.0 * 1024.0),
             ra_stats.files_probed_mincore,
             ra_stats.yielded_to_disk ? " [YIELDED to foreground disk I/O]" : "");
  }

  /* Gently warm configured cache directories (e.g. Chromium/CEF/DingTalk caches)
   * using only leftover per-cycle I/O budget when foreground disk is idle. */
  if (!ra_stats.yielded_to_disk && conf->system.warmdirs && conf->system.warmdirs[0]) {
    size_t rem_io = (ra_stats.prefetched_bytes < io_budget_bytes)
                      ? (io_budget_bytes - (size_t)ra_stats.prefetched_bytes)
                      : 0;
    preload_warmdirs_tick (budget_kb, rem_io, NULL);
  }

  g_hash_table_destroy (selected_set);
}

void
preload_prophet_predict (gpointer data)
{
  preload_algo_t algo = preload_get_algorithm ();

  g_debug ("Running Prediction (algorithm: %s)...",
           conf->system.prediction_algorithm ? conf->system.prediction_algorithm : "Adaptive");

  /* Periodic exponential aging & stale prefetch expiration */
  adaptive_maybe_decay ();
  adaptive_expire_stale_prefetches ();

  /* Reset scores */
  g_hash_table_foreach (state->exes, (GHFunc)exe_zero_prob, data);
  g_ptr_array_foreach (state->maps_arr, (GFunc)map_zero_prob, data);

  if (algo == PRELOAD_ALGO_ADAPTIVE) {
    adaptive_predict ();
  } else if (algo == PRELOAD_ALGO_VOMM) {
    vomm_predict ();
  } else {
    preload_markov_foreach ((GFunc)markov_bid_in_exes, data);
  }

  /* Propagate exe probabilities to maps using learned exemap->prob */
  g_hash_table_foreach (state->exes, (GHFunc)bid_in_exe_exemaps, data);

  /* Score maps by HDD value density (expected ms saved per MB^0.7) */
  g_ptr_array_foreach (state->maps_arr, (GFunc)map_compute_score, data);

  /* Sort maps descending by value-density score */
  g_ptr_array_sort (state->maps_arr, (GCompareFunc)map_score_compare);

  /* Select within spare-RAM ceiling and prefetch only cold pages */
  preload_prophet_readahead (state->maps_arr);
}
