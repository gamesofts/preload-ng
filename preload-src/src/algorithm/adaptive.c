/* adaptive.c - Multi-Expert Adaptive Ensemble Predictor & Online Feedback Learner
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "adaptive.h"
#include "vomm.h"
#include "readahead.h"
#include "conf.h"
#include "log.h"

#include <math.h>

/* Learning rate for Hedge / multiplicative weights meta-learner */
#define HEDGE_LEARNING_RATE     0.12
/* Minimum weight floor so every expert keeps exploring and can recover on habit drift */
#define HEDGE_MIN_WEIGHT        0.06
/* Short-term working-set burst half-life (2 hours of active time) */
#define BURST_HALFLIFE_SECONDS  7200.0
/* Fresh boot/session cold-start window (10 minutes after daemon start) */
#define BOOT_PHASE_SECONDS      600
/* Window (4h active time) before an unlaunched prefetched app counts as a gentle false positive */
#define PREFETCH_EXPIRE_SECONDS 14400
/* EMA smoothing factor for rolling hit-rate telemetry */
#define METRICS_EMA_ALPHA       0.05
/* Minimum elapsed active seconds before running a global decay pass */
#define DECAY_INTERVAL_SECONDS  3600
/* Cap synchronous mincore() probes per app launch so large apps never stall main loop */
#define MAX_LAUNCH_RESIDENCY_PROBES 48
#define LARGE_MAP_PRIORITY_BYTES     (256UL * 1024UL)

const char *
adaptive_expert_name (int idx)
{
  switch (idx) {
    case PRELOAD_EXPERT_VOMM:    return "VOMM-Sequence";
    case PRELOAD_EXPERT_COOCCUR: return "Co-Occurrence";
    case PRELOAD_EXPERT_BURST:   return "Session-Burst";
    case PRELOAD_EXPERT_HABIT:   return "LongTerm-Habit";
    default:                     return "Unknown";
  }
}

void
adaptive_init_metrics (preload_metrics_t *m)
{
  if (!m) return;
  memset (m, 0, sizeof (*m));
  m->expert_weights[PRELOAD_EXPERT_VOMM]    = 0.25;
  m->expert_weights[PRELOAD_EXPERT_COOCCUR] = 0.25;
  m->expert_weights[PRELOAD_EXPERT_BURST]   = 0.25;
  m->expert_weights[PRELOAD_EXPERT_HABIT]   = 0.25;
}

static gboolean
in_boot_phase (void)
{
  int64_t since_start = state->time - state->metrics.boot_session_start;
  return since_start >= 0 && since_start <= BOOT_PHASE_SECONDS;
}

/* Compute exact continuous-time decayed short-term burst heat for exe at state->time */
static double
exe_current_burst_heat (const preload_exe_t *exe)
{
  if (!exe || exe->burst_score <= 0.0 || exe->last_launch_time <= 0)
    return 0.0;
  if (state->time <= exe->last_launch_time)
    return exe->burst_score;
  double dt = (double)(state->time - exe->last_launch_time);
  return exe->burst_score * pow (0.5, dt / BURST_HALFLIFE_SECONDS);
}

static void
normalize_expert_weights (preload_metrics_t *m)
{
  double sum = 0.0;
  int k;

  for (k = 0; k < PRELOAD_NUM_EXPERTS; k++) {
    if (!isfinite (m->expert_weights[k]) || m->expert_weights[k] < HEDGE_MIN_WEIGHT)
      m->expert_weights[k] = HEDGE_MIN_WEIGHT;
    sum += m->expert_weights[k];
  }

  if (sum <= 0.0) {
    adaptive_init_metrics (m);
    return;
  }

  for (k = 0; k < PRELOAD_NUM_EXPERTS; k++)
    m->expert_weights[k] /= sum;
}

/* Measure actual page-cache residency of an exe's maps at launch time via mincore().
 * Bounded to MAX_LAUNCH_RESIDENCY_PROBES maps (prioritizing large maps >= 256KB)
 * so launching 1000-map apps never stalls the event loop or netlink reader. */
