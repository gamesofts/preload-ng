/* state_io.c - Crash-safe, backward-compatible state persistence for preload
 *
 * Copyright (C) 2005,2008  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include <glib/gstdio.h>
#include "state_io.h"
#include "state.h"
#include "map.h"
#include "exe.h"
#include "markov.h"
#include "vomm.h"
#include "adaptive.h"
#include "log.h"

#define TAG_PRELOAD     "PRELOAD"
#define TAG_MAP         "MAP"
#define TAG_BADEXE      "BADEXE"
#define TAG_EXE         "EXE"
#define TAG_EXEMAP      "EXEMAP"
#define TAG_MARKOV      "MARKOV"
#define TAG_VOMM_NODE   "VOMMNODE"
#define TAG_EXEMETA     "EXEMETA"
#define TAG_COOCCUR     "COOCCUR"
#define TAG_METRICS     "METRICS"

#define READ_TAG_ERROR              "invalid tag"
#define READ_SYNTAX_ERROR           "invalid syntax"
#define READ_INDEX_ERROR            "invalid index"
#define READ_DUPLICATE_INDEX_ERROR  "duplicate index"
#define READ_DUPLICATE_OBJECT_ERROR "duplicate object"

typedef struct _read_context_t
{
  char *line;
  const char *errmsg;
  char *path;
  GHashTable *maps;
  GHashTable *exes;
  GHashTable *seen_exemaps; /* preload_exe_t* -> GHashTable(preload_map_t* -> preload_exemap_t*) */
  gpointer data;
  GError *err;
  char filebuf[FILELEN];
} read_context_t;

static void
read_map (read_context_t *rc)
{
  preload_map_t *map;
  gint64 i;
  int expansion;
  unsigned long offset, length;
  char *path;
  long long t_update_time;

  if (6 > sscanf (rc->line,
                  "%" G_GINT64_FORMAT " %lld %lu %lu %d %" FILELENSTR "s",
                  &i, &t_update_time, &offset, &length, &expansion, rc->filebuf)) {
    rc->errmsg = READ_SYNTAX_ERROR;
    return;
  }

  path = g_filename_from_uri (rc->filebuf, NULL, &(rc->err));
  if (!path)
    return;

  map = preload_map_new (path, (size_t)offset, (size_t)length);
  g_free (path);
  if (g_hash_table_lookup (rc->maps, (gpointer)(intptr_t)i)) {
    rc->errmsg = READ_DUPLICATE_INDEX_ERROR;
    goto err;
  }
  if (g_hash_table_lookup (state->maps, map)) {
    rc->errmsg = READ_DUPLICATE_OBJECT_ERROR;
    goto err;
  }

  map->update_time = (time_t)t_update_time;
  preload_map_ref (map);
  g_hash_table_insert (rc->maps, (gpointer)(intptr_t)i, map);
  return;

err:
  g_free (map->path);
  g_free (map);
}

static void
read_badexe (read_context_t *rc G_GNUC_UNUSED)
{
  /* Bad executables are probationary; drop them on startup. */
}

static void
read_exe (read_context_t *rc)
{
  preload_exe_t *exe;
  gint64 i;
  int expansion;
  char *path;
  long long t_update_time, t_time;

  if (5 > sscanf (rc->line,
                  "%" G_GINT64_FORMAT " %lld %lld %d %" FILELENSTR "s",
                  &i, &t_update_time, &t_time, &expansion, rc->filebuf)) {
    rc->errmsg = READ_SYNTAX_ERROR;
    return;
  }

  path = g_filename_from_uri (rc->filebuf, NULL, &(rc->err));
  if (!path)
    return;

  exe = preload_exe_new (path, FALSE, NULL);
  exe->change_timestamp = -1;
  g_free (path);
  if (g_hash_table_lookup (rc->exes, (gpointer)(intptr_t)i)) {
    rc->errmsg = READ_DUPLICATE_INDEX_ERROR;
    goto err;
  }
  if (g_hash_table_lookup (state->exes, exe->path)) {
    rc->errmsg = READ_DUPLICATE_OBJECT_ERROR;
    goto err;
  }

  exe->update_time = (time_t)t_update_time;
  exe->time = (time_t)t_time;
  g_hash_table_insert (rc->exes, (gpointer)(intptr_t)i, exe);
  preload_state_register_exe (exe, FALSE);
  return;

err:
  preload_exe_free (exe);
}

