/* readahead.c - HDD-safe, residency-aware, disk-yielding readahead engine
 *
 * Copyright (C) 2005,2008  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "readahead.h"
#include "disk.h"
#include "time_utils.h"
#include "log.h"
#include "conf.h"
#include "state.h"

#include <sys/ioctl.h>
#include <linux/fs.h>
#ifdef __linux__
#include <linux/fiemap.h>
#endif
#include <sys/syscall.h>
#include <unistd.h>

#ifndef IOPRIO_CLASS_IDLE
#define IOPRIO_CLASS_IDLE 3
#endif
#ifndef IOPRIO_WHO_PROCESS
#define IOPRIO_WHO_PROCESS 1
#endif

/* 16 MB window for mincore() -> 4096 bytes on heap/stack per call */
#define MINCORE_WINDOW_BYTES  (16UL * 1024UL * 1024UL)
/* 2 MB chunk size for readahead() calls so kernel bdi->ra_pages doesn't truncate */
#define READAHEAD_CHUNK_BYTES (2UL * 1024UL * 1024UL)
/* Merge small intra-file gaps <= 64 KB on rotational HDDs to save head seeks */
#define HDD_MERGE_GAP_BYTES   (64UL * 1024UL)
/* Skip prefetch if >= 95% of pages are already resident in Linux page cache */
#define RESIDENT_SKIP_RATIO           0.95
/* Cooldown before re-probing already-resident maps via mincore() (saves >95% CPU/syscalls).
 * Scales adaptively with spare RAM: 600s when >50% RAM is free with no PSI, 120s normally,
 * and 30s under memory pressure so evicted pages are detected quickly. */
#define RESIDENT_RECHECK_ABUNDANT_SEC 600
#define RESIDENT_RECHECK_BASE_SEC     120
#define RESIDENT_RECHECK_PRESSURE_SEC 30
#define RESIDENT_RECHECK_BUCKETS      24
#define RESIDENT_RECHECK_BUCKET_STEP  15

/* Open file read-only without updating atime; falls back cleanly if non-root gets EPERM. */
static int
open_readonly_noatime (const char *path)
{
  int fd;
  int base_flags = O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC;

#ifdef O_NOATIME
  fd = open (path, base_flags | O_NOATIME);
  if (fd >= 0 || errno != EPERM)
    return fd;
#endif
  return open (path, base_flags);
}

gboolean
preload_measure_residency (const char *path,
                           size_t offset,
                           size_t length,
                           size_t *out_resident_bytes,
                           size_t *out_total_bytes)
{
  int fd;
  struct stat st;
  size_t page_size;
  size_t file_size;
  size_t end;
  size_t cur_off;
  size_t total_pages = 0;
  size_t resident_pages = 0;

  if (out_resident_bytes) *out_resident_bytes = 0;
  if (out_total_bytes) *out_total_bytes = 0;

  if (!path || length == 0)
    return FALSE;

  fd = open_readonly_noatime (path);
  if (fd < 0)
    return FALSE;

  if (fstat (fd, &st) != 0 || !S_ISREG (st.st_mode) || st.st_size <= 0) {
    close (fd);
    return FALSE;
  }

  file_size = (size_t)st.st_size;
  if (offset >= file_size) {
    close (fd);
    return FALSE;
  }

  end = offset + length;
  if (end < offset || end > file_size)
    end = file_size;

  page_size = (size_t)sysconf (_SC_PAGESIZE);
  if (page_size == 0)
    page_size = 4096;

  /* Align start down to page boundary */
  cur_off = offset & ~(page_size - 1);

  while (cur_off < end) {
    size_t win_len = end - cur_off;
    size_t num_pages;
    void *addr;
    unsigned char *vec;
    size_t p;

    if (win_len > MINCORE_WINDOW_BYTES)
      win_len = MINCORE_WINDOW_BYTES;

    num_pages = (win_len + page_size - 1) / page_size;
    addr = mmap (NULL, win_len, PROT_READ, MAP_PRIVATE, fd, (off_t)cur_off);
    if (addr == MAP_FAILED) {
      close (fd);
      return FALSE;
    }

    vec = g_malloc (num_pages);
    if (mincore (addr, win_len, vec) == 0) {
      for (p = 0; p < num_pages; p++) {
        if (vec[p] & 1)
          resident_pages++;
      }
      total_pages += num_pages;
    } else {
      g_free (vec);
      munmap (addr, win_len);
      close (fd);
      return FALSE;
    }

    g_free (vec);
    munmap (addr, win_len);
    cur_off += win_len;
  }

  close (fd);

  if (total_pages == 0)
    return FALSE;

  size_t actual_bytes = end - offset;
  size_t res_bytes = (size_t)(((double)resident_pages / (double)total_pages) * (double)actual_bytes);
  if (res_bytes > actual_bytes)
    res_bytes = actual_bytes;

  if (out_resident_bytes) *out_resident_bytes = res_bytes;
  if (out_total_bytes) *out_total_bytes = actual_bytes;
  return TRUE;
}

