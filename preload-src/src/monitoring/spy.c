/* spy.c - Process & working-set acquisition with dynamic map refresh
 *
 * Copyright (C) 2005  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "spy.h"
#include "conf.h"
#include "state.h"
#include "proc.h"
#include "vomm.h"
#include "adaptive.h"
#include "exe.h"
#include "markov.h"

#define MAP_REFRESH_INTERVAL_SEC  600
#define BINARY_STAT_INTERVAL_SEC  120
#define MAX_REFRESHES_PER_CYCLE   4

static GSList *state_changed_exes = NULL;
static GSList *new_running_exes = NULL;
static GHashTable *new_exes = NULL;
static GHashTable *refresh_exes = NULL; /* preload_exe_t* -> GUINT_TO_POINTER(pid) */

static void
queue_exe_refresh (preload_exe_t *exe, pid_t pid)
{
  if (!exe || pid <= 0)
    return;
  if (!refresh_exes)
    refresh_exes = g_hash_table_new (g_direct_hash, g_direct_equal);
  if (g_hash_table_size (refresh_exes) < MAX_REFRESHES_PER_CYCLE)
    g_hash_table_insert (refresh_exes, exe, GUINT_TO_POINTER ((guint)pid));
}

static void
record_exe_stat (preload_exe_t *exe)
{
  struct stat st;
  if (!exe || !exe->path)
    return;
  if (stat (exe->path, &st) == 0) {
    exe->ino = (uint64_t)st.st_ino;
    exe->mtime = (int64_t)st.st_mtime;
  }
}

static gboolean
exe_binary_changed (preload_exe_t *exe)
{
  struct stat st;
  if (!exe || !exe->path)
    return FALSE;
  if (stat (exe->path, &st) != 0)
    return FALSE;
  if (exe->ino != 0 && (uint64_t)st.st_ino != exe->ino)
    return TRUE;
  if (exe->mtime != 0 && (int64_t)st.st_mtime != exe->mtime)
    return TRUE;
  return FALSE;
}

/* Real-time exec event hook from Linux CN_IDX_PROC netlink listener.
 * Captures exact chronological launch order without waiting for next poll tick. */
void
preload_spy_on_exec_event (pid_t pid, const char *path, gpointer G_GNUC_UNUSED user_data)
{
  preload_exe_t *exe;

  if (!path || !state->exes || !conf->system.doscan)
    return;

  exe = g_hash_table_lookup (state->exes, path);
  if (exe) {
    if (!exe_is_running (exe)) {
      /* Record launch BEFORE marking running so out-of-sample evaluation is accurate */
      adaptive_on_exe_launch (exe, TRUE);

      exe->running_timestamp = state->time;
      state->running_exes = g_slist_prepend (state->running_exes, exe);
      state_changed_exes = g_slist_prepend (state_changed_exes, exe);
      queue_exe_refresh (exe, pid);
      state->dirty = state->model_dirty = TRUE;
    } else {
      exe->running_timestamp = state->time;
    }
  } else if (state->bad_exes && !g_hash_table_lookup (state->bad_exes, path)) {
    if (!new_exes)
      new_exes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
    g_hash_table_insert (new_exes, g_strdup (path), GUINT_TO_POINTER ((guint)pid));
    state->dirty = state->model_dirty = TRUE;
  }
}

/* For every running process found in /proc, update state & detect launches. */
static void
running_process_callback (gpointer key, gpointer value, gpointer G_GNUC_UNUSED user_data)
{
  pid_t pid = (pid_t)GPOINTER_TO_UINT (key);
  const char *path = (const char *)value;
  preload_exe_t *exe;

  g_return_if_fail (path);

  exe = g_hash_table_lookup (state->exes, path);
  if (exe) {
    if (!exe_is_running (exe)) {
      /* Transition from idle -> running */
      adaptive_on_exe_launch (exe, TRUE);

      new_running_exes = g_slist_prepend (new_running_exes, exe);
      state_changed_exes = g_slist_prepend (state_changed_exes, exe);
      queue_exe_refresh (exe, pid);
    } else if (exe->maps_refresh_time < 0 ||
               (state->time - exe->maps_refresh_time) >= MAP_REFRESH_INTERVAL_SEC ||
               ((state->time / BINARY_STAT_INTERVAL_SEC) != (exe->running_timestamp / BINARY_STAT_INTERVAL_SEC) &&
                exe_binary_changed (exe))) {
      queue_exe_refresh (exe, pid);
    }

    exe->running_timestamp = state->time;
  } else if (!g_hash_table_lookup (state->bad_exes, path)) {
    g_hash_table_insert (new_exes, g_strdup (path), GUINT_TO_POINTER ((guint)pid));
  }
}

static void
already_running_exe_callback (gpointer data, gpointer G_GNUC_UNUSED user_data)
{
  preload_exe_t *exe = (preload_exe_t *)data;

  if (exe_is_running (exe)) {
    if (!g_slist_find (new_running_exes, exe))
      new_running_exes = g_slist_prepend (new_running_exes, exe);
  } else {
    state_changed_exes = g_slist_prepend (state_changed_exes, exe);
  }
}

