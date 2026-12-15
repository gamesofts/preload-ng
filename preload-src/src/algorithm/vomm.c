/* vomm.c - Bounded Suffix-Tree Variable Order Markov Model (PPM-C with Aging)
 *
 * Copyright (C) 2025-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "vomm.h"
#include "log.h"
#include "conf.h"
#include "state.h"
#include "exe.h"

#include <math.h>

/* Maximum context depth (order 4 captures workflows like A -> B -> C -> D) */
#define MAX_VOMM_DEPTH      4
/* Hard ceiling on total tree nodes so RAM stays bounded over years of use */
#define MAX_VOMM_NODES      8192
/* Prune decayed edges below this weight */
#define VOMM_MIN_WEIGHT     0.01

struct _vomm_node_t {
  preload_exe_t *exe;
  GHashTable *children;      /* Key: exe path string (owned), Value: vomm_node_t* (owned) */
  double weight;             /* Exponentially decayed occurrence/transition count */
  int depth;                 /* 0 = root, 1..MAX_VOMM_DEPTH */
  struct _vomm_node_t *parent;
};

struct _vomm_system_t {
  vomm_node_t *root;
  GPtrArray *history;        /* Ring/sliding window of recent preload_exe_t* (max MAX_VOMM_DEPTH) */
  int node_count;            /* Total non-root nodes currently allocated */
};

static struct _vomm_system_t vomm_system = {0};

static void vomm_node_free (gpointer data);

static vomm_node_t *
vomm_node_new (preload_exe_t *exe, vomm_node_t *parent, int depth)
{
  vomm_node_t *node = g_malloc0 (sizeof (vomm_node_t));
  node->exe = exe;
  node->children = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, vomm_node_free);
  node->weight = 0.0;
  node->depth = depth;
  node->parent = parent;
  if (parent != NULL)
    vomm_system.node_count++;
  return node;
}

static void
vomm_node_free (gpointer data)
{
  vomm_node_t *node = (vomm_node_t *)data;
  if (!node) return;
  if (node->children)
    g_hash_table_destroy (node->children);
  if (node->parent != NULL && vomm_system.node_count > 0)
    vomm_system.node_count--;
  g_free (node);
}

static vomm_node_t *
vomm_ensure_child (vomm_node_t *parent, preload_exe_t *exe)
{
  vomm_node_t *node;

  if (!parent || !exe || !exe->path)
    return NULL;

  node = g_hash_table_lookup (parent->children, exe->path);
  if (!node) {
    if (parent->depth >= MAX_VOMM_DEPTH)
      return NULL;
    if (vomm_system.node_count >= MAX_VOMM_NODES && parent->depth >= 2) {
      /* Protect memory ceiling: allow root unigrams/bigrams, skip deep branch creation */
      return NULL;
    }
    node = vomm_node_new (exe, parent, parent->depth + 1);
    g_hash_table_insert (parent->children, g_strdup (exe->path), node);
  }

  return node;
}

static void
vomm_remove_exe_from_node (vomm_node_t *node, preload_exe_t *exe)
{
  GHashTableIter iter;
  gpointer key, value;

  if (!node || !node->children || !exe)
    return;

  g_hash_table_iter_init (&iter, node->children);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    vomm_node_t *child = (vomm_node_t *)value;
    if (child->exe == exe) {
      g_hash_table_iter_remove (&iter);
    } else {
      vomm_remove_exe_from_node (child, exe);
    }
  }
}

gboolean
vomm_init (void)
{
  if (vomm_system.root)
    vomm_cleanup ();

  g_debug ("[VOMM] Initializing bounded Suffix-Tree PPM-C model (max_depth=%d)", MAX_VOMM_DEPTH);
  vomm_system.node_count = 0;
  vomm_system.root = vomm_node_new (NULL, NULL, 0);
  vomm_system.history = g_ptr_array_new ();
  return TRUE;
}

gboolean
vomm_is_initialized (void)
{
  return vomm_system.root != NULL;
}

gboolean
vomm_has_model (void)
{
  GHashTableIter iter;
  gpointer key, value;

  if (!vomm_system.root || !vomm_system.root->children)
    return FALSE;

  g_hash_table_iter_init (&iter, vomm_system.root->children);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    vomm_node_t *child = (vomm_node_t *)value;
    if (child->weight > 0.0 ||
        (child->children && g_hash_table_size (child->children) > 0)) {
      return TRUE;
    }
  }
  return FALSE;
}