static void
measure_exe_launch_residency (preload_exe_t *exe, uint64_t *out_hit_bytes, uint64_t *out_total_bytes)
{
  uint64_t hit = 0, total = 0;
  guint len;
  guint probed = 0;

  if (!exe || !exe->exemaps || exe->exemaps->len == 0) {
    *out_hit_bytes = 0;
    *out_total_bytes = 0;
    return;
  }

  len = exe->exemaps->len;

  if (len <= MAX_LAUNCH_RESIDENCY_PROBES) {
    for (guint i = 0; i < len; i++) {
      preload_exemap_t *em = g_ptr_array_index (exe->exemaps, i);
      size_t res = 0, tot = 0;
      if (!em || !em->map || !em->map->path)
        continue;
      if (preload_measure_residency (em->map->path, em->map->offset, em->map->length, &res, &tot)) {
        hit += res;
        total += tot;
      }
    }
  } else {
    /* Pass 1: probe large maps (>= 256KB) which dominate real launch I/O */
    guint large_cap = (MAX_LAUNCH_RESIDENCY_PROBES * 3) / 4;
    guint stride = (len + MAX_LAUNCH_RESIDENCY_PROBES - 1) / MAX_LAUNCH_RESIDENCY_PROBES;

    for (guint i = 0; i < len && probed < large_cap; i++) {
      preload_exemap_t *em = g_ptr_array_index (exe->exemaps, i);
      size_t res = 0, tot = 0;
      if (!em || !em->map || !em->map->path || em->map->length < LARGE_MAP_PRIORITY_BYTES)
        continue;
      if (preload_measure_residency (em->map->path, em->map->offset, em->map->length, &res, &tot)) {
        hit += res;
        total += tot;
        probed++;
      }
    }

    /* Pass 2: strided sample across smaller maps for remaining probe budget */
    for (guint i = 0; i < len && probed < MAX_LAUNCH_RESIDENCY_PROBES; i += stride) {
      preload_exemap_t *em = g_ptr_array_index (exe->exemaps, i);
      size_t res = 0, tot = 0;
      if (!em || !em->map || !em->map->path || em->map->length >= LARGE_MAP_PRIORITY_BYTES)
        continue;
      if (preload_measure_residency (em->map->path, em->map->offset, em->map->length, &res, &tot)) {
        hit += res;
        total += tot;
        probed++;
      }
    }
  }

  *out_hit_bytes = hit;
  *out_total_bytes = total;
}

/* Update online Hedge meta-learner weights based on out-of-sample launch event. */
static void
update_hedge_weights (preload_exe_t *launched_exe)
{
  preload_metrics_t *m = &state->metrics;
  double losses[PRELOAD_NUM_EXPERTS];
  double min_loss = 1e30;
  gboolean any_nonzero = FALSE;
  int k;

  for (k = 0; k < PRELOAD_NUM_EXPERTS; k++) {
    double p = launched_exe->expert_probs[k];
    if (p > 1e-6)
      any_nonzero = TRUE;
    double clamped = fmax (p, 0.005);
    if (clamped > 0.99) clamped = 0.99;
    losses[k] = -log (clamped);
    if (losses[k] < min_loss)
      min_loss = losses[k];
  }

  if (!any_nonzero)
    return;

  for (k = 0; k < PRELOAD_NUM_EXPERTS; k++) {
    double delta_loss = losses[k] - min_loss;
    m->expert_ema_loss[k] = (m->expert_ema_loss[k] == 0.0)
                              ? losses[k]
                              : (m->expert_ema_loss[k] * (1.0 - METRICS_EMA_ALPHA) +
                                 losses[k] * METRICS_EMA_ALPHA);
    m->expert_weights[k] *= exp (-HEDGE_LEARNING_RATE * delta_loss);
  }

  normalize_expert_weights (m);
}