int64_t
preload_resolve_disk_block (const char *path,
                            size_t offset,
                            gboolean use_inode,
                            uint64_t *out_dev,
                            uint64_t *out_ino,
                            int64_t *out_mtime)
{
  int fd;
  struct stat st;
  int64_t block = 0;

  if (!path)
    return 0;

  fd = open_readonly_noatime (path);
  if (fd < 0)
    return 0;

  if (fstat (fd, &st) != 0) {
    close (fd);
    return 0;
  }

  if (out_dev) *out_dev = (uint64_t)st.st_dev;
  if (out_ino) *out_ino = (uint64_t)st.st_ino;
  if (out_mtime) *out_mtime = (int64_t)st.st_mtime;

  if (!use_inode && S_ISREG (st.st_mode)) {
#if defined(__linux__) && defined(FS_IOC_FIEMAP)
    /* Prefer modern 64-bit FS_IOC_FIEMAP (works on ext4/xfs/btrfs without root!) */
    struct {
      struct fiemap fm;
      struct fiemap_extent ext;
    } fm_req;

    memset (&fm_req, 0, sizeof (fm_req));
    fm_req.fm.fm_start = (uint64_t)offset;
    fm_req.fm.fm_length = (uint64_t)(st.st_blksize > 0 ? st.st_blksize : 4096);
    fm_req.fm.fm_extent_count = 1;

    if (ioctl (fd, FS_IOC_FIEMAP, &fm_req.fm) == 0 && fm_req.fm.fm_mapped_extents > 0) {
      /* Physical byte offset on disk (shifted to 4KB blocks to keep magnitude tidy) */
      block = (int64_t)(fm_req.ext.fe_physical >> 12);
    }
#endif

#ifdef FIBMAP
    if (block == 0 && st.st_blksize > 0) {
      int fib = (int)(offset / (size_t)st.st_blksize);
      if (ioctl (fd, FIBMAP, &fib) == 0 && fib > 0) {
        block = (int64_t)fib;
      }
    }
#endif
  }

  if (use_inode || block <= 0)
    block = (int64_t)st.st_ino;

  close (fd);
  return block;
}

typedef struct _cold_extent_t
{
  preload_map_t *map;
  const char *path;
  size_t offset;
  size_t length;
  int64_t block;
  uint64_t dev;
  gboolean rotational;
} cold_extent_t;

static int
extent_path_compare (const void *pa, const void *pb)
{
  const cold_extent_t *a = (const cold_extent_t *)pa;
  const cold_extent_t *b = (const cold_extent_t *)pb;
  int c = strcmp (a->path, b->path);
  if (c != 0)
    return c;
  if (a->offset != b->offset)
    return (a->offset > b->offset) - (a->offset < b->offset);
  return (b->length > a->length) - (b->length < a->length);
}

static int
extent_block_compare (const void *pa, const void *pb)
{
  const cold_extent_t *a = (const cold_extent_t *)pa;
  const cold_extent_t *b = (const cold_extent_t *)pb;
  /* Group by block device first so each spindle gets a clean elevator sweep */
  if (a->dev != b->dev)
    return (a->dev > b->dev) - (a->dev < b->dev);
  if (a->block != b->block)
    return (a->block > b->block) - (a->block < b->block);
  return extent_path_compare (pa, pb);
}

