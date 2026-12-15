/* exe.c - Executable and exemap management for preload
 *
 * Copyright (C) 2005,2008  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "exe.h"
#include "map.h"
#include "markov.h"
#include "state.h"

gboolean
exe_is_running (preload_exe_t *exe)
{
  if (!exe)
    return FALSE;
  return exe->running_timestamp >= state->last_running_timestamp;
}

preload_exemap_t *
preload_exemap_new (preload_map_t *map)
{
  preload_exemap_t *exemap;

  g_return_val_if_fail (map, NULL);

  preload_map_ref (map);
  exemap = g_malloc (sizeof (*exemap));
  exemap->map = map;
  exemap->prob = 1.0;
  return exemap;
}

void
preload_exemap_free (gpointer data, gpointer G_GNUC_UNUSED user_data)
{
  preload_exemap_t *exemap = (preload_exemap_t *)data;
  g_return_if_fail (exemap);

  if (exemap->map)
    preload_map_unref (exemap->map);
  g_free (exemap);
}

void
preload_exe_foreach_exemap (preload_exe_t *exe, GFunc func, gpointer user_data)
{
  g_return_if_fail (exe);
  g_ptr_array_foreach (exe->exemaps, func, user_data);
}

static void
exe_add_map_size (preload_exemap_t *exemap, preload_exe_t *exe)
{
  if (exemap && exemap->map)
    exe->size += preload_map_get_size (exemap->map);
}

void
preload_exe_recalc_size (preload_exe_t *exe)
{
  g_return_if_fail (exe);
  exe->size = 0;
  if (exe->exemaps)
    g_ptr_array_foreach (exe->exemaps, (GFunc)exe_add_map_size, exe);
}

preload_exe_t *
preload_exe_new (const char *path, gboolean running, GPtrArray *exemaps)
{
  preload_exe_t *exe;

  g_return_val_if_fail (path, NULL);

  exe = g_malloc0 (sizeof (*exe));
  exe->path = g_strdup (path);
  exe->size = 0;
  exe->time = 0;
  exe->change_timestamp = state->time;
  if (running) {
    exe->update_time = exe->running_timestamp = state->last_running_timestamp;
    exe->maps_refresh_time = state->time;
  } else {
    exe->update_time = exe->running_timestamp = -1;
    exe->maps_refresh_time = -1;
  }
  if (!exemaps)
    exe->exemaps = g_ptr_array_new ();
  else
    exe->exemaps = exemaps;
  exe->lnprob = 0.0;
  exe->predicted_prob = 0.0;
  exe->cooccurs = g_ptr_array_new_with_free_func (g_free);
  g_ptr_array_foreach (exe->exemaps, (GFunc)exe_add_map_size, exe);
  exe->markovs = g_ptr_array_new ();
  return exe;
}

void
preload_exe_free (preload_exe_t *exe)
{
  g_return_if_fail (exe);

  if (exe->exemaps) {
    g_ptr_array_foreach (exe->exemaps, (GFunc)preload_exemap_free, NULL);
    g_ptr_array_free (exe->exemaps, TRUE);
    exe->exemaps = NULL;
  }
  if (exe->markovs) {
    g_ptr_array_foreach (exe->markovs, (GFunc)preload_markov_free, exe);
    g_ptr_array_free (exe->markovs, TRUE);
    exe->markovs = NULL;
  }
  if (exe->cooccurs) {
    g_ptr_array_free (exe->cooccurs, TRUE);
    exe->cooccurs = NULL;
  }
  if (exe->path) {
    g_free (exe->path);
    exe->path = NULL;
  }
  g_free (exe);
}

preload_exemap_t *
preload_exemap_new_from_exe (preload_exe_t *exe, preload_map_t *map)
{
  preload_exemap_t *exemap;

  g_return_val_if_fail (exe, NULL);
  g_return_val_if_fail (map, NULL);

  exemap = preload_exemap_new (map);
  g_ptr_array_add (exe->exemaps, exemap);
  exe_add_map_size (exemap, exe);
  return exemap;
}

void
preload_exe_merge_exemaps (preload_exe_t *exe, GPtrArray *fresh_exemaps)
{
  GHashTable *fresh_set;
  GHashTable *existing_set;
  guint i;

  if (!exe || !fresh_exemaps)
    return;

  fresh_set = g_hash_table_new (g_direct_hash, g_direct_equal);
  existing_set = g_hash_table_new (g_direct_hash, g_direct_equal);

  for (i = 0; i < fresh_exemaps->len; i++) {
    preload_exemap_t *em = g_ptr_array_index (fresh_exemaps, i);
    if (em && em->map)
      g_hash_table_insert (fresh_set, em->map, em);
  }

  /* Update existing exemaps via EMA and prune dead ones (< 0.05) */
  for (i = 0; i < exe->exemaps->len; ) {
    preload_exemap_t *em = g_ptr_array_index (exe->exemaps, i);
    if (!em || !em->map) {
      g_ptr_array_remove_index_fast (exe->exemaps, i);
      continue;
    }

    if (g_hash_table_contains (fresh_set, em->map)) {
      /* Observed again: reinforce probability toward 1.0 */
      em->prob = em->prob * 0.7 + 0.3 * 1.0;
      g_hash_table_insert (existing_set, em->map, em);
      i++;
    } else {
      /* Not mapped in this run (e.g. upgraded library or rare plugin): decay */
      em->prob *= 0.65;
      if (em->prob < 0.08) {
        preload_exemap_free (em, NULL);
        g_ptr_array_remove_index_fast (exe->exemaps, i);
      } else {
        g_hash_table_insert (existing_set, em->map, em);
        i++;
      }
    }
  }

  /* Add newly observed maps */
  for (i = 0; i < fresh_exemaps->len; i++) {
    preload_exemap_t *em = g_ptr_array_index (fresh_exemaps, i);
    if (em && em->map && !g_hash_table_contains (existing_set, em->map)) {
      preload_exemap_t *added = preload_exemap_new (em->map);
      added->prob = 0.75; /* New map starts with solid confidence */
      g_ptr_array_add (exe->exemaps, added);
      g_hash_table_insert (existing_set, added->map, added);
    }
  }

  g_hash_table_destroy (fresh_set);
  g_hash_table_destroy (existing_set);

  preload_exe_recalc_size (exe);
  exe->maps_refresh_time = state->time;
  exe->update_time = state->time;
}