void
adaptive_on_exe_launch (preload_exe_t *exe, gboolean measure_mincore)
{
  preload_metrics_t *m = &state->metrics;
  gboolean was_hit;

  if (!exe)
    return;

  if (m->expert_weights[0] <= 0.0 && m->expert_weights[1] <= 0.0)
    adaptive_init_metrics (m);

  /* --- Phase 1: Strictly Out-Of-Sample Evaluation & Online Feedback --- */
  was_hit = exe->was_prefetched || (exe->predicted_prob >= 0.10);

  m->total_launches++;
  if (was_hit)
    m->predicted_hits++;

  double hit_indicator = was_hit ? 1.0 : 0.0;
  if (m->total_launches == 1)
    m->ema_launch_hit_rate = hit_indicator;
  else
    m->ema_launch_hit_rate = m->ema_launch_hit_rate * (1.0 - METRICS_EMA_ALPHA) +
                             hit_indicator * METRICS_EMA_ALPHA;

  if (measure_mincore) {
    uint64_t hit_b = 0, tot_b = 0;
    measure_exe_launch_residency (exe, &hit_b, &tot_b);
    if (tot_b > 0) {
      double ratio = (double)hit_b / (double)tot_b;
      m->cache_hit_bytes += hit_b;
      m->cache_total_bytes += tot_b;
      if (m->cache_total_bytes == tot_b)
        m->ema_byte_hit_rate = ratio;
      else
        m->ema_byte_hit_rate = m->ema_byte_hit_rate * (1.0 - METRICS_EMA_ALPHA) +
                               ratio * METRICS_EMA_ALPHA;
      g_debug ("[Adaptive] Launch %s: predicted=%s, page-cache=%.1f%% (EMA=%.1f%%)",
               exe->path, was_hit ? "HIT" : "MISS",
               ratio * 100.0, m->ema_byte_hit_rate * 100.0);
    }
  }

  if (exe->was_prefetched) {
    exe->prefetch_hits += 1.0;
    exe->was_prefetched = FALSE;
  }

  update_hedge_weights (exe);

  /* --- Phase 2: Train All 4 Universal Experts --- */

  /* Expert 0: Bounded Suffix-Tree VOMM (ordered sequences) */
  if (vomm_is_initialized ())
    vomm_update (exe);

  /* Expert 1: Sparse Co-occurrence (concurrent working set) */
  for (GSList *l = state->running_exes; l != NULL; l = l->next) {
    preload_exe_t *running = (preload_exe_t *)l->data;
    if (running && running != exe && exe_is_running (running)) {
      preload_exe_record_cooccur (running, exe, 1.0);
    }
  }

  /* Expert 2: Short-Term Session-Burst & Reuse-Interval (schedule-agnostic).
   * Only update ema_reuse_interval on same-session re-launches (strictly after
   * boot_session_start) so overnight shutdowns cannot inject fake intervals. */
  if (exe->last_launch_time > state->metrics.boot_session_start &&
      exe->last_launch_time > 0 && state->time > exe->last_launch_time) {
    double interval = (double)(state->time - exe->last_launch_time);
    if (interval < 10.0) interval = 10.0;
    if (interval > 7.0 * 86400.0) interval = 7.0 * 86400.0;

    if (exe->ema_reuse_interval <= 0.0)
      exe->ema_reuse_interval = interval;
    else
      exe->ema_reuse_interval = exe->ema_reuse_interval * 0.70 + interval * 0.30;
  }
  exe->burst_score = exe_current_burst_heat (exe) + 1.0;
  if (in_boot_phase ())
    exe->boot_score += 1.0;

  /* Expert 3: Long-Term Aged Habit (frequency + recency anchor) */
  exe->launch_score += 1.0;
  exe->launch_count++;
  exe->last_launch_time = state->time;
}

void
adaptive_on_exe_discovered (preload_exe_t *exe, gboolean initial_bulk_scan)
{
  preload_metrics_t *m = &state->metrics;

  if (!exe)
    return;

  if (m->expert_weights[0] <= 0.0 && m->expert_weights[1] <= 0.0)
    adaptive_init_metrics (m);

  /* Do not pollute out-of-sample hit/miss metrics or Hedge weights with
   * executables the model had never seen before. */
  if (!initial_bulk_scan) {
    if (vomm_is_initialized ())
      vomm_update (exe);

    for (GSList *l = state->running_exes; l != NULL; l = l->next) {
      preload_exe_t *running = (preload_exe_t *)l->data;
      if (running && running != exe && exe_is_running (running))
        preload_exe_record_cooccur (running, exe, 1.0);
    }

    exe->burst_score = exe_current_burst_heat (exe) + 1.0;
  }

  if (in_boot_phase ())
    exe->boot_score += 1.0;

  exe->launch_score += 1.0;
  exe->launch_count++;
  exe->last_launch_time = state->time;
}

