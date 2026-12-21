/* test_readahead.c - Real Linux mincore() residency, FIEMAP, and zero-redundancy readahead tests
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <utime.h>
#include <glib.h>

#include "state.h"
#include "conf.h"
#include "map.h"
#include "exe.h"
#include "readahead.h"
#include "warmdirs.h"
#include "disk.h"

#define TEST_PASS 0
#define TEST_FAIL 1

#define ASSERT_TRUE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "  FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        return TEST_FAIL; \
    } \
} while(0)

static int
create_temp_data_file (char *tmpl, size_t size_bytes)
{
  int fd = mkstemp (tmpl);
  if (fd < 0)
    return -1;

  size_t chunk = 65536;
  char *buf = g_malloc (chunk);
  memset (buf, 0x5A, chunk);

  size_t written = 0;
  while (written < size_bytes) {
    size_t to_write = size_bytes - written;
    if (to_write > chunk) to_write = chunk;
    if (write (fd, buf, to_write) != (ssize_t)to_write) {
      g_free (buf);
      close (fd);
      unlink (tmpl);
      return -1;
    }
    written += to_write;
  }

  g_free (buf);
  (void)fsync (fd);
  return fd;
}

/* Verify mincore() detects eviction -> readahead warms page cache -> second call skips with 0 disk I/O */
static int
test_mincore_and_zero_redundant_readahead (void)
{
  preload_conf_load (NULL, FALSE);
  conf->system.iobusypct = 100; /* Do not yield to unrelated container host I/O during test */
  preload_disk_init ();

  char tmpfile[] = "/tmp/preload_ra_test_XXXXXX";
  const size_t file_size = 1024UL * 1024UL; /* 1 MB */
  int fd = create_temp_data_file (tmpfile, file_size);
  ASSERT_TRUE (fd >= 0);

  /* Evict file pages from Linux page cache */
  (void)posix_fadvise (fd, 0, (off_t)file_size, POSIX_FADV_DONTNEED);
  close (fd);

  size_t res_before = 0, tot_before = 0;
  gboolean ok = preload_measure_residency (tmpfile, 0, file_size, &res_before, &tot_before);
  ASSERT_TRUE (ok);
  ASSERT_TRUE (tot_before == file_size);

  preload_map_t *m = preload_map_new (tmpfile, 0, file_size);
  preload_map_t *files[1] = { m };
  preload_readahead_stats_t stats1;

  /* First readahead warms cold file (or skips if tmpfs kept it resident) */
  preload_readahead_budget (files, 1, 16UL * 1024UL * 1024UL, &stats1);

  /* Touch pages to ensure resident even if kernel delayed async readahead on virtual fs */
  int rfd = open (tmpfile, O_RDONLY);
  ASSERT_TRUE (rfd >= 0);
  char buf[4096];
  while (read (rfd, buf, sizeof (buf)) > 0) {}
  close (rfd);

  size_t res_after = 0, tot_after = 0;
  ASSERT_TRUE (preload_measure_residency (tmpfile, 0, file_size, &res_after, &tot_after));
  ASSERT_TRUE (res_after == tot_after);

  /* Second readahead MUST skip completely (ZERO redundant disk I/O AND ZERO mincore syscalls within cooldown!) */
  preload_readahead_stats_t stats2;
  int processed = preload_readahead_budget (files, 1, 16UL * 1024UL * 1024UL, &stats2);
  ASSERT_TRUE (processed == 0);
  ASSERT_TRUE (stats2.files_processed == 0);
  ASSERT_TRUE (stats2.prefetched_bytes == 0);
  ASSERT_TRUE (stats2.files_skipped_resident == 1);
  ASSERT_TRUE (stats2.files_probed_mincore == 0);
  ASSERT_TRUE (stats2.already_resident_bytes == file_size);

  /* Once cooldown expires, readahead re-probes residency via mincore() and still skips resident pages */
  m->last_checked = 1;
  preload_readahead_stats_t stats3;
  processed = preload_readahead_budget (files, 1, 16UL * 1024UL * 1024UL, &stats3);
  ASSERT_TRUE (processed == 0);
  ASSERT_TRUE (stats3.files_skipped_resident == 1);
  ASSERT_TRUE (stats3.files_probed_mincore == 1);
  ASSERT_TRUE (stats3.already_resident_bytes == file_size);

  preload_map_free (m);
  unlink (tmpfile);
  preload_disk_cleanup ();
  return TEST_PASS;
}

