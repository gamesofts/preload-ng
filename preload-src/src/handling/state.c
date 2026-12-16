/* state.c - Preload state orchestrator
 *
 * Copyright (C) 2005,2008  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "log.h"
#include "state.h"
#include "state_io.h"
#include "conf.h"
#include "proc.h"
#include "proc_events.h"
#include "disk.h"
#include "spy.h"
#include "prophet.h"
#include "vomm.h"
#include "adaptive.h"
#include "model_utils.h"
#include "time_utils.h"
#include "power.h"
#include "warmdirs.h"

/* Global state singleton */
preload_state_t state[1];
static char *autosave_statefile = NULL;

void
preload_metrics_init (preload_metrics_t *m)
{
  adaptive_init_metrics (m);
}

static void
update_markov_state_callback (gpointer data, gpointer G_GNUC_UNUSED user_data)
{
  preload_markov_t *markov = (preload_markov_t *)data;
  markov->state = markov_compute_state (markov);
}

static void
set_running_process_callback (gpointer key, gpointer value, gpointer user_data)
{
  pid_t pid = (pid_t)GPOINTER_TO_UINT (key);
  const char *path = (const char *)value;
  int64_t now_time = *(int64_t *)user_data;
  preload_exe_t *exe;
  (void)pid;

  exe = g_hash_table_lookup (state->exes, path);
  if (exe) {
    /* Mark already-running processes without falsely incrementing VOMM launch counts */
    exe->running_timestamp = now_time;
    if (!g_slist_find (state->running_exes, exe))
      state->running_exes = g_slist_prepend (state->running_exes, exe);
  }
}

/* Advance state->time using CLOCK_BOOTTIME (capped so long suspend/hibernate
 * does not distort active usage accounting). */
static void
advance_state_clock (int fallback_delta)
{
  int64_t now_boot = preload_get_boottime ();
  int64_t delta = fallback_delta;

  if (now_boot >= 0) {
    if (state->metrics.last_boottime_sec > 0 && now_boot >= state->metrics.last_boottime_sec) {
      delta = now_boot - state->metrics.last_boottime_sec;
      if (delta > 300) {
        /* Likely resumed from suspend/hibernate: clamp active runtime jump */
        delta = fallback_delta;
      }
    }
    state->metrics.last_boottime_sec = now_boot;
  }

  if (delta < 1)
    delta = 1;
  state->time += delta;
}

void
preload_state_load (const char *statefile)
{
  char *errmsg;

  memset (state, 0, sizeof (*state));
  state->exes = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify)preload_exe_free);
  state->bad_exes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  state->maps = g_hash_table_new ((GHashFunc)preload_map_hash, (GEqualFunc)preload_map_equal);
  state->maps_arr = g_ptr_array_new ();

  preload_metrics_init (&state->metrics);
  preload_disk_init ();

  if (statefile && *statefile) {
    errmsg = preload_state_read_file (statefile);
    if (errmsg) {
      g_warning ("failed loading state (%s), starting with fresh model", errmsg);
      g_free (errmsg);
    }
  }

  /* Detect powered-off / offline downtime across reboots and cool short-term burst heat */
  int64_t now_wall = (int64_t)time (NULL);
  if (state->metrics.last_save_wall_time > 0 && now_wall > state->metrics.last_save_wall_time) {
    int64_t offline_sec = now_wall - state->metrics.last_save_wall_time;
    adaptive_on_session_start (offline_sec);
  }
  state->metrics.last_save_wall_time = 0;

  state->metrics.boot_session_start = state->time;
  state->metrics.last_boottime_sec = preload_get_boottime ();
  if (state->metrics.last_decay_time <= 0)
    state->metrics.last_decay_time = state->time;

  /* Initialize running processes */
  int64_t t_now = state->time;
  proc_foreach ((GHFunc)set_running_process_callback, &t_now);
  state->last_running_timestamp = state->time;

  /* Recompute legacy markov states based on running processes */
  preload_markov_foreach ((GFunc)update_markov_state_callback, NULL);

  proc_get_memstat (&(state->memstat));
  state->memstat_timestamp = state->time;
}

static gboolean
true_func (gpointer G_GNUC_UNUSED key, gpointer G_GNUC_UNUSED value, gpointer G_GNUC_UNUSED user_data)
{
  return TRUE;
}

void
preload_state_save (const char *statefile)
{
  /* Clean up deleted executables/maps BEFORE writing so state file stays compact */
  preload_cleanup_invalid_entries (state->exes, state->maps);

  if (state->dirty && statefile && *statefile) {
    char *errmsg = preload_state_write_file (statefile);
    if (errmsg) {
      g_critical ("failed saving state: %s", errmsg);
      g_free (errmsg);
    } else {
      state->dirty = FALSE;
    }
  }

  /* Clear probationary bad_exes periodically */
  g_hash_table_foreach_remove (state->bad_exes, (GHRFunc)true_func, NULL);
}