/* Expert 1: Sparse Co-occurrence working-set affinity.
 *
 * Uses a specificity-weighted convex mixture over active running processes so the
 * resulting idle-exe probabilities always form a calibrated sub-probability
 * distribution (sum <= 1.0), matching VOMM, Burst, and Habit in scale.
 * This prevents Noisy-OR saturation to 0.99 when 100+ background daemons are running,
 * keeping Hedge log-loss fair across all 4 experts. */
static void
predict_expert_cooccur (void)
{
  GHashTable *weighted_probs;
  GHashTableIter iter;
  gpointer key, value;
  double total_runner_weight = 0.0;

  if (!state->running_exes)
    return;

  weighted_probs = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, g_free);

  for (GSList *l = state->running_exes; l != NULL; l = l->next) {
    preload_exe_t *running = (preload_exe_t *)l->data;
    double total_w = 0.0;
    guint distinct_idle = 0;

    if (!running || !running->cooccurs || running->cooccurs->len == 0)
      continue;

    for (guint i = 0; i < running->cooccurs->len; i++) {
      preload_cooccur_t *edge = g_ptr_array_index (running->cooccurs, i);
      if (edge && edge->target && !exe_is_running (edge->target) && edge->weight > 0.0) {
        total_w += edge->weight;
        distinct_idle++;
      }
    }

    if (total_w <= 0.0 || distinct_idle == 0)
      continue;

    /* Focused partners (few distinct co-launched apps) get higher voice than
     * always-on system daemons that accumulate noisy edges to dozens of apps. */
    double runner_w = 1.0 / (1.0 + log1p ((double)distinct_idle));
    double denom = total_w + 1.0;
    total_runner_weight += runner_w;

    for (guint i = 0; i < running->cooccurs->len; i++) {
      preload_cooccur_t *edge = g_ptr_array_index (running->cooccurs, i);
      double p_edge;
      double *acc;

      if (!edge || !edge->target || exe_is_running (edge->target) || edge->weight <= 0.0)
        continue;

      p_edge = edge->weight / denom;
      if (p_edge > 0.95) p_edge = 0.95;

      acc = g_hash_table_lookup (weighted_probs, edge->target);
      if (!acc) {
        acc = g_new0 (double, 1);
        g_hash_table_insert (weighted_probs, edge->target, acc);
      }
      *acc += runner_w * p_edge;
    }
  }

  if (total_runner_weight > 0.0) {
    g_hash_table_iter_init (&iter, weighted_probs);
    while (g_hash_table_iter_next (&iter, &key, &value)) {
      preload_exe_t *exe = (preload_exe_t *)key;
      double p = (*(double *)value) / total_runner_weight;
      if (p > 0.99) p = 0.99;
      if (p < 0.0)  p = 0.0;
      exe->expert_probs[PRELOAD_EXPERT_COOCCUR] = p;
    }
  }

  g_hash_table_destroy (weighted_probs);
}

/*
 * Expert 2: Universal Short-Term Session-Burst & Reuse-Interval Working Set
 *
 * Completely independent of wall-clock hours or fixed human schedules:
 *  - Short-term burst heat (2-hour active half-life): tracks whatever project
 *    or task working set the user is actively engaged in RIGHT NOW (works identically
 *    at 3 AM, on weekends, or on irregular schedules).
 *  - Inter-launch reuse readiness (LIRS-style IRR): favors apps whose elapsed time
 *    since last launch is within their natural reuse period `ema_reuse_interval`.
 *  - Fresh boot/session blend: during the first 10 minutes of a fresh session (when
 *    short-term burst heat is cold), smoothly leverages `boot_score`.
 */