static void
new_exe_callback (gpointer key, gpointer value, gpointer G_GNUC_UNUSED user_data)
{
  char *path = (char *)key;
  pid_t pid = (pid_t)GPOINTER_TO_UINT (value);
  gboolean want_it;
  size_t size;

  if (g_hash_table_lookup (state->exes, path))
    return;

  if (!proc_pid_matches_exe (pid, path))
    return;

  size = proc_get_maps (pid, NULL, NULL);
  if (!size)
    return;

  want_it = size >= (size_t)conf->model.minsize;
  if (want_it) {
    preload_exe_t *exe;
    GPtrArray *exemaps = NULL;

    size = proc_get_maps (pid, state->maps, &exemaps);
    if (!size || !exemaps) {
      if (exemaps) {
        g_ptr_array_foreach (exemaps, (GFunc)preload_exemap_free, NULL);
        g_ptr_array_free (exemaps, TRUE);
      }
      return;
    }

    exe = preload_exe_new (path, TRUE, exemaps);
    record_exe_stat (exe);

    /* Only allocate O(N^2) pairwise markovs if legacy Markov mode is configured */
    preload_state_register_exe (exe, preload_is_markov_algorithm ());
    state->running_exes = g_slist_prepend (state->running_exes, exe);

    /* Register initial discovery without counting unseen apps as OOS prediction misses;
     * during initial startup bulk scan, also avoid hash-ordered fake VOMM transitions. */
    gboolean initial_bulk = (state->time - state->metrics.boot_session_start) <=
                            (int64_t)conf->model.cycle * 2;
    adaptive_on_exe_discovered (exe, initial_bulk);
  } else {
    g_hash_table_insert (state->bad_exes, g_strdup (path), GINT_TO_POINTER ((int)size));
  }
}

static void
refresh_exe_callback (gpointer key, gpointer value, gpointer G_GNUC_UNUSED user_data)
{
  preload_exe_t *exe = (preload_exe_t *)key;
  pid_t pid = (pid_t)GPOINTER_TO_UINT (value);
  GPtrArray *fresh_exemaps = NULL;
  size_t size;

  if (!exe || !exe->path || !g_hash_table_lookup (state->exes, exe->path))
    return;

  if (!proc_pid_matches_exe (pid, exe->path))
    return;

  size = proc_get_maps (pid, state->maps, &fresh_exemaps);
  if (size > 0 && fresh_exemaps && fresh_exemaps->len > 0) {
    preload_exe_merge_exemaps (exe, fresh_exemaps);
    record_exe_stat (exe);
  }

  if (fresh_exemaps) {
    g_ptr_array_foreach (fresh_exemaps, (GFunc)preload_exemap_free, NULL);
    g_ptr_array_free (fresh_exemaps, TRUE);
  }
}

static void
running_markov_inc_time (gpointer data, gpointer user_data)
{
  preload_markov_t *markov = (preload_markov_t *)data;
  int64_t period = *(int64_t *)user_data;

  if (markov->state == 3)
    markov->time += period;
}

static void
running_exe_inc_time (gpointer G_GNUC_UNUSED key, gpointer value, gpointer user_data)
{
  preload_exe_t *exe = (preload_exe_t *)value;
  int64_t period = *(int64_t *)user_data;

  if (exe_is_running (exe))
    exe->time += (time_t)period;
}

static void
markov_state_changed_callback (gpointer data, gpointer G_GNUC_UNUSED user_data)
{
  preload_markov_state_changed ((preload_markov_t *)data);
}

static void
exe_changed_callback (gpointer data, gpointer G_GNUC_UNUSED user_data)
{
  preload_exe_t *exe = (preload_exe_t *)data;

  exe->change_timestamp = state->time;
  if (exe->markovs && exe->markovs->len > 0)
    g_ptr_array_foreach (exe->markovs, markov_state_changed_callback, NULL);
}

void
preload_spy_scan (gpointer data)
{
  if (new_running_exes) {
    g_slist_free (new_running_exes);
    new_running_exes = NULL;
  }
  if (!new_exes)
    new_exes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  if (!refresh_exes)
    refresh_exes = g_hash_table_new (g_direct_hash, g_direct_equal);

  /* Mark each running exe with fresh timestamp */
  proc_foreach ((GHFunc)running_process_callback, data);
  state->last_running_timestamp = state->time;

  /* Determine which previously running exes stopped */
  g_slist_foreach (state->running_exes, (GFunc)already_running_exe_callback, data);

  g_slist_free (state->running_exes);
  state->running_exes = new_running_exes;
  new_running_exes = NULL;
}

/* update_model runs half a cycle after scan so newly launched apps finish
 * loading dynamic libraries/plugins before we capture their working set. */
void
preload_spy_update_model (gpointer data)
{
  int64_t period;

  if (new_exes) {
    g_hash_table_foreach (new_exes, (GHFunc)new_exe_callback, data);
    g_hash_table_destroy (new_exes);
    new_exes = NULL;
  }

  if (refresh_exes) {
    g_hash_table_foreach (refresh_exes, (GHFunc)refresh_exe_callback, data);
    g_hash_table_destroy (refresh_exes);
    refresh_exes = NULL;
  }

  if (state_changed_exes) {
    g_slist_foreach (state_changed_exes, (GFunc)exe_changed_callback, data);
    g_slist_free (state_changed_exes);
    state_changed_exes = NULL;
  }

  period = state->time - state->last_accounting_timestamp;
  if (period > 0) {
    g_hash_table_foreach (state->exes, (GHFunc)running_exe_inc_time, &period);
    if (preload_is_markov_algorithm ())
      preload_markov_foreach ((GFunc)running_markov_inc_time, &period);
  }
  state->last_accounting_timestamp = state->time;
}

void
preload_spy_cleanup (void)
{
  if (state_changed_exes) {
    g_slist_free (state_changed_exes);
    state_changed_exes = NULL;
  }
  if (new_running_exes) {
    g_slist_free (new_running_exes);
    new_running_exes = NULL;
  }
  if (new_exes) {
    g_hash_table_destroy (new_exes);
    new_exes = NULL;
  }
  if (refresh_exes) {
    g_hash_table_destroy (refresh_exes);
    refresh_exes = NULL;
  }
}