static void
read_exemap (read_context_t *rc)
{
  gint64 iexe, imap;
  preload_exe_t *exe;
  preload_map_t *map;
  preload_exemap_t *exemap;
  double prob;

  if (3 > sscanf (rc->line,
                  "%" G_GINT64_FORMAT " %" G_GINT64_FORMAT " %lg",
                  &iexe, &imap, &prob)) {
    rc->errmsg = READ_SYNTAX_ERROR;
    return;
  }

  exe = g_hash_table_lookup (rc->exes, (gpointer)(intptr_t)iexe);
  map = g_hash_table_lookup (rc->maps, (gpointer)(intptr_t)imap);
  if (!exe || !map) {
    rc->errmsg = READ_INDEX_ERROR;
    return;
  }

  GHashTable *exe_map_set = g_hash_table_lookup (rc->seen_exemaps, exe);
  if (!exe_map_set) {
    exe_map_set = g_hash_table_new (g_direct_hash, g_direct_equal);
    g_hash_table_insert (rc->seen_exemaps, exe, exe_map_set);
  }

  exemap = g_hash_table_lookup (exe_map_set, map);
  if (exemap) {
    if (prob > exemap->prob)
      exemap->prob = prob;
    return;
  }

  exemap = preload_exemap_new_from_exe (exe, map);
  exemap->prob = prob;
  g_hash_table_insert (exe_map_set, map, exemap);
}

static void
read_markov (read_context_t *rc)
{
  int markov_state, state_new;
  gint64 mtime;
  gint64 ia, ib;
  preload_exe_t *a, *b;
  preload_markov_t *markov;
  int n = 0;

  if (3 > sscanf (rc->line,
                  "%" G_GINT64_FORMAT " %" G_GINT64_FORMAT " %" G_GINT64_FORMAT "%n",
                  &ia, &ib, &mtime, &n)) {
    rc->errmsg = READ_SYNTAX_ERROR;
    return;
  }
  rc->line += n;

  a = g_hash_table_lookup (rc->exes, (gpointer)(intptr_t)ia);
  b = g_hash_table_lookup (rc->exes, (gpointer)(intptr_t)ib);
  if (!a || !b) {
    rc->errmsg = READ_INDEX_ERROR;
    return;
  }

  markov = preload_markov_new (a, b, FALSE);
  markov->time = mtime;

  for (markov_state = 0; markov_state < 4; markov_state++) {
    double x;
    if (1 > sscanf (rc->line, "%lg%n", &x, &n)) {
      rc->errmsg = READ_SYNTAX_ERROR;
      return;
    }
    rc->line += n;
    markov->time_to_leave[markov_state] = x;
  }
  for (markov_state = 0; markov_state < 4; markov_state++) {
    for (state_new = 0; state_new < 4; state_new++) {
      int x;
      if (1 > sscanf (rc->line, "%d%n", &x, &n)) {
        rc->errmsg = READ_SYNTAX_ERROR;
        return;
      }
      rc->line += n;
      markov->weight[markov_state][state_new] = x;
    }
  }
}

static void
read_vomm_node (read_context_t *rc)
{
  gint64 id, exe_seq, parent_id;
  double weight;

  /* Accepts both integer legacy counts and floating-point decayed weights */
  if (4 > sscanf (rc->line,
                  "%" G_GINT64_FORMAT " %" G_GINT64_FORMAT " %lg %" G_GINT64_FORMAT,
                  &id, &exe_seq, &weight, &parent_id)) {
    rc->errmsg = READ_SYNTAX_ERROR;
    return;
  }

  preload_exe_t *exe = g_hash_table_lookup (rc->exes, (gpointer)(intptr_t)exe_seq);
  if (!exe) {
    g_warning ("VOMM node references unknown exe seq %" G_GINT64_FORMAT ", skipping.", exe_seq);
    return;
  }

  vomm_import_node_weighted (id, exe, weight, parent_id);
}