static void
predict_expert_burst (void)
{
  GHashTableIter iter;
  gpointer key, value;
  gboolean boot = in_boot_phase ();
  double total_heat = 0.0;
  double total_reuse = 0.0;
  double total_boot = 0.0;

  if (!state->exes)
    return;

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)value;
    if (!exe || exe_is_running (exe))
      continue;

    double heat = exe_current_burst_heat (exe);
    total_heat += heat;

    if (exe->ema_reuse_interval > 0.0 && exe->last_launch_time > 0 &&
        state->time >= exe->last_launch_time && exe->launch_score > 0.0) {
      double dt = (double)(state->time - exe->last_launch_time);
      double tau = fmax (exe->ema_reuse_interval, 60.0);
      double ratio = dt / tau;
      double conf_scale = fmin (exe->launch_score, 5.0) / 5.0;
      double urgency = 1.0 / (1.0 + tau / BURST_HALFLIFE_SECONDS);
      double reuse = (conf_scale * urgency) / (1.0 + ratio * ratio);
      total_reuse += reuse;
    }

    if (boot)
      total_boot += exe->boot_score;
  }

  if (total_heat <= 0.0 && total_reuse <= 0.0 && total_boot <= 0.0)
    return;

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)value;
    double p_heat = 0.0, p_reuse = 0.0, p_boot = 0.0, p;

    if (!exe || exe_is_running (exe))
      continue;

    if (total_heat > 0.0) {
      double heat = exe_current_burst_heat (exe);
      p_heat = heat / (total_heat + 0.25);
    }

    if (total_reuse > 0.0 && exe->ema_reuse_interval > 0.0 &&
        exe->last_launch_time > 0 && state->time >= exe->last_launch_time &&
        exe->launch_score > 0.0) {
      double dt = (double)(state->time - exe->last_launch_time);
      double tau = fmax (exe->ema_reuse_interval, 60.0);
      double ratio = dt / tau;
      double conf_scale = fmin (exe->launch_score, 5.0) / 5.0;
      double urgency = 1.0 / (1.0 + tau / BURST_HALFLIFE_SECONDS);
      double reuse = (conf_scale * urgency) / (1.0 + ratio * ratio);
      p_reuse = reuse / (total_reuse + 0.25);
    }

    p = (total_reuse > 0.0) ? (0.80 * p_heat + 0.20 * p_reuse) : p_heat;

    if (boot && total_boot > 0.0) {
      p_boot = exe->boot_score / (total_boot + 1.0);
      /* On cold boot, boot_score carries strong signal until burst heat builds up */
      double boot_blend = (total_heat < 2.0) ? 0.65 : 0.35;
      p = (1.0 - boot_blend) * p + boot_blend * p_boot;
    }

    if (p > 0.99) p = 0.99;
    exe->expert_probs[PRELOAD_EXPERT_BURST] = p;
  }
}

/* Expert 3: Long-Term Aged Frequency & Active Runtime Habit Model */
static void
predict_expert_habit (void)
{
  GHashTableIter iter;
  gpointer key, value;
  double total_freq = 0.0;
  double total_runtime = 0.0;

  if (!state->exes)
    return;

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)value;
    if (!exe || exe_is_running (exe))
      continue;

    double freq = exe->launch_score;
    if (freq <= 0.0 && exe->time > 0)
      freq = log1p ((double)exe->time / 60.0) * 0.25;
    total_freq += freq;

    if (exe->time > 0)
      total_runtime += log1p ((double)exe->time / 60.0);
  }

  if (total_freq <= 0.0 && total_runtime <= 0.0)
    return;

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)value;
    double p_freq = 0.0, p_rt = 0.0, p;

    if (!exe || exe_is_running (exe))
      continue;

    double freq = exe->launch_score;
    if (freq <= 0.0 && exe->time > 0)
      freq = log1p ((double)exe->time / 60.0) * 0.25;

    if (total_freq > 0.0)
      p_freq = freq / (total_freq + 1.0);
    if (total_runtime > 0.0 && exe->time > 0)
      p_rt = log1p ((double)exe->time / 60.0) / (total_runtime + 1.0);

    p = (total_runtime > 0.0) ? (0.75 * p_freq + 0.25 * p_rt) : p_freq;
    if (p > 0.99) p = 0.99;
    exe->expert_probs[PRELOAD_EXPERT_HABIT] = p;
  }
}

