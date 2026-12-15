/* vomm.h - Bounded Suffix-Tree Variable Order Markov Model (PPM-C)
 *
 * Copyright (C) 2025-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#ifndef VOMM_H
#define VOMM_H

#include <glib.h>
#include "exe.h"

/* Opaque VOMM Node structure */
typedef struct _vomm_node_t vomm_node_t;

/* Initialize the VOMM system */
gboolean vomm_init (void);

/* Check if VOMM system has been initialized */
gboolean vomm_is_initialized (void);

/* Check if VOMM has any learned unigram/transition model */
gboolean vomm_has_model (void);

/* Remove references to an executable before it is freed */
void vomm_forget_exe (preload_exe_t *exe);

/* Clean up VOMM memory */
void vomm_cleanup (void);

/* Update the VOMM suffix tree with a new execution event (order 0..MAX_VOMM_DEPTH) */
void vomm_update (preload_exe_t *exe);

/* Apply exponential aging factor (0 < factor < 1) and prune near-zero nodes */
void vomm_apply_decay (double factor);

/* Compute calibrated PPM-C probability estimates into each exe's expert_probs[PRELOAD_EXPERT_VOMM]
 * (or directly into exe->lnprob when standalone_bid is TRUE). */
void vomm_predict_calibrated (gboolean standalone_bid);

/* Standalone VOMM prediction entry point (updates exe->lnprob) */
void vomm_predict (void);

/* Hydrate VOMM model from legacy Markov state */
void vomm_hydrate_from_state (void);

/* Persistence Helpers */
typedef void (*VommNodeWriter)(gint64 id, gint64 exe_seq, int count, gint64 parent_id, gpointer user_data);
typedef void (*VommNodeWeightWriter)(gint64 id, gint64 exe_seq, double weight, gint64 parent_id, gpointer user_data);

/* Export tree structure (legacy int count writer + float weight writer) */
void vomm_export_state (VommNodeWriter writer, gpointer user_data);
void vomm_export_state_weighted (VommNodeWeightWriter writer, gpointer user_data);

/* Import nodes during state load */
void vomm_import_node (gint64 id, preload_exe_t *exe, int count, gint64 parent_id);
void vomm_import_node_weighted (gint64 id, preload_exe_t *exe, double weight, gint64 parent_id);
void vomm_import_done (void);

#endif /* VOMM_H */