static void
read_exemeta (read_context_t *rc)
{
  gint64 iexe;
  double launch_score, boot_score, hits, misses;
  double burst_score = 0.0, ema_reuse = 0.0;
  unsigned long long launch_count, ino;
  long long last_launch, mtime;
  int n = 0;
  preload_exe_t *exe;

  if (9 > sscanf (rc->line,
                  "%" G_GINT64_FORMAT " %lg %llu %lld %lg %lg %lg %llu %lld%n",
                  &iexe, &launch_score, &launch_count, &last_launch,
                  &boot_score, &hits, &misses, &ino, &mtime, &n)) {
    g_warning ("Skipping malformed EXEMETA line");
    return;
  }
  rc->line += n;

  /* Optional trailing burst_score and ema_reuse_interval (tolerates older formats) */
  if (sscanf (rc->line, "%lg %lg", &burst_score, &ema_reuse) < 2) {
    burst_score = 0.0;
    ema_reuse = 0.0;
  }

  exe = g_hash_table_lookup (rc->exes, (gpointer)(intptr_t)iexe);
  if (!exe)
    return;

  exe->launch_score = launch_score;
  exe->launch_count = (uint64_t)launch_count;
  exe->last_launch_time = (int64_t)last_launch;
  exe->boot_score = boot_score;
  exe->prefetch_hits = hits;
  exe->prefetch_misses = misses;
  exe->ino = (uint64_t)ino;
  exe->mtime = (int64_t)mtime;
  exe->burst_score = burst_score;
  exe->ema_reuse_interval = ema_reuse;
}

static void
read_cooccur (read_context_t *rc)
{
  gint64 isrc, idst;
  double weight;
  preload_exe_t *src, *dst;

  if (3 > sscanf (rc->line, "%" G_GINT64_FORMAT " %" G_GINT64_FORMAT " %lg",
                  &isrc, &idst, &weight)) {
    g_warning ("Skipping malformed COOCCUR line");
    return;
  }

  src = g_hash_table_lookup (rc->exes, (gpointer)(intptr_t)isrc);
  dst = g_hash_table_lookup (rc->exes, (gpointer)(intptr_t)idst);
  if (src && dst && weight > 0.0)
    preload_exe_record_cooccur (src, dst, weight);
}

static void
read_metrics (read_context_t *rc)
{
  preload_metrics_t *m = &state->metrics;
  unsigned long long tot_l = 0, pred_h = 0, hit_b = 0, tot_b = 0, warm_b = 0;
  unsigned long long prefetched_b = 0, yielded_c = 0;
  unsigned long long wd_files = 0, wd_warm_b = 0, wd_pref_b = 0;
  long long last_dec = 0, last_wall = 0;

  int parsed = sscanf (rc->line,
                       "%lg %lg %lg %lg %lg %lg %lg %lg %llu %llu %llu %llu %lg %lg %lld %lld %llu %llu %llu %llu %llu %llu",
                       &m->expert_weights[0], &m->expert_weights[1],
                       &m->expert_weights[2], &m->expert_weights[3],
                       &m->expert_ema_loss[0], &m->expert_ema_loss[1],
                       &m->expert_ema_loss[2], &m->expert_ema_loss[3],
                       &tot_l, &pred_h, &hit_b, &tot_b,
                       &m->ema_launch_hit_rate, &m->ema_byte_hit_rate,
                       &last_dec, &last_wall, &warm_b,
                       &prefetched_b, &yielded_c,
                       &wd_files, &wd_warm_b, &wd_pref_b);

  if (parsed >= 14) {
    m->total_launches = (uint64_t)tot_l;
    m->predicted_hits = (uint64_t)pred_h;
    m->cache_hit_bytes = (uint64_t)hit_b;
    m->cache_total_bytes = (uint64_t)tot_b;
    if (parsed >= 15)
      m->last_decay_time = (int64_t)last_dec;
    if (parsed >= 16)
      m->last_save_wall_time = (int64_t)last_wall;
    if (parsed >= 17)
      m->current_resident_cache_bytes = (uint64_t)warm_b;
    if (parsed >= 18)
      m->session_prefetched_bytes = (uint64_t)prefetched_b;
    if (parsed >= 19)
      m->session_yielded_cycles = (uint64_t)yielded_c;
    if (parsed >= 20)
      m->warmdirs_file_count = (uint32_t)wd_files;
    if (parsed >= 21)
      m->warmdirs_warm_bytes = (uint64_t)wd_warm_b;
    if (parsed >= 22)
      m->warmdirs_prefetched_bytes = (uint64_t)wd_pref_b;
  }
}