void
adaptive_predict (void)
{
  GHashTableIter iter;
  gpointer key, value;
  preload_metrics_t *m = &state->metrics;

  if (!state->exes)
    return;

  if (m->expert_weights[0] <= 0.0 && m->expert_weights[1] <= 0.0)
    adaptive_init_metrics (m);

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)value;
    if (!exe) continue;
    for (int k = 0; k < PRELOAD_NUM_EXPERTS; k++)
      exe->expert_probs[k] = 0.0;
    exe->predicted_prob = 0.0;
    exe->lnprob = 0.0;
  }

  if (vomm_is_initialized ())
    vomm_predict_calibrated (FALSE);
  predict_expert_cooccur ();
  predict_expert_burst ();
  predict_expert_habit ();

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)value;
    double raw_p = 0.0;
    double calib;
    double final_p;

    if (!exe || exe_is_running (exe))
      continue;

    for (int k = 0; k < PRELOAD_NUM_EXPERTS; k++)
      raw_p += m->expert_weights[k] * exe->expert_probs[k];

    if (raw_p <= 1e-6)
      continue;

    /* Bayesian Beta(2, 1) posterior reliability multiplier */
    double reliability = (exe->prefetch_hits + 2.0) /
                         (exe->prefetch_hits + exe->prefetch_misses + 3.0);
    calib = reliability / (2.0 / 3.0);
    if (calib < 0.35) calib = 0.35;
    if (calib > 1.50) calib = 1.50;

    final_p = raw_p * calib;
    if (final_p > 0.99) final_p = 0.99;
    if (final_p < 0.0)  final_p = 0.0;

    exe->predicted_prob = final_p;
    exe->lnprob = log (1.0 - final_p);
  }
}

void
adaptive_maybe_decay (void)
{
  int64_t dt;
  int halflife_days;
  double factor;
  GHashTableIter iter;
  gpointer key, value;

  if (!state->exes)
    return;

  if (state->metrics.last_decay_time <= 0) {
    state->metrics.last_decay_time = state->time;
    return;
  }

  dt = state->time - state->metrics.last_decay_time;
  if (dt < DECAY_INTERVAL_SECONDS)
    return;

  halflife_days = conf->model.halflifedays > 0 ? conf->model.halflifedays : 14;
  factor = pow (0.5, (double)dt / ((double)halflife_days * 86400.0));
  if (factor >= 0.9999 || factor <= 0.0)
    return;

  g_debug ("[Adaptive] Applying exponential aging (dt=%" G_GINT64_FORMAT "s, factor=%.5f)",
           dt, factor);

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_apply_decay ((preload_exe_t *)value, factor);
  }

  if (vomm_is_initialized ())
    vomm_apply_decay (factor);

  state->metrics.last_decay_time = state->time;
}

void
adaptive_expire_stale_prefetches (void)
{
  GHashTableIter iter;
  gpointer key, value;

  if (!state->exes)
    return;

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)value;
    if (!exe || !exe->was_prefetched || exe_is_running (exe))
      continue;
    if (state->time - exe->prefetched_at >= PREFETCH_EXPIRE_SECONDS) {
      exe->prefetch_misses += 0.25;
      exe->was_prefetched = FALSE;
    }
  }
}

void
adaptive_mark_exe_prefetched (preload_exe_t *exe)
{
  if (!exe || exe_is_running (exe))
    return;
  if (!exe->was_prefetched) {
    exe->was_prefetched = TRUE;
    exe->prefetched_at = state->time;
  }
}

void
adaptive_on_session_start (int64_t offline_seconds)
{
  GHashTableIter iter;
  gpointer key, value;
  double burst_decay;

  if (!state->exes || offline_seconds <= 60)
    return;

  /* Cool down short-term burst heat across powered-off/offline time so last night's
   * session does not overshadow fresh-boot core apps, while keeping all long-term
   * knowledge (VOMM, CoOccur, Habit, boot_score, Hedge weights) intact. */
  burst_decay = pow (0.5, (double)offline_seconds / BURST_HALFLIFE_SECONDS);

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)value;
    if (!exe)
      continue;
    exe->burst_score *= burst_decay;
    if (exe->burst_score < 0.01)
      exe->burst_score = 0.0;
  }

  g_debug ("[Adaptive] Fresh session after %" G_GINT64_FORMAT "s offline: cooled short-term burst heat (factor=%.4f)",
           offline_seconds, burst_decay);
}