void
preload_state_free (void)
{
  g_message ("freeing state memory begin");
  preload_proc_events_stop ();
  preload_warmdirs_cleanup ();
  preload_spy_cleanup ();
  preload_disk_cleanup ();

  if (state->bad_exes) {
    g_hash_table_destroy (state->bad_exes);
    state->bad_exes = NULL;
  }
  if (state->exes) {
    g_hash_table_destroy (state->exes);
    state->exes = NULL;
  }
  if (state->maps) {
    g_assert (g_hash_table_size (state->maps) == 0);
    g_hash_table_destroy (state->maps);
    state->maps = NULL;
  }
  if (state->maps_arr) {
    g_assert (state->maps_arr->len == 0);
    g_ptr_array_free (state->maps_arr, TRUE);
    state->maps_arr = NULL;
  }
  if (state->running_exes) {
    g_slist_free (state->running_exes);
    state->running_exes = NULL;
  }
  vomm_cleanup ();
  g_free (autosave_statefile);
  autosave_statefile = NULL;
  g_debug ("freeing state memory done");
}

static int
cmp_exe_by_prob_desc (gconstpointer a, gconstpointer b)
{
  const preload_exe_t *ea = *(const preload_exe_t *const *)a;
  const preload_exe_t *eb = *(const preload_exe_t *const *)b;
  if (ea->predicted_prob > eb->predicted_prob) return -1;
  if (ea->predicted_prob < eb->predicted_prob) return 1;
  if (ea->launch_score > eb->launch_score) return -1;
  if (ea->launch_score < eb->launch_score) return 1;
  return 0;
}

void
preload_state_print_stats (FILE *out)
{
  preload_metrics_t *m = &state->metrics;
  int64_t budget_kb;
  double lifetime_launch_hit = 0.0;
  double lifetime_byte_hit = 0.0;

  if (!out) out = stderr;

  if (m->total_launches > 0)
    lifetime_launch_hit = 100.0 * (double)m->predicted_hits / (double)m->total_launches;
  if (m->cache_total_bytes > 0)
    lifetime_byte_hit = 100.0 * (double)m->cache_hit_bytes / (double)m->cache_total_bytes;

  budget_kb = preload_prophet_compute_mem_budget_kb (&state->memstat);

  fprintf (out, "=== Preload-NG Adaptive Cache Telemetry ===\n");
  fprintf (out, "Active model time:       %" G_GINT64_FORMAT " s (%.1f h)\n",
           state->time, (double)state->time / 3600.0);
  fprintf (out, "Algorithm:               %s (%s)\n",
           conf->system.prediction_algorithm ? conf->system.prediction_algorithm : "Adaptive",
           autosave_statefile
             ? (preload_proc_events_active () ? "netlink=active" : "netlink=polling")
             : "state snapshot");
  fprintf (out, "Tracked exes / maps:     %u exes, %u maps (%u running%s)\n",
           state->exes ? g_hash_table_size (state->exes) : 0,
           state->maps ? g_hash_table_size (state->maps) : 0,
           g_slist_length (state->running_exes),
           (!autosave_statefile && geteuid () != 0) ? " visible to user" : "");
  fprintf (out, "Spare-RAM cache target:  %" G_GINT64_FORMAT " MB (MemAvail=%" G_GINT64_FORMAT " MB / Total=%" G_GINT64_FORMAT " MB)\n",
           (gint64)(budget_kb / 1024), (gint64)(state->memstat.available / 1024), (gint64)(state->memstat.total / 1024));
  fprintf (out, "Warm resident footprint: %.1f MB (prefetched=%.1f MB, disk-yields=%" G_GUINT64_FORMAT ")\n",
           (double)m->current_resident_cache_bytes / (1024.0 * 1024.0),
           (double)m->session_prefetched_bytes / (1024.0 * 1024.0),
           m->session_yielded_cycles);
  if ((conf->system.warmdirs && conf->system.warmdirs[0]) || m->warmdirs_file_count > 0) {
    fprintf (out, "Warm cache dirs:         %u files (%.1f MB warm, prefetched=%.1f MB)\n",
             m->warmdirs_file_count,
             (double)m->warmdirs_warm_bytes / (1024.0 * 1024.0),
             (double)m->warmdirs_prefetched_bytes / (1024.0 * 1024.0));
  }
  fprintf (out, "Launch hit rate:         %.1f%% lifetime (%" G_GUINT64_FORMAT "/%" G_GUINT64_FORMAT "), %.1f%% rolling EMA\n",
           lifetime_launch_hit, m->predicted_hits, m->total_launches, m->ema_launch_hit_rate * 100.0);
  fprintf (out, "Page-cache byte hit:     %.1f%% lifetime, %.1f%% rolling EMA\n",
           lifetime_byte_hit, m->ema_byte_hit_rate * 100.0);
  fprintf (out, "Online expert weights:   VOMM=%.2f  CoOccur=%.2f  Burst=%.2f  Habit=%.2f\n",
           m->expert_weights[PRELOAD_EXPERT_VOMM],
           m->expert_weights[PRELOAD_EXPERT_COOCCUR],
           m->expert_weights[PRELOAD_EXPERT_BURST],
           m->expert_weights[PRELOAD_EXPERT_HABIT]);

  if (state->exes && g_hash_table_size (state->exes) > 0) {
    GPtrArray *list = g_ptr_array_new ();
    GHashTableIter iter;
    gpointer k, v;
    g_hash_table_iter_init (&iter, state->exes);
    while (g_hash_table_iter_next (&iter, &k, &v))
      g_ptr_array_add (list, v);

    g_ptr_array_sort (list, cmp_exe_by_prob_desc);
    guint top = list->len < 10 ? list->len : 10;
    fprintf (out, "Top tracked executables:\n");
    for (guint i = 0; i < top; i++) {
      preload_exe_t *e = g_ptr_array_index (list, i);
      fprintf (out, "  %2u. %-44s prob=%.2f  launches=%" G_GUINT64_FORMAT "  size=%.1fMB%s\n",
               i + 1, e->path, e->predicted_prob, e->launch_count,
               (double)e->size / (1024.0 * 1024.0),
               exe_is_running (e) ? " [running]" : "");
    }
    g_ptr_array_free (list, TRUE);
  }
  fprintf (out, "===========================================\n");
}

