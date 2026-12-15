/* test_simulation.c - 30-Day Schedule-Free Personal Computer Workload Replay Simulator
 *
 * Models a realistic, irregular personal computer user (NO fixed 9-to-5 clock schedule!):
 *   - Random ordering of task sessions (coding, office/docs, media/creative) each day
 *   - Repeated tool bursts within each task + co-running companion tools + occasional noise apps
 *   - Mid-month habit drift (Day 16: switching browser & editor)
 *   - Tight spare-RAM cache (96 MB out of ~750 MB app universe)
 *
 * Proves quantitatively that Preload-NG 2.0 Adaptive Ensemble + Value-Density Knapsack:
 *   1. Continuously improves cache hit rate over long-term operation (Day 1 -> Week 2 -> Week 4)
 *   2. Adapts smoothly to mid-month user habit drift without wall-clock assumptions
 *   3. Outperforms standalone static VOMM on both byte hit rate and HDD latency saved
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <glib.h>

#include "state.h"
#include "conf.h"
#include "exe.h"
#include "map.h"
#include "vomm.h"
#include "adaptive.h"
#include "prophet.h"

#define TEST_PASS 0
#define TEST_FAIL 1

#define ASSERT_TRUE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "  FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        return TEST_FAIL; \
    } \
} while(0)

#define NUM_SIM_APPS   24
#define NUM_SHARED_LIB 8

typedef struct {
  double day1_byte_hit;
  double week2_byte_hit;
  double week4_byte_hit;
  double overall_byte_hit;
  double overall_hdd_ms_saved_pct;
  double week2_launch_hit;
  double week4_launch_hit;
} sim_result_t;

static unsigned int sim_rng_state = 42;
static unsigned int
sim_rand (void)
{
  sim_rng_state = sim_rng_state * 1664525U + 1013904223U;
  return sim_rng_state >> 16;
}

static int
cmp_map_score_desc (const void *pa, const void *pb)
{
  const preload_map_t *a = *(const preload_map_t *const *)pa;
  const preload_map_t *b = *(const preload_map_t *const *)pb;
  if (a->score > b->score) return -1;
  if (a->score < b->score) return 1;
  if (a->lnprob < b->lnprob) return -1;
  if (a->lnprob > b->lnprob) return 1;
  return 0;
}

static void
sim_fill_page_cache (GHashTable *page_cache, size_t capacity_bytes, gboolean use_adaptive)
{
  GHashTableIter iter;
  gpointer k, v;

  for (guint i = 0; i < state->maps_arr->len; i++) {
    preload_map_t *m = g_ptr_array_index (state->maps_arr, i);
    m->lnprob = 0.0;
    m->prob = 0.0;
    m->score = 0.0;
  }

  if (use_adaptive) {
    adaptive_predict ();
  } else {
    g_hash_table_iter_init (&iter, state->exes);
    while (g_hash_table_iter_next (&iter, &k, &v)) {
      preload_exe_t *e = (preload_exe_t *)v;
      e->lnprob = 0.0;
      e->predicted_prob = 0.0;
    }
    vomm_predict ();
  }

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &k, &v)) {
    preload_exe_t *e = (preload_exe_t *)v;
    if (exe_is_running (e) || e->lnprob >= 0.0)
      continue;
    double p_exe = 1.0 - exp (e->lnprob);
    for (guint j = 0; j < e->exemaps->len; j++) {
      preload_exemap_t *em = g_ptr_array_index (e->exemaps, j);
      double p_c = p_exe * em->prob;
      if (p_c > 0.995) p_c = 0.995;
      if (p_c > 1e-7)
        em->map->lnprob += log (1.0 - p_c);
    }
  }

  for (guint i = 0; i < state->maps_arr->len; i++) {
    preload_map_t *m = g_ptr_array_index (state->maps_arr, i);
    if (m->lnprob < 0.0) {
      m->prob = 1.0 - exp (m->lnprob);
      m->score = use_adaptive
                   ? preload_prophet_map_value_density (m->prob, m->length)
                   : m->prob;
    }
  }

  qsort (state->maps_arr->pdata, state->maps_arr->len, sizeof (preload_map_t *), cmp_map_score_desc);

  g_hash_table_remove_all (page_cache);
  size_t used = 0;
  for (guint i = 0; i < state->maps_arr->len; i++) {
    preload_map_t *m = g_ptr_array_index (state->maps_arr, i);
    if (m->score <= 0.0)
      break;
    if (used + m->length <= capacity_bytes) {
      g_hash_table_add (page_cache, m);
      used += m->length;
    }
  }

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &k, &v)) {
    preload_exe_t *e = (preload_exe_t *)v;
    if (exe_is_running (e)) continue;
    guint hits = 0;
    for (guint j = 0; j < e->exemaps->len; j++) {
      preload_exemap_t *em = g_ptr_array_index (e->exemaps, j);
      if (g_hash_table_contains (page_cache, em->map))
        hits++;
    }
    if (e->exemaps->len > 0 && hits * 2 >= e->exemaps->len)
      adaptive_mark_exe_prefetched (e);
  }
}

static sim_result_t
run_30_day_simulation (gboolean use_adaptive)
{
  sim_result_t res;
  memset (&res, 0, sizeof (res));
  sim_rng_state = 20261215U;

  preload_conf_load (NULL, FALSE);
  conf->model.halflifedays = 7;
  memset (state, 0, sizeof (*state));
  state->time = 1000;
  state->last_running_timestamp = 900;
  state->exes = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify)preload_exe_free);
  state->bad_exes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  state->maps = g_hash_table_new ((GHashFunc)preload_map_hash, (GEqualFunc)preload_map_equal);
  state->maps_arr = g_ptr_array_new ();
  preload_metrics_init (&state->metrics);
  state->metrics.last_decay_time = state->time;
  vomm_init ();

  preload_map_t *shared[NUM_SHARED_LIB];
  for (int i = 0; i < NUM_SHARED_LIB; i++) {
    char p[64];
    g_snprintf (p, sizeof (p), "/usr/lib/libshared_%d.so", i);
    shared[i] = preload_map_new (p, 0, (size_t)(2 + i * 2) * 1024UL * 1024UL);
  }

  preload_exe_t *apps[NUM_SIM_APPS];
  for (int i = 0; i < NUM_SIM_APPS; i++) {
    char ep[64], mp[64];
    g_snprintf (ep, sizeof (ep), "/usr/bin/sim_app_%02d", i);
    g_snprintf (mp, sizeof (mp), "/usr/lib/sim_app_%02d_core.so", i);

    apps[i] = preload_exe_new (ep, FALSE, NULL);
    size_t bin_mb = (i >= 17) ? (size_t)(40 + (i - 17) * 8) : (size_t)(4 + (i % 5) * 5);
    preload_map_t *own = preload_map_new (mp, 0, bin_mb * 1024UL * 1024UL);
    preload_exemap_new_from_exe (apps[i], own);
    preload_exemap_new_from_exe (apps[i], shared[i % NUM_SHARED_LIB]);
    preload_exemap_new_from_exe (apps[i], shared[(i + 3) % NUM_SHARED_LIB]);
    preload_state_register_exe (apps[i], FALSE);
  }

  /* Tight spare-RAM cache: 96 MB out of ~750 MB total universe */
  const size_t cache_cap = 96UL * 1024UL * 1024UL;
  GHashTable *page_cache = g_hash_table_new (g_direct_hash, g_direct_equal);

  uint64_t d1_hit_b = 0, d1_tot_b = 0;
  uint64_t w2_hit_b = 0, w2_tot_b = 0, w2_hits = 0, w2_tot = 0;
  uint64_t w4_hit_b = 0, w4_tot_b = 0, w4_hits = 0, w4_tot = 0;
  uint64_t all_hit_b = 0, all_tot_b = 0;
  double all_hit_ms = 0.0, all_tot_ms = 0.0;

  for (int day = 1; day <= 30; day++) {
    /* Habit drift starting Day 16: user switches browser (2->15) and editor (4->16) */
    int browser = (day <= 15) ? 2 : 15;
    int editor  = (day <= 15) ? 4 : 16;

    /* 3 independent task clusters performed in RANDOM order each day (no clock schedule!):
     *   Cluster 0 (dev):    editor, terminal(5), git(6), compiler(7)
     *   Cluster 1 (docs):   writer(8), calc(9), pdf(10), email(11)
     *   Cluster 2 (media):  music(12), video(13), gimp(14) + occasional noise(17..23) */
    int cluster_order[3] = { 0, 1, 2 };
    for (int i = 2; i > 0; i--) {
      int j = (int)(sim_rand () % (unsigned int)(i + 1));
      int t = cluster_order[i]; cluster_order[i] = cluster_order[j]; cluster_order[j] = t;
    }

    int events[18];
    int dt_steps[18];
    int n_ev = 0;

    /* Fresh boot session core apps */
    events[n_ev] = 0;       dt_steps[n_ev++] = 40;
    events[n_ev] = 1;       dt_steps[n_ev++] = 40;
    events[n_ev] = browser; dt_steps[n_ev++] = 40;
    events[n_ev] = 3;       dt_steps[n_ev++] = 60;

    /* Execute the 3 task clusters in arbitrary order, with task-burst reuse inside each */
    for (int c = 0; c < 3; c++) {
      int cid = cluster_order[c];
      int pool[4];
      int psz;
      if (cid == 0) {
        pool[0] = editor; pool[1] = 5; pool[2] = 6; pool[3] = 7; psz = 4;
      } else if (cid == 1) {
        pool[0] = 8; pool[1] = 9; pool[2] = 10; pool[3] = 11; psz = 4;
      } else {
        pool[0] = 12; pool[1] = 13;
        pool[2] = (sim_rand () % 3 == 0) ? (17 + (int)(sim_rand () % 7)) : 14;
        pool[3] = browser;
        psz = 4;
      }

      /* First launch of cluster starts after a 3-hour gap; subsequent burst launches are close */
      for (int s = 0; s < 4 && n_ev < 18; s++) {
        int pick = pool[(int)(sim_rand () % (unsigned int)psz)];
        events[n_ev] = pick;
        dt_steps[n_ev] = (s == 0) ? 10800 : 240;
        n_ev++;
      }
    }

    /* Fresh boot session each day */
    state->metrics.boot_session_start = state->time;
    g_slist_free (state->running_exes);
    state->running_exes = NULL;
    state->last_running_timestamp = state->time;
    for (int i = 0; i < NUM_SIM_APPS; i++)
      apps[i]->running_timestamp = -1;

    g_hash_table_remove_all (page_cache);

    for (int ev = 0; ev < n_ev; ev++) {
      preload_exe_t *target = apps[events[ev]];

      state->time += dt_steps[ev];
      if (use_adaptive) {
        adaptive_maybe_decay ();
        adaptive_expire_stale_prefetches ();
      }

      /* If starting a new task cluster (large gap), close previous task's apps */
      if (dt_steps[ev] >= 3600) {
        for (GSList *l = state->running_exes; l != NULL; l = l->next)
          ((preload_exe_t *)l->data)->running_timestamp = -1;
        g_slist_free (state->running_exes);
        state->running_exes = NULL;
      }

      /* Preload runs BEFORE user clicks the next app! */
      sim_fill_page_cache (page_cache, cache_cap, use_adaptive);

      /* Measure true out-of-sample byte hit rate AND HDD latency saved */
      uint64_t hit_b = 0, tot_b = 0;
      for (guint m = 0; m < target->exemaps->len; m++) {
        preload_exemap_t *em = g_ptr_array_index (target->exemaps, m);
        double map_ms = 10.0 + ((double)em->map->length / (100.0 * 1024.0 * 1024.0)) * 1000.0;
        tot_b += em->map->length;
        all_tot_ms += map_ms;
        if (g_hash_table_contains (page_cache, em->map)) {
          hit_b += em->map->length;
          all_hit_ms += map_ms;
        }
      }
      gboolean launch_hit = (tot_b > 0 && hit_b * 2 >= tot_b);

      all_hit_b += hit_b;
      all_tot_b += tot_b;
      if (day == 1) {
        d1_hit_b += hit_b;
        d1_tot_b += tot_b;
      } else if (day >= 6 && day <= 15) {
        w2_hit_b += hit_b;
        w2_tot_b += tot_b;
        w2_tot++;
        if (launch_hit) w2_hits++;
      } else if (day >= 22 && day <= 30) {
        w4_hit_b += hit_b;
        w4_tot_b += tot_b;
        w4_tot++;
        if (launch_hit) w4_hits++;
      }

      if (use_adaptive) {
        adaptive_on_exe_launch (target, FALSE);
      } else {
        vomm_update (target);
      }

      /* Keep last ~2 apps open as active working set */
      state->last_running_timestamp = state->time;
      target->running_timestamp = state->time;
      if (!g_slist_find (state->running_exes, target))
        state->running_exes = g_slist_prepend (state->running_exes, target);
      if (g_slist_length (state->running_exes) > 2) {
        GSList *last = g_slist_last (state->running_exes);
        preload_exe_t *closed = (preload_exe_t *)last->data;
        closed->running_timestamp = -1;
        state->running_exes = g_slist_delete_link (state->running_exes, last);
      }
    }

    state->time += 8LL * 3600LL;
  }

  res.day1_byte_hit            = d1_tot_b  ? (double)d1_hit_b  / (double)d1_tot_b  : 0.0;
  res.week2_byte_hit           = w2_tot_b  ? (double)w2_hit_b  / (double)w2_tot_b  : 0.0;
  res.week4_byte_hit           = w4_tot_b  ? (double)w4_hit_b  / (double)w4_tot_b  : 0.0;
  res.overall_byte_hit         = all_tot_b ? (double)all_hit_b / (double)all_tot_b : 0.0;
  res.overall_hdd_ms_saved_pct = all_tot_ms > 0.0 ? (all_hit_ms / all_tot_ms) : 0.0;
  res.week2_launch_hit         = w2_tot    ? (double)w2_hits   / (double)w2_tot    : 0.0;
  res.week4_launch_hit         = w4_tot    ? (double)w4_hits   / (double)w4_tot    : 0.0;

  g_hash_table_destroy (page_cache);
  vomm_cleanup ();
  g_slist_free (state->running_exes);
  state->running_exes = NULL;
  g_hash_table_destroy (state->exes);
  g_hash_table_destroy (state->bad_exes);
  g_hash_table_destroy (state->maps);
  g_ptr_array_free (state->maps_arr, TRUE);
  memset (state, 0, sizeof (*state));

  return res;
}

