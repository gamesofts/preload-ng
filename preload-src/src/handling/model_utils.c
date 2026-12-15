/* model_utils.c - Model validation, upgrade invalidation, and cleanup utilities
 *
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "model_utils.h"
#include "log.h"
#include "state.h"
#include "exe.h"
#include "vomm.h"

#include <sys/stat.h>

int
preload_validate_exe (const char *path, ino_t last_inode, time_t last_mtime)
{
  struct stat st;

  if (!path || *path != '/')
    return -1;

  if (stat (path, &st) != 0) {
    if (errno == ENOENT || errno == ENOTDIR)
      return -1;
    g_debug ("stat(%s) failed: %s - assuming valid", path, strerror (errno));
    return 0;
  }

  if (!S_ISREG (st.st_mode))
    return -1;

  if (last_inode != 0 && st.st_ino != last_inode) {
    g_debug ("File %s has different inode (was %lu, now %lu) - replaced",
             path, (unsigned long)last_inode, (unsigned long)st.st_ino);
    return 1;
  }

  if (last_mtime != 0 && st.st_mtime > last_mtime) {
    g_debug ("File %s has newer mtime - replaced", path);
    return 1;
  }

  return 0;
}

int
preload_validate_map (const char *path)
{
  struct stat st;

  if (!path || *path != '/')
    return 0;

  if (strncmp (path, "/proc/", 6) == 0 ||
      strncmp (path, "/sys/", 5) == 0 ||
      strncmp (path, "/dev/", 5) == 0) {
    return 1;
  }

  if (stat (path, &st) != 0) {
    if (errno == ENOENT || errno == ENOTDIR)
      return 0;
    return 1;
  }

  return 1;
}

typedef struct {
  GSList *exes_to_remove;
  int removed_count;
} cleanup_context_t;

static void
check_exe_validity (gpointer G_GNUC_UNUSED key, preload_exe_t *exe, cleanup_context_t *ctx)
{
  int status;

  if (exe_is_running (exe))
    return;

  status = preload_validate_exe (exe->path, (ino_t)exe->ino, (time_t)exe->mtime);

  if (status == -1) {
    g_debug ("Marking deleted exe for removal: %s", exe->path);
    ctx->exes_to_remove = g_slist_prepend (ctx->exes_to_remove, exe);
  } else if (status == 1) {
    /* Binary was upgraded: invalidate cached disk block offsets and trigger refresh on next launch */
    g_debug ("Exe was upgraded on disk: %s (forcing map refresh)", exe->path);
    exe->maps_refresh_time = -1;
    if (exe->exemaps) {
      for (guint i = 0; i < exe->exemaps->len; i++) {
        preload_exemap_t *em = g_ptr_array_index (exe->exemaps, i);
        if (em && em->map)
          em->map->block = -1;
      }
    }
  }
}

static void
remove_invalid_exe (preload_exe_t *exe, cleanup_context_t *ctx)
{
  if (!exe || !exe->path)
    return;

  if (!g_hash_table_lookup (state->exes, exe->path))
    return;

  g_message ("Removing deleted executable from model: %s", exe->path);
  vomm_forget_exe (exe);
  preload_state_unregister_exe (exe);
  ctx->removed_count++;
}

int
preload_cleanup_invalid_entries (GHashTable *exes, GHashTable *maps)
{
  cleanup_context_t ctx;

  ctx.exes_to_remove = NULL;
  ctx.removed_count = 0;

  if (!exes || !maps)
    return 0;

  g_hash_table_foreach (exes, (GHFunc)check_exe_validity, &ctx);

  g_slist_foreach (ctx.exes_to_remove, (GFunc)remove_invalid_exe, &ctx);
  g_slist_free (ctx.exes_to_remove);

  if (ctx.removed_count > 0)
    g_message ("Cleaned up %d stale entries from model", ctx.removed_count);

  return ctx.removed_count;
}