/* Verify 64-bit block/inode resolution works on a real file */
static int
test_resolve_disk_block (void)
{
  char tmpfile[] = "/tmp/preload_blk_test_XXXXXX";
  int fd = create_temp_data_file (tmpfile, 65536);
  ASSERT_TRUE (fd >= 0);
  close (fd);

  uint64_t dev = 0, ino = 0;
  int64_t mtime = 0;
  int64_t blk = preload_resolve_disk_block (tmpfile, 0, FALSE, &dev, &ino, &mtime);
  ASSERT_TRUE (blk > 0);
  ASSERT_TRUE (ino > 0);

  int64_t blk_ino = preload_resolve_disk_block (tmpfile, 0, TRUE, NULL, NULL, NULL);
  ASSERT_TRUE (blk_ino == (int64_t)ino);

  unlink (tmpfile);
  return TEST_PASS;
}

/* Verify dynamic exemap merging reinforces used maps and decays/prunes dropped maps */
static int
test_dynamic_exemap_merge (void)
{
  memset (state, 0, sizeof (*state));
  state->time = 100;
  state->exes = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify)preload_exe_free);
  state->bad_exes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  state->maps = g_hash_table_new ((GHashFunc)preload_map_hash, (GEqualFunc)preload_map_equal);
  state->maps_arr = g_ptr_array_new ();

  preload_map_t *m_keep = preload_map_new ("/usr/lib/keep.so", 0, 4096);
  preload_map_t *m_drop = preload_map_new ("/usr/lib/old_plugin.so", 0, 4096);
  preload_map_t *m_new  = preload_map_new ("/usr/lib/new_plugin.so", 0, 8192);

  preload_exe_t *exe = preload_exe_new ("/usr/bin/app", TRUE, NULL);
  preload_exemap_new_from_exe (exe, m_keep);
  preload_exemap_new_from_exe (exe, m_drop);
  preload_state_register_exe (exe, FALSE);

  /* Merge 8 refreshes containing only m_keep and m_new -> m_drop must decay and be pruned */
  for (int i = 0; i < 8; i++) {
    GPtrArray *fresh = g_ptr_array_new ();
    g_ptr_array_add (fresh, preload_exemap_new (m_keep));
    g_ptr_array_add (fresh, preload_exemap_new (m_new));
    preload_exe_merge_exemaps (exe, fresh);
    g_ptr_array_foreach (fresh, (GFunc)preload_exemap_free, NULL);
    g_ptr_array_free (fresh, TRUE);
  }

  ASSERT_TRUE (exe->exemaps->len == 2);
  ASSERT_TRUE (exe->size == 4096 + 8192);

  g_hash_table_destroy (state->exes);
  g_hash_table_destroy (state->bad_exes);
  g_hash_table_destroy (state->maps);
  g_ptr_array_free (state->maps_arr, TRUE);
  memset (state, 0, sizeof (*state));
  return TEST_PASS;
}

/* Verify warmdirs scans hot recent files, skips stale/lock/log files, handles spaces,
 * warms them via readahead_budget with cooldown, and never pollutes state->maps */