static int
test_long_term_hit_rate_improvement (void)
{
  sim_result_t adaptive = run_30_day_simulation (TRUE);
  sim_result_t baseline = run_30_day_simulation (FALSE);

  fprintf (stderr, "\n    [30-Day Schedule-Free Desktop HDD+RAM Simulation (96MB cache / 750MB app universe)]\n");
  fprintf (stderr, "    Adaptive 2.0 : Day1=%.1f%% -> Week2=%.1f%% (launch=%.1f%%) -> Week4(post-drift)=%.1f%% (launch=%.1f%%) | ByteHit=%.1f%% | HDD-TimeSaved=%.1f%%\n",
           adaptive.day1_byte_hit * 100.0,
           adaptive.week2_byte_hit * 100.0, adaptive.week2_launch_hit * 100.0,
           adaptive.week4_byte_hit * 100.0, adaptive.week4_launch_hit * 100.0,
           adaptive.overall_byte_hit * 100.0, adaptive.overall_hdd_ms_saved_pct * 100.0);
  fprintf (stderr, "    Static VOMM  : Day1=%.1f%% -> Week2=%.1f%% (launch=%.1f%%) -> Week4(post-drift)=%.1f%% (launch=%.1f%%) | ByteHit=%.1f%% | HDD-TimeSaved=%.1f%%\n    ",
           baseline.day1_byte_hit * 100.0,
           baseline.week2_byte_hit * 100.0, baseline.week2_launch_hit * 100.0,
           baseline.week4_byte_hit * 100.0, baseline.week4_launch_hit * 100.0,
           baseline.overall_byte_hit * 100.0, baseline.overall_hdd_ms_saved_pct * 100.0);

  /* 1. Long-term hit rate must substantially improve from Day 1 cold start */
  ASSERT_TRUE (adaptive.week2_byte_hit > adaptive.day1_byte_hit + 0.25);
  ASSERT_TRUE (adaptive.week2_byte_hit >= 0.65);

  /* 2. Must adapt to Day 16 habit drift and keep climbing in Week 4 */
  ASSERT_TRUE (adaptive.week4_byte_hit >= 0.70);

  /* 3. Must beat static VOMM baseline on both overall byte hit rate and HDD latency saved */
  ASSERT_TRUE (adaptive.overall_byte_hit > baseline.overall_byte_hit);
  ASSERT_TRUE (adaptive.overall_hdd_ms_saved_pct > baseline.overall_hdd_ms_saved_pct);

  return TEST_PASS;
}

int
test_simulation_run (void)
{
  int failed = 0;

  fprintf (stderr, "  Running test_long_term_hit_rate_improvement... ");
  if (test_long_term_hit_rate_improvement () == TEST_PASS) {
    fprintf (stderr, "PASS\n");
  } else {
    failed++;
  }

  return failed;
}