void
vomm_forget_exe (preload_exe_t *exe)
{
  if (!exe)
    return;

  if (vomm_system.history) {
    for (guint i = 0; i < vomm_system.history->len; ) {
      if (g_ptr_array_index (vomm_system.history, i) == exe) {
        g_ptr_array_remove_index (vomm_system.history, i);
      } else {
        i++;
      }
    }
  }

  if (vomm_system.root)
    vomm_remove_exe_from_node (vomm_system.root, exe);
}

void
vomm_cleanup (void)
{
  if (vomm_system.root) {
    vomm_node_free (vomm_system.root);
    vomm_system.root = NULL;
  }
  if (vomm_system.history) {
    g_ptr_array_free (vomm_system.history, TRUE);
    vomm_system.history = NULL;
  }
  vomm_system.node_count = 0;
}

static void
vomm_decay_node (vomm_node_t *node, double factor)
{
  GHashTableIter iter;
  gpointer key, value;

  if (!node || !node->children)
    return;

  g_hash_table_iter_init (&iter, node->children);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    vomm_node_t *child = (vomm_node_t *)value;
    child->weight *= factor;
    vomm_decay_node (child, factor);

    if (child->weight < VOMM_MIN_WEIGHT && g_hash_table_size (child->children) == 0) {
      g_hash_table_iter_remove (&iter);
    }
  }
}

void
vomm_apply_decay (double factor)
{
  if (!vomm_system.root || factor <= 0.0 || factor >= 1.0)
    return;
  vomm_decay_node (vomm_system.root, factor);
}

/*
 * True Bounded Suffix-Tree Update:
 * Given recent history [h_0, h_1, ..., h_{m-1}] and new launch `exe`:
 *   - Order 0 (unigram): root -> exe
 *   - Order 1 (bigram):  root -> h_{m-1} -> exe
 *   - Order 2 (trigram): root -> h_{m-2} -> h_{m-1} -> exe
 *   - ... up to Order (MAX_VOMM_DEPTH - 1)
 *
 * Every context of length 0..3 is cleanly updated without EVER growing past MAX_VOMM_DEPTH.
 */
void
vomm_update (preload_exe_t *exe)
{
  guint hist_len;
  guint max_ctx;

  if (!exe || !exe->path || !vomm_system.root)
    return;

  g_debug ("[VOMM] Update: %s", exe->path);

  /* 1. Unigram (Order 0): root -> exe */
  vomm_node_t *uni = vomm_ensure_child (vomm_system.root, exe);
  if (uni)
    uni->weight += 1.0;

  /* 2. Collapse consecutive self-repeats (A -> A -> A) so a periodic background
   *    utility cannot flush the user's real multi-app workflow suffix context. */
  hist_len = vomm_system.history ? vomm_system.history->len : 0;
  if (hist_len > 0 && g_ptr_array_index (vomm_system.history, hist_len - 1) == exe)
    return;

  /* 3. Suffix transitions (Order 1 .. MAX_VOMM_DEPTH - 1) */
  max_ctx = hist_len;
  if (max_ctx > (guint)(MAX_VOMM_DEPTH - 1))
    max_ctx = (guint)(MAX_VOMM_DEPTH - 1);

  for (guint ctx_len = 1; ctx_len <= max_ctx; ctx_len++) {
    vomm_node_t *cur = vomm_system.root;
    guint start = hist_len - ctx_len;

    for (guint i = start; i < hist_len && cur != NULL; i++) {
      preload_exe_t *h_exe = g_ptr_array_index (vomm_system.history, i);
      cur = vomm_ensure_child (cur, h_exe);
    }

    if (cur) {
      vomm_node_t *target = vomm_ensure_child (cur, exe);
      if (target)
        target->weight += 1.0;
    }
  }

  /* 3. Append exe to sliding history window */
  if (!vomm_system.history)
    vomm_system.history = g_ptr_array_new ();

  g_ptr_array_add (vomm_system.history, exe);
  while (vomm_system.history->len > MAX_VOMM_DEPTH)
    g_ptr_array_remove_index (vomm_system.history, 0);
}

/* Look up context node for suffix history[start .. hist_len - 1] */
static vomm_node_t *
vomm_find_context (guint ctx_len)
{
  guint hist_len;
  vomm_node_t *cur;

  if (!vomm_system.root || !vomm_system.history)
    return NULL;

  hist_len = vomm_system.history->len;
  if (ctx_len == 0)
    return vomm_system.root;
  if (ctx_len > hist_len)
    return NULL;

  cur = vomm_system.root;
  for (guint i = hist_len - ctx_len; i < hist_len; i++) {
    preload_exe_t *h_exe = g_ptr_array_index (vomm_system.history, i);
    if (!h_exe || !h_exe->path)
      return NULL;
    cur = g_hash_table_lookup (cur->children, h_exe->path);
    if (!cur)
      return NULL;
  }
  return cur;
}