static void
set_markov_state_callback (gpointer data, gpointer G_GNUC_UNUSED user_data)
{
  preload_markov_t *markov = (preload_markov_t *)data;
  markov->state = markov_compute_state (markov);
}

static char *
read_state (GIOChannel *f)
{
  int lineno;
  GString *linebuf;
  GIOStatus s;
  char tag[32] = "";
  char *errmsg;

  read_context_t rc;
  memset (&rc, 0, sizeof (rc));

  rc.maps = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)preload_map_unref);
  rc.exes = g_hash_table_new (g_direct_hash, g_direct_equal);
  rc.seen_exemaps = g_hash_table_new_full (g_direct_hash, g_direct_equal, NULL, (GDestroyNotify)g_hash_table_destroy);

  linebuf = g_string_sized_new (FILELEN + 128);
  lineno = 0;

  while (!rc.err && !rc.errmsg) {
    s = g_io_channel_read_line_string (f, linebuf, NULL, &rc.err);
    if (s == G_IO_STATUS_AGAIN)
      continue;
    if (s == G_IO_STATUS_EOF || s == G_IO_STATUS_ERROR)
      break;

    lineno++;
    rc.line = linebuf->str;

    if (1 > sscanf (rc.line, "%31s", tag)) {
      rc.errmsg = READ_TAG_ERROR;
      break;
    }
    rc.line += strlen (tag);

    if (lineno == 1 && strcmp (tag, TAG_PRELOAD)) {
      g_warning ("State file has invalid header, ignoring it");
      break;
    }

    if (!strcmp (tag, TAG_PRELOAD)) {
      int major_ver_read;
      long long time_val;

      if (lineno != 1 || 2 > sscanf (rc.line, "%d.%*[^\t]\t%lld", &major_ver_read, &time_val)) {
        rc.errmsg = READ_SYNTAX_ERROR;
        break;
      }

      /* Support seamless migration from legacy 0.6.x AND native 2.x state files */
      int major_ver_run = (int)strtol (VERSION, NULL, 10);
      if (major_ver_read > major_ver_run && major_ver_read > 2) {
        g_warning ("State file is of a newer major version (%d), ignoring it", major_ver_read);
        break;
      }

      state->last_accounting_timestamp = state->time = (int64_t)time_val;
    }
    else if (!strcmp (tag, TAG_MAP))        read_map (&rc);
    else if (!strcmp (tag, TAG_BADEXE))     read_badexe (&rc);
    else if (!strcmp (tag, TAG_EXE))        read_exe (&rc);
    else if (!strcmp (tag, TAG_EXEMAP))     read_exemap (&rc);
    else if (!strcmp (tag, TAG_MARKOV))     read_markov (&rc);
    else if (!strcmp (tag, TAG_VOMM_NODE))  read_vomm_node (&rc);
    else if (!strcmp (tag, TAG_EXEMETA))    read_exemeta (&rc);
    else if (!strcmp (tag, TAG_COOCCUR))    read_cooccur (&rc);
    else if (!strcmp (tag, TAG_METRICS))    read_metrics (&rc);
    else if (linebuf->str[0] && linebuf->str[0] != '#') {
      rc.errmsg = READ_TAG_ERROR;
      break;
    }
  }

  g_string_free (linebuf, TRUE);
  g_hash_table_destroy (rc.seen_exemaps);
  g_hash_table_destroy (rc.exes);
  g_hash_table_destroy (rc.maps);

  if (rc.err)
    rc.errmsg = rc.err->message;
  if (rc.errmsg)
    errmsg = g_strdup_printf ("line %d: %s", lineno, rc.errmsg);
  else
    errmsg = NULL;
  if (rc.err)
    g_error_free (rc.err);

  if (!errmsg)
    preload_markov_foreach ((GFunc)set_markov_state_callback, NULL);

  vomm_import_done ();
  return errmsg;
}

