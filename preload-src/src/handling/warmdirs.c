/* warmdirs.c - Read-only hot cache directory warming (e.g. Chromium/CEF/IDE caches)
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "warmdirs.h"
#include "conf.h"
#include "map.h"
#include "state.h"
#include "time_utils.h"
#include "log.h"

#include <dirent.h>
#include <sys/stat.h>

#define WARMDIRS_RESCAN_INTERVAL_SEC     900
#define WARMDIRS_MAX_DEPTH               4
#define WARMDIRS_MAX_FILES_WALKED        32768
#define WARMDIRS_MIN_DIR_FILE_BYTES      (16UL * 1024UL)
#define WARMDIRS_MIN_EXPLICIT_FILE_BYTES 1024UL
#define WARMDIRS_MAX_DIR_FILE_BYTES      (64UL * 1024UL * 1024UL)
#define WARMDIRS_MAX_EXPLICIT_FILE_BYTES (512UL * 1024UL * 1024UL)
#define WARMDIRS_SLICE_BYTES             (16UL * 1024UL * 1024UL)

typedef struct _warm_scan_item_t
{
  char *path;
  size_t size;
  int64_t mtime;
  gboolean is_explicit;
} warm_scan_item_t;

static GPtrArray *warm_maps = NULL;     /* elements: preload_map_t* (unregistered, owned here) */
static GHashTable *warm_by_key = NULL;  /* key: preload_map_t* (path+off+len), value: preload_map_t* */
static uint32_t warm_logical_files = 0; /* distinct logical files represented in warm_maps */
static int64_t last_scan_boot = 0;
static gint64 warm_seq_counter = 1;

static void
warm_map_free_cb (gpointer data)
{
  preload_map_t *m = (preload_map_t *)data;
  if (m)
    preload_map_free (m);
}

static void
warm_scan_item_free (gpointer data)
{
  warm_scan_item_t *it = (warm_scan_item_t *)data;
  if (!it)
    return;
  g_free (it->path);
  g_free (it);
}

static gboolean
is_excluded_cache_filename (const char *name)
{
  static const char *const bad_exact[] = {
    "LOCK", "LOG", "LOG.old", "CURRENT", "index", NULL
  };
  static const char *const bad_prefixes[] = {
    ".org.chromium.", "MANIFEST-", "the-real-index", NULL
  };
  static const char *const bad_exts[] = {
    ".lock", ".tmp", ".temp", ".log", ".klog", ".pid", ".swp",
    "-journal", "-wal", "-shm",
    NULL
  };
  size_t len;

  if (!name || !*name)
    return TRUE;

  for (int i = 0; bad_exact[i] != NULL; i++) {
    if (strcmp (name, bad_exact[i]) == 0)
      return TRUE;
  }
  for (int i = 0; bad_prefixes[i] != NULL; i++) {
    if (strncmp (name, bad_prefixes[i], strlen (bad_prefixes[i])) == 0)
      return TRUE;
  }

  len = strlen (name);
  for (int i = 0; bad_exts[i] != NULL; i++) {
    size_t elen = strlen (bad_exts[i]);
    if (len > elen && g_ascii_strcasecmp (name + len - elen, bad_exts[i]) == 0)
      return TRUE;
  }

  return FALSE;
}