/* Chunked prefetch of [offset, offset+length) on an open fd with fallbacks. */
static int
prefetch_fd_chunk (int fd, off_t offset, size_t length)
{
  int ret;

#ifdef __linux__
  ret = readahead (fd, offset, length);
  if (ret == 0)
    return 0;
  if (errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP)
    return -1;
#endif

#ifdef POSIX_FADV_WILLNEED
  ret = posix_fadvise (fd, offset, (off_t)length, POSIX_FADV_WILLNEED);
  if (ret == 0)
    return 0;
#endif

  /* Fallback: mmap + madvise(MADV_WILLNEED) */
  size_t page_size = (size_t)sysconf (_SC_PAGESIZE);
  if (page_size == 0)
    page_size = 4096;

  off_t aligned_offset = offset & ~(off_t)(page_size - 1);
  size_t aligned_length = length + (size_t)(offset - aligned_offset);
  aligned_length = (aligned_length + page_size - 1) & ~(page_size - 1);

  void *addr = mmap (NULL, aligned_length, PROT_READ, MAP_PRIVATE, fd, aligned_offset);
  if (addr == MAP_FAILED)
    return -1;

  ret = madvise (addr, aligned_length, MADV_WILLNEED);
  munmap (addr, aligned_length);
  return ret;
}

/* Prefetch a merged range in 2MB chunks, yielding immediately if foreground disk I/O spikes. */
static uint64_t
prefetch_file_range (const char *path,
                     size_t offset,
                     size_t length,
                     gboolean check_busy,
                     int busy_threshold_pct,
                     gboolean *out_yielded)
{
  int fd;
  struct stat st;
  size_t file_size, end, pos;
  uint64_t issued = 0;

  fd = open_readonly_noatime (path);
  if (fd < 0)
    return 0;

  if (fstat (fd, &st) != 0 || !S_ISREG (st.st_mode) || st.st_size <= 0) {
    close (fd);
    return 0;
  }

  file_size = (size_t)st.st_size;
  if (offset >= file_size) {
    close (fd);
    return 0;
  }

  end = offset + length;
  if (end < offset || end > file_size)
    end = file_size;

  pos = offset;
  while (pos < end) {
    size_t chunk = end - pos;
    if (chunk > READAHEAD_CHUNK_BYTES)
      chunk = READAHEAD_CHUNK_BYTES;

    if (check_busy && issued > 0 && (issued % (4UL * 1024UL * 1024UL)) == 0) {
      if (preload_disk_is_busy (busy_threshold_pct)) {
        if (out_yielded)
          *out_yielded = TRUE;
        break;
      }
    }

    if (prefetch_fd_chunk (fd, (off_t)pos, chunk) == 0) {
      issued += chunk;
    } else {
      break;
    }

    pos += chunk;
  }

  close (fd);
  return issued;
}