char *
preload_state_read_file (const char *statefile)
{
  GIOChannel *f;
  GError *err = NULL;
  char *errmsg = NULL;

  if (!statefile || !*statefile)
    return NULL;

  g_message ("loading state from %s", statefile);

  f = g_io_channel_new_file (statefile, "r", &err);
  if (!f) {
    if (err->code == G_FILE_ERROR_ACCES) {
      errmsg = g_strdup_printf ("cannot open %s for reading: %s", statefile, err->message);
    } else {
      g_warning ("cannot open %s for reading, ignoring: %s", statefile, err->message);
    }
    g_error_free (err);
    return errmsg;
  }

  errmsg = read_state (f);
  g_io_channel_unref (f);

  if (errmsg) {
    char *full_msg = g_strdup_printf ("failed reading state from %s: %s", statefile, errmsg);
    g_free (errmsg);
    return full_msg;
  }

  g_debug ("loading state done");
  return NULL;
}

#define write_it(s) \
  if (wc->err || G_IO_STATUS_NORMAL != g_io_channel_write_chars (wc->f, s, -1, NULL, &(wc->err))) \
    return;
#define write_tag(tag) write_it (tag "\t")
#define write_string(string) write_it ((string)->str)
#define write_ln() write_it ("\n")

typedef struct _write_context_t
{
  GIOChannel *f;
  GString *line;
  GError *err;
} write_context_t;

static void
write_header (write_context_t *wc)
{
  write_tag (TAG_PRELOAD);
  g_string_printf (wc->line, "%s\t%" G_GINT64_FORMAT, VERSION, state->time);
  write_string (wc->line);
  write_ln ();
}

static void
write_map (preload_map_t *map, gpointer G_GNUC_UNUSED data, write_context_t *wc)
{
  char *uri = g_filename_to_uri (map->path, NULL, &(wc->err));
  if (!uri)
    return;

  write_tag (TAG_MAP);
  g_string_printf (wc->line,
                   "%" G_GINT64_FORMAT "\t%lld\t%lu\t%lu\t%d\t%s",
                   map->seq, (long long)map->update_time,
                   (unsigned long)map->offset, (unsigned long)map->length, -1, uri);
  write_string (wc->line);
  write_ln ();
  g_free (uri);
}

static void
write_badexe (gpointer key, gpointer value, gpointer user_data)
{
  char *path = (char *)key;
  int size_val = GPOINTER_TO_INT (value);
  write_context_t *wc = (write_context_t *)user_data;
  char *uri = g_filename_to_uri (path, NULL, &(wc->err));
  if (!uri)
    return;

  write_tag (TAG_BADEXE);
  g_string_printf (wc->line, "%d\t%d\t%s", size_val, -1, uri);
  write_string (wc->line);
  write_ln ();
  g_free (uri);
}

static void
write_exe (gpointer G_GNUC_UNUSED key, preload_exe_t *exe, write_context_t *wc)
{
  char *uri = g_filename_to_uri (exe->path, NULL, &(wc->err));
  if (!uri)
    return;

  write_tag (TAG_EXE);
  g_string_printf (wc->line,
                   "%" G_GINT64_FORMAT "\t%lld\t%lld\t%d\t%s",
                   exe->seq, (long long)exe->update_time, (long long)exe->time, -1, uri);
  write_string (wc->line);
  write_ln ();
  g_free (uri);
}

static void
write_exemap (gpointer data, gpointer user_data)
{
  preload_exemap_t *exemap = (preload_exemap_t *)data;
  struct { write_context_t *wc; preload_exe_t *exe; } *ctx = user_data;
  write_context_t *wc = ctx->wc;
  preload_exe_t *exe = ctx->exe;

  write_tag (TAG_EXEMAP);
  g_string_printf (wc->line,
                   "%" G_GINT64_FORMAT "\t%" G_GINT64_FORMAT "\t%lg",
                   exe->seq, exemap->map->seq, exemap->prob);
  write_string (wc->line);
  write_ln ();
}