/*
 * Calibrated PPM-C Escape-Blended Multi-Order Prediction:
 *
 * Starts from the longest available suffix context (up to order MAX_VOMM_DEPTH - 1)
 * and backs off smoothly down to order 0 (unigram) using PPM-C escape probability:
 *
 *   escape(u) = distinct_children(u) / (total_weight(u) + distinct_children(u))
 *   P(child | u) = weight(child) / (total_weight(u) + distinct_children(u))
 *
 * Non-running candidate probabilities are accumulated cleanly in [0, 1).
 */
void
vomm_predict_calibrated (gboolean standalone_bid)
{
  GHashTable *probs;
  GHashTableIter iter;
  gpointer key, value;
  double rem_mass = 1.0;
  guint max_ctx;

  if (!vomm_system.root)
    return;

  probs = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, g_free);

  max_ctx = vomm_system.history ? vomm_system.history->len : 0;
  if (max_ctx > (guint)(MAX_VOMM_DEPTH - 1))
    max_ctx = (guint)(MAX_VOMM_DEPTH - 1);

  /* Back off from deepest matching context (order K) down to order 0 (unigram) */
  for (int ctx_len = (int)max_ctx; ctx_len >= 0 && rem_mass > 1e-4; ctx_len--) {
    vomm_node_t *ctx_node = vomm_find_context ((guint)ctx_len);
    double total_w = 0.0;
    int distinct = 0;

    if (!ctx_node || !ctx_node->children)
      continue;

    g_hash_table_iter_init (&iter, ctx_node->children);
    while (g_hash_table_iter_next (&iter, &key, &value)) {
      vomm_node_t *child = (vomm_node_t *)value;
      if (!child->exe || exe_is_running (child->exe) || child->weight <= 0.0)
        continue;
      total_w += child->weight;
      distinct++;
    }

    if (distinct == 0 || total_w <= 0.0)
      continue;

    /* At order 0 (root unigram), distribute all remaining mass; at deeper orders,
     * reserve PPM-C escape mass = distinct / (total_w + distinct) for shorter suffixes. */
    double denom = (ctx_len > 0) ? (total_w + (double)distinct) : total_w;
    double escape = (ctx_len > 0) ? ((double)distinct / denom) : 0.0;

    g_hash_table_iter_init (&iter, ctx_node->children);
    while (g_hash_table_iter_next (&iter, &key, &value)) {
      vomm_node_t *child = (vomm_node_t *)value;
      double contrib;
      double *acc;

      if (!child->exe || exe_is_running (child->exe) || child->weight <= 0.0)
        continue;

      contrib = rem_mass * (child->weight / denom);
      acc = g_hash_table_lookup (probs, child->exe);
      if (!acc) {
        acc = g_new0 (double, 1);
        g_hash_table_insert (probs, child->exe, acc);
      }
      *acc += contrib;
    }

    rem_mass *= escape;
  }

  /* Write calibrated probabilities to each candidate exe */
  g_hash_table_iter_init (&iter, probs);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)key;
    double p = *(double *)value;

    if (p > 0.99) p = 0.99;
    if (p < 0.0)  p = 0.0;

    exe->expert_probs[PRELOAD_EXPERT_VOMM] = p;
    if (standalone_bid && p > 0.0) {
      exe->predicted_prob = p;
      exe->lnprob += log (1.0 - p);
    }
  }

  g_hash_table_destroy (probs);
}

void
vomm_predict (void)
{
  vomm_predict_calibrated (TRUE);
}