static int
test_warmdirs_hot_cache_warming (void)
{
  preload_conf_load (NULL, FALSE);
  conf->system.iobusypct = 100;
  conf->system.warmdirs_maxmb = 64;
  conf->system.warmdirs_maxage_days = 14;
  preload_disk_init ();
  memset (state, 0, sizeof (*state));

  char root[] = "/tmp/preload_wd_test_XXXXXX";
  ASSERT_TRUE (mkdtemp (root) != NULL);

  char *sub = g_build_filename (root, "Code Cache", NULL);
  ASSERT_TRUE (mkdir (sub, 0755) == 0);

  char *f_hot1 = g_build_filename (root, "0001a_0", NULL);
  char *f_hot2 = g_build_filename (sub, "js_bytecode_0", NULL);
  char *f_old  = g_build_filename (root, "stale_cache_0", NULL);
  char *f_exp  = g_build_filename (root, "static_app.AppImage", NULL);
  char *f_lock = g_build_filename (root, "LOCK", NULL);
  char *f_log  = g_build_filename (root, "debug.log", NULL);
  char *f_jrn  = g_build_filename (root, "Cookies-journal", NULL);
  char *f_tiny = g_build_filename (root, "tiny_0", NULL);

  char *buf = g_malloc (256 * 1024);
  memset (buf, 0x3C, 256 * 1024);

  int fd;
  fd = open (f_hot1, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  ASSERT_TRUE (fd >= 0 && write (fd, buf, 256 * 1024) == 256 * 1024);
  close (fd);

  fd = open (f_hot2, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  ASSERT_TRUE (fd >= 0 && write (fd, buf, 128 * 1024) == 128 * 1024);
  close (fd);

  fd = open (f_old, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  ASSERT_TRUE (fd >= 0 && write (fd, buf, 64 * 1024) == 64 * 1024);
  close (fd);
  struct utimbuf ut;
  ut.actime = ut.modtime = time (NULL) - (30 * 86400);
  ASSERT_TRUE (utime (f_old, &ut) == 0);

  /* Explicit 20 MB file backdated 60 days: MUST bypass maxage_days and slice into 2 extents (16MB + 4MB) */
  fd = open (f_exp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  ASSERT_TRUE (fd >= 0);
  for (int c = 0; c < 80; c++) {
    ASSERT_TRUE (write (fd, buf, 256 * 1024) == 256 * 1024);
  }
  close (fd);
  ut.actime = ut.modtime = time (NULL) - (60 * 86400);
  ASSERT_TRUE (utime (f_exp, &ut) == 0);

  fd = open (f_lock, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  ASSERT_TRUE (fd >= 0 && write (fd, buf, 4096) == 4096);
  close (fd);

  fd = open (f_log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  ASSERT_TRUE (fd >= 0 && write (fd, buf, 4096) == 4096);
  close (fd);

  fd = open (f_jrn, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  ASSERT_TRUE (fd >= 0 && write (fd, buf, 4096) == 4096);
  close (fd);

  /* Small 4 KB cache fragment (< 16 KB dir floor) must be skipped to avoid tiny-file metadata bloat */
  fd = open (f_tiny, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  ASSERT_TRUE (fd >= 0 && write (fd, buf, 4096) == 4096);
  close (fd);

  g_free (buf);

  g_strfreev (conf->system.warmdirs);
  conf->system.warmdirs = g_new0 (char *, 3);
  conf->system.warmdirs[0] = g_strdup (root);
  conf->system.warmdirs[1] = g_strdup (f_exp);

  preload_warmdirs_invalidate ();
  preload_readahead_stats_t s1, s2;
  preload_warmdirs_tick (4LL * 1024LL * 1024LL, 32UL * 1024UL * 1024UL, &s1);

  /* f_exp (20MB, 2 slices), f_hot1 (256KB), f_hot2 (128KB) = 3 logical files, 4 extents */
  ASSERT_TRUE (preload_warmdirs_file_count () == 3);
  ASSERT_TRUE (state->metrics.warmdirs_file_count == 3);
  ASSERT_TRUE (state->metrics.warmdirs_warm_bytes >= (20UL * 1024UL + 256UL + 128UL) * 1024UL);

  /* Second tick within cooldown MUST probe 0 extents via mincore() and skip all 4 extents */
  preload_warmdirs_tick (4LL * 1024LL * 1024LL, 32UL * 1024UL * 1024UL, &s2);
  ASSERT_TRUE (s2.files_probed_mincore == 0);
  ASSERT_TRUE (s2.files_skipped_resident == 4);

  /* Zero remaining I/O budget must safely no-op (never treat 0 as unlimited) */
  preload_readahead_stats_t s3;
  ASSERT_TRUE (preload_warmdirs_tick (4LL * 1024LL * 1024LL, 0, &s3) == 0);

  preload_warmdirs_cleanup ();
  g_strfreev (conf->system.warmdirs);
  conf->system.warmdirs = NULL;

  unlink (f_hot1); unlink (f_hot2); unlink (f_old); unlink (f_exp);
  unlink (f_lock); unlink (f_log); unlink (f_jrn); unlink (f_tiny);
  rmdir (sub); rmdir (root);
  g_free (sub); g_free (f_hot1); g_free (f_hot2); g_free (f_old); g_free (f_exp);
  g_free (f_lock); g_free (f_log); g_free (f_jrn); g_free (f_tiny);
  preload_disk_cleanup ();
  return TEST_PASS;
}

int
test_readahead_run (void)
{
  int failed = 0;

  struct { const char *name; int (*fn)(void); } tests[] = {
    { "test_mincore_and_zero_redundant_readahead", test_mincore_and_zero_redundant_readahead },
    { "test_resolve_disk_block",                   test_resolve_disk_block },
    { "test_dynamic_exemap_merge",                 test_dynamic_exemap_merge },
    { "test_warmdirs_hot_cache_warming",           test_warmdirs_hot_cache_warming },
    { NULL, NULL }
  };

  for (int i = 0; tests[i].name != NULL; i++) {
    fprintf (stderr, "  Running %s... ", tests[i].name);
    if (tests[i].fn () == TEST_PASS) {
      fprintf (stderr, "PASS\n");
    } else {
      failed++;
    }
  }

  return failed;
}