static void
write_exe_exemaps (gpointer G_GNUC_UNUSED key, preload_exe_t *exe, write_context_t *wc)
{
  struct { write_context_t *wc; preload_exe_t *exe; } ctx = { wc, exe };
  preload_exe_foreach_exemap (exe, (GFunc)write_exemap, &ctx);
}

static void
write_exemeta (gpointer G_GNUC_UNUSED key, preload_exe_t *exe, write_context_t *wc)
{
  write_tag (TAG_EXEMETA);
  g_string_printf (wc->line,
                   "%" G_GINT64_FORMAT "\t%.6g\t%" G_GUINT64_FORMAT "\t%" G_GINT64_FORMAT
                   "\t%.6g\t%.6g\t%.6g\t%" G_GUINT64_FORMAT "\t%" G_GINT64_FORMAT
                   "\t%.6g\t%.6g",
                   exe->seq, exe->launch_score, exe->launch_count, exe->last_launch_time,
                   exe->boot_score, exe->prefetch_hits, exe->prefetch_misses,
                   exe->ino, exe->mtime, exe->burst_score, exe->ema_reuse_interval);
  write_string (wc->line);
  write_ln ();
}

static void
write_exe_cooccurs (gpointer G_GNUC_UNUSED key, preload_exe_t *exe, write_context_t *wc)
{
  if (!exe || !exe->cooccurs)
    return;
  for (guint i = 0; i < exe->cooccurs->len; i++) {
    preload_cooccur_t *edge = g_ptr_array_index (exe->cooccurs, i);
    if (!edge || !edge->target || edge->weight <= 0.0)
      continue;
    write_tag (TAG_COOCCUR);
    g_string_printf (wc->line,
                     "%" G_GINT64_FORMAT "\t%" G_GINT64_FORMAT "\t%.6g",
                     exe->seq, edge->target->seq, edge->weight);
    write_string (wc->line);
    write_ln ();
  }
}

static void
write_markov (preload_markov_t *markov, write_context_t *wc)
{
  int ms, sn;

  write_tag (TAG_MARKOV);
  g_string_printf (wc->line,
                   "%" G_GINT64_FORMAT "\t%" G_GINT64_FORMAT "\t%" G_GINT64_FORMAT,
                   markov->a->seq, markov->b->seq, markov->time);
  write_string (wc->line);

  for (ms = 0; ms < 4; ms++) {
    g_string_printf (wc->line, "\t%lg", markov->time_to_leave[ms]);
    write_string (wc->line);
  }
  for (ms = 0; ms < 4; ms++) {
    for (sn = 0; sn < 4; sn++) {
      g_string_printf (wc->line, "\t%d", markov->weight[ms][sn]);
      write_string (wc->line);
    }
  }
  write_ln ();
}

static void
write_vomm_node_weighted_cb (gint64 id, gint64 exe_seq, double weight, gint64 parent_id, gpointer user_data)
{
  write_context_t *wc = (write_context_t *)user_data;

  write_tag (TAG_VOMM_NODE);
  g_string_printf (wc->line,
                   "%" G_GINT64_FORMAT "\t%" G_GINT64_FORMAT "\t%.6g\t%" G_GINT64_FORMAT,
                   id, exe_seq, weight, parent_id);
  write_string (wc->line);
  write_ln ();
}

static void
write_metrics (write_context_t *wc)
{
  preload_metrics_t *m = &state->metrics;
  int64_t save_wall = (m->last_save_wall_time > 0) ? m->last_save_wall_time : (int64_t)time (NULL);

  write_tag (TAG_METRICS);
  g_string_printf (wc->line,
                   "%.6g\t%.6g\t%.6g\t%.6g\t%.6g\t%.6g\t%.6g\t%.6g\t"
                   "%" G_GUINT64_FORMAT "\t%" G_GUINT64_FORMAT "\t"
                   "%" G_GUINT64_FORMAT "\t%" G_GUINT64_FORMAT "\t"
                   "%.6g\t%.6g\t%" G_GINT64_FORMAT "\t%" G_GINT64_FORMAT "\t%" G_GUINT64_FORMAT
                   "\t%" G_GUINT64_FORMAT "\t%" G_GUINT64_FORMAT
                   "\t%u\t%" G_GUINT64_FORMAT "\t%" G_GUINT64_FORMAT,
                   m->expert_weights[0], m->expert_weights[1],
                   m->expert_weights[2], m->expert_weights[3],
                   m->expert_ema_loss[0], m->expert_ema_loss[1],
                   m->expert_ema_loss[2], m->expert_ema_loss[3],
                   m->total_launches, m->predicted_hits,
                   m->cache_hit_bytes, m->cache_total_bytes,
                   m->ema_launch_hit_rate, m->ema_byte_hit_rate,
                   m->last_decay_time, save_wall,
                   m->current_resident_cache_bytes,
                   m->session_prefetched_bytes,
                   m->session_yielded_cycles,
                   m->warmdirs_file_count,
                   m->warmdirs_warm_bytes,
                   m->warmdirs_prefetched_bytes);
  write_string (wc->line);
  write_ln ();
}

