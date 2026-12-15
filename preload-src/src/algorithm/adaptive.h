/* adaptive.h - Multi-Expert Adaptive Ensemble Predictor & Online Feedback Learner
 *
 * Combines 4 universal, schedule-agnostic experts with an online Hedge
 * meta-learner and closed-loop mincore() hit-rate feedback:
 *   0: Bounded Suffix-Tree VOMM (PPM-C with exponential aging)
 *   1: Sparse Co-occurrence working-set affinity
 *   2: Short-Term Session-Burst & Reuse-Interval working-set model (LIRS-style)
 *   3: Long-Term Aged Frequency & Runtime Habit model
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#ifndef PRELOAD_ADAPTIVE_H
#define PRELOAD_ADAPTIVE_H

#include <glib.h>
#include "exe.h"
#include "state.h"

/* Reset/initialize metrics and expert weights */
void adaptive_init_metrics (preload_metrics_t *m);

/* Called whenever a tracked exe transitions from not-running -> running.
 * Performs out-of-sample hit/miss evaluation, online Hedge expert weight update,
 * and updates all 4 experts. */
void adaptive_on_exe_launch (preload_exe_t *exe, gboolean measure_mincore);

/* Called when a previously unknown executable is discovered and registered for the
 * first time. Seeds habit/model state without counting brand-new discoveries as
 * out-of-sample prediction misses. When initial_bulk_scan is TRUE (already-running
 * processes enumerated in hash order at startup), avoids injecting bogus VOMM order. */
void adaptive_on_exe_discovered (preload_exe_t *exe, gboolean initial_bulk_scan);

/* Compute per-expert calibrated probabilities and combine them into exe->predicted_prob
 * and exe->lnprob for all non-running executables. */
void adaptive_predict (void);

/* Apply global exponential aging when enough active runtime has elapsed. */
void adaptive_maybe_decay (void);

/* Expire stale prefetched flags for apps that were prefetched long ago without launching,
 * feeding gentle false-positive feedback into per-exe Bayesian calibration. */
void adaptive_expire_stale_prefetches (void);

/* Mark executables whose maps are actively selected/warmed in the current cycle. */
void adaptive_mark_exe_prefetched (preload_exe_t *exe);

/* Called on daemon startup/reboot after loading persisted state.
 * Decays short-term burst_score across the offline/powered-off duration while
 * preserving all long-term learned models (VOMM, CoOccur, Habit, boot_score, Hedge). */
void adaptive_on_session_start (int64_t offline_seconds);

/* Human-readable expert name */
const char *adaptive_expert_name (int idx);

#endif /* PRELOAD_ADAPTIVE_H */