void
preload_state_dump_log (void)
{
  g_message ("state log dump requested");
  preload_state_print_stats (stderr);
  g_debug ("state log dump done");
}

/* Tick scheduling */
static gboolean preload_state_tick (gpointer data);

static gboolean
preload_state_tick2 (gpointer data)
{
  if (state->model_dirty) {
    g_debug ("state updating begin");
    preload_spy_update_model (data);
    state->model_dirty = FALSE;
    g_debug ("state updating end");
  }

  int half = (conf->model.cycle + 1) / 2;
  advance_state_clock (half);
  g_timeout_add_seconds ((guint)half, preload_state_tick, data);
  return FALSE;
}

static gboolean
preload_state_tick (gpointer data)
{
  /* Power Saving: on battery, still scan lightly (if enabled) but skip disk prefetch */
  gboolean on_batt = conf->system.pauseonbattery && preload_on_battery ();

  if (conf->system.doscan) {
    g_debug ("state scanning begin");
    preload_spy_scan (data);
    if (preload_is_debugging ())
      preload_state_dump_log ();
    state->dirty = state->model_dirty = TRUE;
    g_debug ("state scanning end");
  }

  if (conf->system.dopredict && !on_batt) {
    g_debug ("state predicting begin");
    preload_prophet_predict (data);
    g_debug ("state predicting end");
  } else if (on_batt) {
    g_debug ("Running on battery: skipping disk prefetch to save power.");
  }

  int half = conf->model.cycle / 2;
  if (half < 1) half = 1;
  advance_state_clock (half);
  g_timeout_add_seconds ((guint)(on_batt ? conf->model.cycle : half), preload_state_tick2, data);
  return FALSE;
}

static gboolean
preload_state_autosave (gpointer G_GNUC_UNUSED user_data)
{
  preload_state_save (autosave_statefile);
  g_timeout_add_seconds ((guint)conf->system.autosave, (GSourceFunc)preload_state_autosave, NULL);
  return FALSE;
}

void
preload_state_run (const char *statefile)
{
  if (preload_is_vomm_algorithm ()) {
    if (!vomm_is_initialized () && !vomm_init ()) {
      g_warning ("Failed to initialize VOMM algorithm");
    } else if (vomm_has_model ()) {
      g_debug ("Using persisted VOMM model");
    } else {
      vomm_hydrate_from_state ();
    }
  }

  /* Enable event-driven netlink exec monitoring if configured & permitted */
  if (conf->system.doscan && conf->system.usenetlink) {
    preload_proc_events_start (preload_spy_on_exec_event, NULL);
  }

  g_timeout_add (0, preload_state_tick, NULL);
  if (statefile && *statefile) {
    g_free (autosave_statefile);
    autosave_statefile = g_strdup (statefile);
    /* Perform an initial snapshot 60s after startup so `--stats` reflects live
     * learning promptly, then fall back to the configured `autosave` interval. */
    guint first_save = (conf->system.autosave < 60) ? (guint)conf->system.autosave : 60U;
    g_timeout_add_seconds (first_save, (GSourceFunc)preload_state_autosave, NULL);
  }
}