static void
walk_warmdir_recursive (const char *dir_path,
                        int depth,
                        int64_t min_mtime,
                        GPtrArray *items,
                        int *walked_count)
{
  DIR *dir;
  struct dirent *ent;

  if (!dir_path || depth > WARMDIRS_MAX_DEPTH || *walked_count >= WARMDIRS_MAX_FILES_WALKED)
    return;

  dir = opendir (dir_path);
  if (!dir)
    return;

  while ((ent = readdir (dir)) != NULL && *walked_count < WARMDIRS_MAX_FILES_WALKED) {
    const char *name = ent->d_name;
    if (name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0')))
      continue;

    char *full = g_build_filename (dir_path, name, NULL);
    struct stat st;
    if (lstat (full, &st) != 0) {
      g_free (full);
      continue;
    }

    if (S_ISLNK (st.st_mode)) {
      g_free (full);
      continue;
    }

    if (S_ISDIR (st.st_mode)) {
      walk_warmdir_recursive (full, depth + 1, min_mtime, items, walked_count);
      g_free (full);
      continue;
    }

    if (!S_ISREG (st.st_mode)) {
      g_free (full);
      continue;
    }

    (*walked_count)++;

    if (is_excluded_cache_filename (name)) {
      g_free (full);
      continue;
    }

    if ((size_t)st.st_size < WARMDIRS_MIN_DIR_FILE_BYTES ||
        (size_t)st.st_size > WARMDIRS_MAX_DIR_FILE_BYTES) {
      g_free (full);
      continue;
    }

    if (min_mtime > 0 && (int64_t)st.st_mtime < min_mtime) {
      g_free (full);
      continue;
    }

    warm_scan_item_t *it = g_new0 (warm_scan_item_t, 1);
    it->path = full; /* transfer ownership */
    it->size = (size_t)st.st_size;
    it->mtime = (int64_t)st.st_mtime;
    it->is_explicit = FALSE;
    g_ptr_array_add (items, it);
  }

  closedir (dir);
}

static gint
cmp_scan_item_priority (gconstpointer a, gconstpointer b)
{
  const warm_scan_item_t *ia = *(const warm_scan_item_t *const *)a;
  const warm_scan_item_t *ib = *(const warm_scan_item_t *const *)b;
  /* Explicitly configured single files (e.g. AppImage, SQLite index) always take priority */
  if (ia->is_explicit != ib->is_explicit)
    return ia->is_explicit ? -1 : 1;
  if (ia->mtime > ib->mtime) return -1;
  if (ia->mtime < ib->mtime) return 1;
  if (ia->size > ib->size) return -1;
  if (ia->size < ib->size) return 1;
  return 0;
}

static void
warmdirs_rescan (int64_t spare_ram_budget_kb)
{
  GPtrArray *items = g_ptr_array_new_with_free_func (warm_scan_item_free);
  GHashTable *seen_paths = g_hash_table_new (g_str_hash, g_str_equal);
  int walked = 0;
  int64_t now_wall = (int64_t)time (NULL);
  int64_t min_mtime = 0;

  if (conf->system.warmdirs_maxage_days > 0) {
    int64_t age_sec = (int64_t)conf->system.warmdirs_maxage_days * 86400LL;
    if (now_wall > age_sec)
      min_mtime = now_wall - age_sec;
  }

  if (conf->system.warmdirs) {
    for (int i = 0; conf->system.warmdirs[i] != NULL; i++) {
      char *entry = g_strdup (conf->system.warmdirs[i]);
      g_strstrip (entry);
      if (*entry == '/') {
        struct stat st;
        if (stat (entry, &st) == 0) {
          if (S_ISREG (st.st_mode)) {
            /* Explicit single file (e.g. .AppImage, global-messages-db.sqlite):
             * allow up to 512 MB and ignore maxage_days so static binaries still warm. */
            if ((size_t)st.st_size >= WARMDIRS_MIN_EXPLICIT_FILE_BYTES &&
                (size_t)st.st_size <= WARMDIRS_MAX_EXPLICIT_FILE_BYTES) {
              warm_scan_item_t *it = g_new0 (warm_scan_item_t, 1);
              it->path = g_strdup (entry);
              it->size = (size_t)st.st_size;
              it->mtime = (int64_t)st.st_mtime;
              it->is_explicit = TRUE;
              g_ptr_array_add (items, it);
              walked++;
            }
          } else if (S_ISDIR (st.st_mode)) {
            walk_warmdir_recursive (entry, 0, min_mtime, items, &walked);
          }
        }
      }
      g_free (entry);
    }
  }

  /* Prioritize explicit single files, then most recently modified (hot) cache entries */
  g_ptr_array_sort (items, cmp_scan_item_priority);

  /* Cap warmdirs total footprint to min(warmdirs_maxmb, 25% of spare RAM budget) */
  size_t max_bytes = (size_t)(conf->system.warmdirs_maxmb > 0 ? conf->system.warmdirs_maxmb : 512)
                     * 1024UL * 1024UL;
  if (spare_ram_budget_kb > 0) {
    size_t quarter_budget = ((size_t)spare_ram_budget_kb * 1024UL) / 4UL;
    if (quarter_budget < max_bytes)
      max_bytes = quarter_budget;
  }

  GPtrArray *new_maps = g_ptr_array_new_with_free_func (warm_map_free_cb);
  GHashTable *new_by_key = g_hash_table_new ((GHashFunc)preload_map_hash, (GEqualFunc)preload_map_equal);
  size_t total_bytes = 0;
  uint32_t logical_files = 0;

  for (guint i = 0; i < items->len; i++) {
    warm_scan_item_t *it = g_ptr_array_index (items, i);
    if (g_hash_table_contains (seen_paths, it->path))
      continue;
    if (total_bytes + it->size > max_bytes)
      continue;

    /* Slice large files (> 16 MB) into 16 MB extents so per-cycle iobudget (e.g. 32 MB)
     * streams them smoothly without disk stutter and mincore() skips warm slices. */
    size_t off = 0;
    const char *canonical_path = NULL;
    while (off < it->size) {
      size_t chunk = it->size - off;
      if (chunk > WARMDIRS_SLICE_BYTES)
        chunk = WARMDIRS_SLICE_BYTES;

      preload_map_t *m = preload_map_new (it->path, off, chunk);
      if (!m)
        break;

      preload_map_t *prev = warm_by_key ? g_hash_table_lookup (warm_by_key, m) : NULL;
      if (prev && prev->mtime == it->mtime) {
        m->seq = prev->seq;
        m->block = prev->block;
        m->dev = prev->dev;
        m->ino = prev->ino;
        m->mtime = prev->mtime;
        m->last_checked = prev->last_checked;
        m->last_prefetched = prev->last_prefetched;
        m->resident_ratio = prev->resident_ratio;
      } else {
        m->seq = warm_seq_counter++;
        m->mtime = it->mtime;
      }

      if (!canonical_path)
        canonical_path = m->path;

      g_ptr_array_add (new_maps, m);
      g_hash_table_insert (new_by_key, m, m);
      off += chunk;
    }

    if (canonical_path) {
      g_hash_table_add (seen_paths, (gpointer)canonical_path);
      total_bytes += it->size;
      logical_files++;
    }
  }

  g_hash_table_destroy (seen_paths);
  g_ptr_array_free (items, TRUE);

  if (warm_by_key)
    g_hash_table_destroy (warm_by_key);
  if (warm_maps)
    g_ptr_array_free (warm_maps, TRUE);

  warm_maps = new_maps;
  warm_by_key = new_by_key;
  warm_logical_files = logical_files;
  last_scan_boot = preload_get_boottime ();
  if (last_scan_boot <= 0)
    last_scan_boot = 1;

  g_debug ("[WarmDirs] Scanned %d files -> selected %u files (%u extents, %.1f MB / cap %.1f MB)",
           walked, warm_logical_files, warm_maps->len,
           (double)total_bytes / (1024.0 * 1024.0),
           (double)max_bytes / (1024.0 * 1024.0));
}

int
preload_warmdirs_tick (int64_t spare_ram_budget_kb,
                       size_t remaining_io_budget_bytes,
                       preload_readahead_stats_t *out_stats)
{
  preload_readahead_stats_t wd_stats;
  memset (&wd_stats, 0, sizeof (wd_stats));

  if (!conf->system.warmdirs || !conf->system.warmdirs[0] || spare_ram_budget_kb <= 0) {
    if (out_stats) *out_stats = wd_stats;
    return 0;
  }

  int64_t now_boot = preload_get_boottime ();
  if (now_boot <= 0)
    now_boot = 1;

  if (!warm_maps || last_scan_boot <= 0 ||
      now_boot < last_scan_boot ||
      (now_boot - last_scan_boot) >= WARMDIRS_RESCAN_INTERVAL_SEC) {
    warmdirs_rescan (spare_ram_budget_kb);
  }

  state->metrics.warmdirs_file_count = warm_logical_files;

  /* Respect per-cycle I/O budget: if main app maps already consumed the full cycle budget,
   * wait cleanly for the next cycle (0 in preload_readahead_budget means unlimited!). */
  if (!warm_maps || warm_maps->len == 0 || remaining_io_budget_bytes == 0) {
    if (out_stats) *out_stats = wd_stats;
    return 0;
  }

  int processed = preload_readahead_budget ((preload_map_t **)warm_maps->pdata,
                                            (int)warm_maps->len,
                                            remaining_io_budget_bytes,
                                            &wd_stats);

  state->metrics.warmdirs_warm_bytes = wd_stats.already_resident_bytes + wd_stats.prefetched_bytes;
  state->metrics.warmdirs_prefetched_bytes += wd_stats.prefetched_bytes;
  if (wd_stats.yielded_to_disk)
    state->metrics.session_yielded_cycles++;

  g_debug ("[WarmDirs] Readahead: %d cold files (%.1f MB read), %d resident (%.1f MB warm, %d probed)%s",
           wd_stats.files_processed,
           (double)wd_stats.prefetched_bytes / (1024.0 * 1024.0),
           wd_stats.files_skipped_resident,
           (double)wd_stats.already_resident_bytes / (1024.0 * 1024.0),
           wd_stats.files_probed_mincore,
           wd_stats.yielded_to_disk ? " [YIELDED]" : "");

  if (out_stats) *out_stats = wd_stats;
  return processed;
}

void
preload_warmdirs_invalidate (void)
{
  last_scan_boot = 0;
}

void
preload_warmdirs_cleanup (void)
{
  if (warm_by_key) {
    g_hash_table_destroy (warm_by_key);
    warm_by_key = NULL;
  }
  if (warm_maps) {
    g_ptr_array_free (warm_maps, TRUE);
    warm_maps = NULL;
  }
  warm_logical_files = 0;
  last_scan_boot = 0;
}

uint32_t
preload_warmdirs_file_count (void)
{
  return warm_logical_files;
}