static char *
write_state (GIOChannel *f)
{
  write_context_t wc;

  wc.f = f;
  wc.line = g_string_sized_new (256);
  wc.err = NULL;

  write_header (&wc);
  if (!wc.err) g_hash_table_foreach (state->maps, (GHFunc)write_map, &wc);
  if (!wc.err) g_hash_table_foreach (state->bad_exes, (GHFunc)write_badexe, &wc);
  if (!wc.err) g_hash_table_foreach (state->exes, (GHFunc)write_exe, &wc);
  if (!wc.err) g_hash_table_foreach (state->exes, (GHFunc)write_exe_exemaps, &wc);
  if (!wc.err) g_hash_table_foreach (state->exes, (GHFunc)write_exemeta, &wc);
  if (!wc.err) g_hash_table_foreach (state->exes, (GHFunc)write_exe_cooccurs, &wc);
  if (!wc.err) preload_markov_foreach ((GFunc)write_markov, &wc);
  if (!wc.err) vomm_export_state_weighted (write_vomm_node_weighted_cb, &wc);
  if (!wc.err) write_metrics (&wc);

  if (!wc.err)
    g_io_channel_flush (f, &wc.err);

  g_string_free (wc.line, TRUE);
  if (wc.err) {
    char *tmp = g_strdup (wc.err->message);
    g_error_free (wc.err);
    return tmp;
  }
  return NULL;
}

static void
fsync_parent_dir (const char *filepath)
{
  char *dir = g_path_get_dirname (filepath);
  int dfd = open (dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd >= 0) {
    (void)fsync (dfd);
    close (dfd);
  }
  g_free (dir);
}

char *
preload_state_write_file (const char *statefile)
{
  int fd;
  GIOChannel *f;
  char *tmpfile;
  char *errmsg = NULL;

  if (!statefile || !*statefile)
    return NULL;

  g_message ("saving state to %s", statefile);

  tmpfile = g_strconcat (statefile, ".tmp", NULL);

  fd = open (tmpfile, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  if (fd < 0 && errno == EEXIST) {
    if (g_unlink (tmpfile) == 0)
      fd = open (tmpfile, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
  }

  if (fd < 0) {
    errmsg = g_strdup_printf ("cannot open %s for writing: %s", tmpfile, strerror (errno));
    g_free (tmpfile);
    return errmsg;
  }

  /* Explicitly ensure 0644 regardless of daemon umask so `preload --stats` works without sudo */
  (void)fchmod (fd, 0644);

  f = g_io_channel_unix_new (fd);
  errmsg = write_state (f);
  g_io_channel_unref (f);

  if (errmsg) {
    g_unlink (tmpfile);
    close (fd);
    g_free (tmpfile);
    return errmsg;
  }

  /* Ensure data hits platter before atomic rename (prevents 0-byte state on power loss) */
  (void)fsync (fd);
  close (fd);

  if (g_rename (tmpfile, statefile) < 0) {
    errmsg = g_strdup_printf ("failed to rename %s to %s: %s",
                              tmpfile, statefile, strerror (errno));
    g_unlink (tmpfile);
  } else {
    fsync_parent_dir (statefile);
    g_debug ("successfully renamed %s to %s", tmpfile, statefile);
  }

  g_free (tmpfile);
  g_debug ("saving state done");
  return errmsg;
}