void
vomm_hydrate_from_state (void)
{
  GHashTableIter iter;
  gpointer key, value;
  int hydrated_count = 0;

  if (!vomm_system.root || !state->exes)
    return;

  g_debug ("[VOMM] Hydrating from legacy Markov state...");

  g_hash_table_iter_init (&iter, state->exes);
  while (g_hash_table_iter_next (&iter, &key, &value)) {
    preload_exe_t *exe = (preload_exe_t *)value;
    if (!exe)
      continue;

    if (exe->time > 0 || exe->launch_score > 0.0) {
      vomm_node_t *uni = vomm_ensure_child (vomm_system.root, exe);
      if (uni) {
        double seed = (exe->launch_score > 0.0) ? exe->launch_score : 1.0;
        uni->weight += seed;
      }
    }

    if (!exe->markovs)
      continue;

    for (guint i = 0; i < exe->markovs->len; i++) {
      preload_markov_t *mk = g_ptr_array_index (exe->markovs, i);
      preload_exe_t *other = (mk->a == exe) ? mk->b : mk->a;
      int count;

      if (!other)
        continue;

      count = (mk->a == exe) ? mk->weight[1][3] : mk->weight[2][3];
      if (count > 0) {
        vomm_node_t *src_node = vomm_ensure_child (vomm_system.root, exe);
        vomm_node_t *dst_node = vomm_ensure_child (src_node, other);
        if (dst_node) {
          dst_node->weight += (double)count;
          hydrated_count++;
        }
      }
    }
  }

  g_debug ("[VOMM] Hydration complete. Imported %d transitions.", hydrated_count);
}

/* --- Persistence Implementation --- */

static gint64 export_node_id_counter = 0;

static void
vomm_node_export_recursive_int (vomm_node_t *node, gint64 parent_id, VommNodeWriter writer, gpointer user_data)
{
  if (!node) return;

  gint64 current_id = (node == vomm_system.root) ? 0 : ++export_node_id_counter;

  if (node != vomm_system.root && node->exe) {
    int rounded = (int)llround (node->weight);
    if (rounded <= 0 && node->weight > 0.0)
      rounded = 1;
    writer (current_id, node->exe->seq, rounded, parent_id, user_data);
  }

  if (node->children) {
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init (&iter, node->children);
    while (g_hash_table_iter_next (&iter, &key, &value)) {
      vomm_node_export_recursive_int ((vomm_node_t *)value, current_id, writer, user_data);
    }
  }
}

static void
vomm_node_export_recursive_weighted (vomm_node_t *node, gint64 parent_id, VommNodeWeightWriter writer, gpointer user_data)
{
  if (!node) return;

  gint64 current_id = (node == vomm_system.root) ? 0 : ++export_node_id_counter;

  if (node != vomm_system.root && node->exe) {
    writer (current_id, node->exe->seq, node->weight, parent_id, user_data);
  }

  if (node->children) {
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init (&iter, node->children);
    while (g_hash_table_iter_next (&iter, &key, &value)) {
      vomm_node_export_recursive_weighted ((vomm_node_t *)value, current_id, writer, user_data);
    }
  }
}

void
vomm_export_state (VommNodeWriter writer, gpointer user_data)
{
  if (!writer || !vomm_system.root) return;
  export_node_id_counter = 0;
  vomm_node_export_recursive_int (vomm_system.root, -1, writer, user_data);
}

void
vomm_export_state_weighted (VommNodeWeightWriter writer, gpointer user_data)
{
  if (!writer || !vomm_system.root) return;
  export_node_id_counter = 0;
  vomm_node_export_recursive_weighted (vomm_system.root, -1, writer, user_data);
}

static GHashTable *import_node_map = NULL;

static void
vomm_import_remember_node (gint64 id, vomm_node_t *node)
{
  gint64 *key = g_new (gint64, 1);
  *key = id;
  g_hash_table_insert (import_node_map, key, node);
}

void
vomm_import_node_weighted (gint64 id, preload_exe_t *exe, double weight, gint64 parent_id)
{
  if (!vomm_system.root)
    vomm_init ();

  if (import_node_map == NULL) {
    import_node_map = g_hash_table_new_full (g_int64_hash, g_int64_equal, g_free, NULL);
    vomm_import_remember_node (0, vomm_system.root);
  }

  vomm_node_t *parent_node = g_hash_table_lookup (import_node_map, &parent_id);
  if (!parent_node) {
    g_warning ("[VOMM] Orphan node id=%" G_GINT64_FORMAT ", parent=%" G_GINT64_FORMAT " not found. Skipping.",
               id, parent_id);
    return;
  }

  if (!exe) {
    g_warning ("[VOMM] Node id=%" G_GINT64_FORMAT " has no exe. Skipping.", id);
    return;
  }

  vomm_node_t *node = vomm_ensure_child (parent_node, exe);
  if (!node)
    return;
  node->weight = weight;
  vomm_import_remember_node (id, node);
}

void
vomm_import_node (gint64 id, preload_exe_t *exe, int count, gint64 parent_id)
{
  vomm_import_node_weighted (id, exe, (double)count, parent_id);
}

void
vomm_import_done (void)
{
  if (import_node_map) {
    g_hash_table_destroy (import_node_map);
    import_node_map = NULL;
  }
}