void
preload_exe_record_cooccur (preload_exe_t *running_exe, preload_exe_t *launched_exe, double delta)
{
  guint i;
  guint min_idx = 0;
  double min_weight = 1e30;

  if (!running_exe || !launched_exe || running_exe == launched_exe || delta <= 0.0)
    return;
  if (!running_exe->cooccurs)
    running_exe->cooccurs = g_ptr_array_new_with_free_func (g_free);

  for (i = 0; i < running_exe->cooccurs->len; i++) {
    preload_cooccur_t *edge = g_ptr_array_index (running_exe->cooccurs, i);
    if (edge->target == launched_exe) {
      edge->weight += delta;
      return;
    }
    if (edge->weight < min_weight) {
      min_weight = edge->weight;
      min_idx = i;
    }
  }

  if (running_exe->cooccurs->len < PRELOAD_MAX_COOCCUR) {
    preload_cooccur_t *edge = g_new0 (preload_cooccur_t, 1);
    edge->target = launched_exe;
    edge->weight = delta;
    g_ptr_array_add (running_exe->cooccurs, edge);
  } else if (delta > min_weight * 0.5) {
    /* Replace weakest co-occurrence edge */
    preload_cooccur_t *edge = g_ptr_array_index (running_exe->cooccurs, min_idx);
    edge->target = launched_exe;
    edge->weight = delta;
  }
}

static void
remove_cooccur_target_cb (gpointer G_GNUC_UNUSED key, gpointer value, gpointer user_data)
{
  preload_exe_t *exe = (preload_exe_t *)value;
  preload_exe_t *removed = (preload_exe_t *)user_data;
  guint i;

  if (!exe || !exe->cooccurs)
    return;

  for (i = 0; i < exe->cooccurs->len; ) {
    preload_cooccur_t *edge = g_ptr_array_index (exe->cooccurs, i);
    if (edge->target == removed) {
      g_ptr_array_remove_index_fast (exe->cooccurs, i);
    } else {
      i++;
    }
  }
}

void
preload_exe_forget_cooccur (preload_exe_t *removed_exe)
{
  if (!removed_exe || !state->exes)
    return;
  g_hash_table_foreach (state->exes, remove_cooccur_target_cb, removed_exe);
}

void
preload_exe_apply_decay (preload_exe_t *exe, double factor)
{
  guint i;

  if (!exe || factor <= 0.0 || factor >= 1.0)
    return;

  exe->launch_score *= factor;
  exe->boot_score *= factor;
  exe->prefetch_hits *= factor;
  exe->prefetch_misses *= factor;

  if (exe->cooccurs) {
    for (i = 0; i < exe->cooccurs->len; ) {
      preload_cooccur_t *edge = g_ptr_array_index (exe->cooccurs, i);
      edge->weight *= factor;
      if (edge->weight < 1e-4) {
        g_ptr_array_remove_index_fast (exe->cooccurs, i);
      } else {
        i++;
      }
    }
  }
}

static void
shift_preload_markov_new (gpointer G_GNUC_UNUSED key, preload_exe_t *a, preload_exe_t *b)
{
  if (a != b)
    preload_markov_new (a, b, TRUE);
}

void
preload_state_register_exe (preload_exe_t *exe, gboolean create_markovs)
{
  g_return_if_fail (state->exes);

  g_return_if_fail (exe && exe->path);
  g_return_if_fail (!g_hash_table_lookup (state->exes, exe->path));

  exe->seq = ++(state->exe_seq);
  if (create_markovs && state->exes) {
    g_hash_table_foreach (state->exes, (GHFunc)shift_preload_markov_new, exe);
  }
  g_hash_table_insert (state->exes, exe->path, exe);
}

void
preload_state_unregister_exe (preload_exe_t *exe)
{
  g_return_if_fail (state->exes);
  g_return_if_fail (exe && exe->path);
  g_return_if_fail (g_hash_table_lookup (state->exes, exe->path));

  preload_exe_forget_cooccur (exe);
  g_hash_table_steal (state->exes, exe->path);

  preload_exe_free (exe);
}