int
preload_readahead_budget (preload_map_t **files,
                          int file_count,
                          size_t io_budget_bytes,
                          preload_readahead_stats_t *out_stats)
{
  preload_readahead_stats_t stats;
  memset (&stats, 0, sizeof (stats));

  if (!files || file_count <= 0) {
    if (out_stats) *out_stats = stats;
    return 0;
  }

  /* Set I/O priority to IDLE class (priority data = 0 per Linux ioprio.h)
   * so the kernel block scheduler always puts user I/O ahead of preload. */
#ifdef SYS_ioprio_set
  (void)syscall (SYS_ioprio_set, IOPRIO_WHO_PROCESS, 0, (IOPRIO_CLASS_IDLE << 13) | 0);
#endif

  int busy_thresh = conf->system.iobusypct > 0 ? conf->system.iobusypct : 25;
  int64_t now_boot = preload_get_boottime ();
  if (now_boot < 0) now_boot = 0;

  /* Determine mincore() recheck cooldown based on current memory pressure.
   * When spare RAM is abundant (>50% available, PSI < 0.5%), Linux keeps warm
   * page cache intact for hours, so 600-945s staggered re-probes keep CPU ~0.1%. */
  int64_t base_recheck_sec = RESIDENT_RECHECK_BASE_SEC;
  if (state->memstat.total > 0) {
    if (state->memstat.mem_psi_some10 >= 1.0 ||
        (state->memstat.available > 0 && state->memstat.available < state->memstat.total / 4)) {
      base_recheck_sec = RESIDENT_RECHECK_PRESSURE_SEC;
    } else if (state->memstat.available > state->memstat.total / 2 &&
               state->memstat.mem_psi_some10 < 0.5) {
      base_recheck_sec = RESIDENT_RECHECK_ABUNDANT_SEC;
    }
  }

  /* Step 1: Inspect page-cache residency via mincore() (ZERO disk I/O!).
   * Reuse recent residency results for warm maps within their cooldown window
   * and collect only cold files up to io_budget_bytes. */
  cold_extent_t *cold = g_new0 (cold_extent_t, (size_t)file_count);
  int cold_count = 0;
  size_t planned_cold_bytes = 0;
  gboolean any_rotational = FALSE;

  for (int i = 0; i < file_count; i++) {
    preload_map_t *m = files[i];
    size_t res_bytes = 0, tot_bytes = 0;

    if (!m || !m->path || m->length == 0)
      continue;

    int64_t stagger = (m->seq > 0)
                        ? (int64_t)(((uint64_t)m->seq % RESIDENT_RECHECK_BUCKETS) * RESIDENT_RECHECK_BUCKET_STEP)
                        : 0;
    int64_t recheck_sec = base_recheck_sec + stagger;

    /* Fast path: recently confirmed resident in page cache -> zero syscalls */
    if (m->last_checked > 0 &&
        now_boot >= m->last_checked &&
        (now_boot - m->last_checked) < recheck_sec &&
        m->resident_ratio >= RESIDENT_SKIP_RATIO) {
      stats.files_skipped_resident++;
      stats.already_resident_bytes += (m->resident_ratio >= 0.999)
                                        ? m->length
                                        : (size_t)((double)m->length * m->resident_ratio);
      continue;
    }

    /* Once per-cycle cold I/O budget is already filled, avoid burning syscalls
     * probing extra unchecked maps that cannot be prefetched until the next cycle. */
    if (io_budget_bytes > 0 && planned_cold_bytes >= io_budget_bytes) {
      if (m->resident_ratio >= RESIDENT_SKIP_RATIO) {
        stats.files_skipped_resident++;
        stats.already_resident_bytes += (m->resident_ratio >= 0.999)
                                          ? m->length
                                          : (size_t)((double)m->length * m->resident_ratio);
      }
      continue;
    }

    stats.files_probed_mincore++;
    if (!preload_measure_residency (m->path, m->offset, m->length, &res_bytes, &tot_bytes)) {
      /* File missing or unreadable; mark checked so we don't retry every 10s */
      m->last_checked = now_boot;
      m->resident_ratio = 0.0;
      continue;
    }

    m->last_checked = now_boot;
    m->resident_ratio = (tot_bytes > 0) ? ((double)res_bytes / (double)tot_bytes) : 1.0;

    if (m->resident_ratio >= RESIDENT_SKIP_RATIO) {
      stats.files_skipped_resident++;
      stats.already_resident_bytes += res_bytes;
      continue;
    }

    size_t cold_bytes = (tot_bytes > res_bytes) ? (tot_bytes - res_bytes) : tot_bytes;
    size_t req_len = m->length;
    if (io_budget_bytes > 0 && planned_cold_bytes + cold_bytes > io_budget_bytes && cold_count > 0) {
      /* Stop adding further files once budget is filled */
      continue;
    }

    cold[cold_count].map = m;
    cold[cold_count].path = m->path;
    cold[cold_count].offset = m->offset;
    cold[cold_count].length = req_len;
    cold[cold_count].block = m->block;
    cold[cold_count].dev = m->dev;
    cold[cold_count].rotational = preload_disk_is_rotational (m->path);
    if (cold[cold_count].rotational)
      any_rotational = TRUE;

    cold_count++;
    planned_cold_bytes += cold_bytes;
  }

  /* If everything we want is ALREADY in page cache, we are done with ZERO disk I/O! */
  if (cold_count == 0) {
    g_free (cold);
    if (out_stats) *out_stats = stats;
    return 0;
  }

  /* Step 2: Check foreground disk contention before touching the disk */
  if (preload_disk_is_busy (busy_thresh)) {
    stats.yielded_to_disk = TRUE;
    g_debug ("Disk busy (>= %d%% or IO PSI active), yielding %d cold prefetch extents",
             busy_thresh, cold_count);
    g_free (cold);
    if (out_stats) *out_stats = stats;
    return 0;
  }

  /* Step 3: Sort cold extents to minimize HDD head seeks (skipped on pure SSD) */
  int sort_strat = conf->system.sortstrategy;
  if (!any_rotational && sort_strat == SORT_BLOCK) {
    /* On SSD/NVMe, skip expensive FIEMAP ioctls; simple path sort enables range merging */
    qsort (cold, (size_t)cold_count, sizeof (cold_extent_t), extent_path_compare);
  } else if (sort_strat == SORT_BLOCK || sort_strat == SORT_INODE) {
    gboolean use_inode = (sort_strat == SORT_INODE);
    gboolean need_lookup = FALSE;

    for (int i = 0; i < cold_count; i++) {
      if (cold[i].block < 0) {
        need_lookup = TRUE;
        break;
      }
    }

    if (need_lookup) {
      /* Path-sort first for fast dentry/inode cache lookup */
      qsort (cold, (size_t)cold_count, sizeof (cold_extent_t), extent_path_compare);
      for (int i = 0; i < cold_count; i++) {
        if (cold[i].block < 0) {
          uint64_t dev = 0, ino = 0;
          int64_t mtime = 0;
          int64_t blk = preload_resolve_disk_block (cold[i].path, cold[i].offset,
                                                    use_inode, &dev, &ino, &mtime);
          cold[i].block = blk;
          cold[i].dev = dev;
          if (cold[i].map) {
            cold[i].map->block = blk;
            cold[i].map->dev = dev;
            cold[i].map->ino = ino;
            cold[i].map->mtime = mtime;
          }
        }
      }
    }

    qsort (cold, (size_t)cold_count, sizeof (cold_extent_t), extent_block_compare);
  } else if (sort_strat == SORT_PATH) {
    qsort (cold, (size_t)cold_count, sizeof (cold_extent_t), extent_path_compare);
  }

  /* Step 4: Merge overlapping/adjacent ranges (and small HDD gaps <= 64KB)
   * and stream sequentially without fork storms. */
  const char *cur_path = NULL;
  size_t cur_off = 0;
  size_t cur_end = 0;
  gboolean cur_rot = TRUE;
  int merge_start_idx = 0;

  for (int i = 0; i < cold_count; i++) {
    size_t gap = cold[i].rotational ? HDD_MERGE_GAP_BYTES : 0;
    size_t next_off = cold[i].offset;
    size_t next_end = cold[i].offset + cold[i].length;

    if (cur_path &&
        strcmp (cur_path, cold[i].path) == 0 &&
        next_off >= cur_off &&
        next_off <= cur_end + gap) {
      /* Properly extend end without ever shrinking (fixes legacy bug) */
      if (next_end > cur_end)
        cur_end = next_end;
      continue;
    }

    if (cur_path) {
      gboolean yielded = FALSE;
      uint64_t done = prefetch_file_range (cur_path, cur_off, cur_end - cur_off,
                                           cur_rot, busy_thresh, &yielded);
      if (done > 0) {
        stats.files_processed++;
        stats.prefetched_bytes += done;
        for (int j = merge_start_idx; j < i; j++) {
          if (cold[j].map) {
            cold[j].map->last_prefetched = now_boot;
            cold[j].map->last_checked = now_boot;
            cold[j].map->resident_ratio = 1.0;
          }
        }
      }
      if (yielded || (cur_rot && preload_disk_is_busy (busy_thresh))) {
        stats.yielded_to_disk = TRUE;
        cur_path = NULL;
        break;
      }
    }

    cur_path = cold[i].path;
    cur_off = next_off;
    cur_end = next_end;
    cur_rot = cold[i].rotational;
    merge_start_idx = i;
  }

  if (cur_path && !stats.yielded_to_disk) {
    gboolean yielded = FALSE;
    uint64_t done = prefetch_file_range (cur_path, cur_off, cur_end - cur_off,
                                         cur_rot, busy_thresh, &yielded);
    if (done > 0) {
      stats.files_processed++;
      stats.prefetched_bytes += done;
      for (int j = merge_start_idx; j < cold_count; j++) {
        if (cold[j].map) {
          cold[j].map->last_prefetched = now_boot;
          cold[j].map->last_checked = now_boot;
          cold[j].map->resident_ratio = 1.0;
        }
      }
    }
    if (yielded)
      stats.yielded_to_disk = TRUE;
  }

  g_free (cold);
  if (out_stats) *out_stats = stats;
  return stats.files_processed;
}

int
preload_readahead (preload_map_t **files, int file_count)
{
  size_t budget = (conf->system.iobudget > 0)
                    ? ((size_t)conf->system.iobudget * 1024UL * 1024UL)
                    : (32UL * 1024UL * 1024UL);
  return preload_readahead_budget (files, file_count, budget, NULL);
}
