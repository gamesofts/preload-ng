/* disk.c - Disk rotational detection and foreground I/O contention monitor
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "disk.h"
#include "time_utils.h"
#include "log.h"

#include <sys/sysmacros.h>
#include <ctype.h>

/* Cache mapping dev_t -> rotational (1 = HDD, 0 = non-rotational) */
static GHashTable *rotational_cache = NULL;

/* Last /proc/diskstats snapshot for utilization delta */
static int64_t last_sample_ms = 0;
static uint64_t last_total_io_ticks_ms = 0;
static gboolean have_diskstats_baseline = FALSE;
static double last_io_util_pct = 0.0;

void
preload_disk_init (void)
{
  if (!rotational_cache) {
    rotational_cache = g_hash_table_new (g_direct_hash, g_direct_equal);
  }
  have_diskstats_baseline = FALSE;
  last_sample_ms = 0;
  last_total_io_ticks_ms = 0;
  last_io_util_pct = 0.0;
}

void
preload_disk_cleanup (void)
{
  if (rotational_cache) {
    g_hash_table_destroy (rotational_cache);
    rotational_cache = NULL;
  }
  have_diskstats_baseline = FALSE;
}

static int
read_int_file (const char *path)
{
  char buf[64];
  int fd = open (path, O_RDONLY | O_CLOEXEC);
  ssize_t n;

  if (fd < 0)
    return -1;
  n = read (fd, buf, sizeof (buf) - 1);
  close (fd);
  if (n <= 0)
    return -1;
  buf[n] = '\0';
  return atoi (buf);
}

/* Determine if dev_t belongs to a rotational block device via sysfs. */
gboolean
preload_disk_dev_is_rotational (dev_t dev)
{
  unsigned int maj = major (dev);
  unsigned int min = minor (dev);
  char syspath[256];
  int val;
  gpointer cached_val;

  /* Major 0 is anonymous/virtual/tmpfs/btrfs-subvol (non-block-direct) */
  if (maj == 0)
    return FALSE;

  if (!rotational_cache)
    preload_disk_init ();

  if (g_hash_table_lookup_extended (rotational_cache,
                                    GUINT_TO_POINTER ((guint)dev),
                                    NULL, &cached_val)) {
    return GPOINTER_TO_INT (cached_val) != 0;
  }

  /* Direct check: /sys/dev/block/<maj>:<min>/queue/rotational */
  g_snprintf (syspath, sizeof (syspath),
              "/sys/dev/block/%u:%u/queue/rotational", maj, min);
  val = read_int_file (syspath);

  /* If partition, check parent device: /sys/dev/block/<maj>:<min>/../queue/rotational */
  if (val < 0) {
    g_snprintf (syspath, sizeof (syspath),
                "/sys/dev/block/%u:%u/../queue/rotational", maj, min);
    val = read_int_file (syspath);
  }

  /* If still unknown (e.g., container / overlayfs), default conservatively to
   * rotational=TRUE for real block majors so we avoid HDD thrashing. */
  gboolean is_rot = (val < 0) ? TRUE : (val != 0);

  g_hash_table_insert (rotational_cache,
                       GUINT_TO_POINTER ((guint)dev),
                       GINT_TO_POINTER (is_rot ? 1 : 0));
  return is_rot;
}

gboolean
preload_disk_is_rotational (const char *path)
{
  struct stat st;
  if (!path || stat (path, &st) != 0)
    return TRUE; /* Conservative default */
  return preload_disk_dev_is_rotational (st.st_dev);
}

/* Read /proc/pressure/io "some avg10=X.XX" (Linux 4.20+ with PSI). */
static double
read_io_psi_avg10 (void)
{
  char buf[512];
  int fd = open ("/proc/pressure/io", O_RDONLY | O_CLOEXEC);
  ssize_t n;
  const char *p;
  double val = -1.0;

  if (fd < 0)
    return -1.0;

  n = read (fd, buf, sizeof (buf) - 1);
  close (fd);
  if (n <= 0)
    return -1.0;
  buf[n] = '\0';

  p = strstr (buf, "some ");
  if (p) {
    const char *avg = strstr (p, "avg10=");
    if (avg) {
      val = strtod (avg + 6, NULL);
    }
  }
  return val;
}

/* Check if a /proc/diskstats device name is a whole physical disk (not a partition/loop/ram). */
static gboolean
is_whole_physical_disk (const char *name)
{
  size_t len;
  if (!name || !*name)
    return FALSE;

  /* Skip loop, ram, zram, dm-? (dm can be counted if no underlying sd/nvme,
   * but counting sdX, hdX, vdX, xvdX, nvmeXnY, mmcblkX avoids double-counting partitions) */
  if (strncmp (name, "loop", 4) == 0 ||
      strncmp (name, "ram", 3) == 0 ||
      strncmp (name, "zram", 4) == 0 ||
      strncmp (name, "sr", 2) == 0 ||
      strncmp (name, "fd", 2) == 0)
    return FALSE;

  len = strlen (name);

  /* sdX, hdX, vdX, xvdX: whole disk ends with alpha, partition ends with digit */
  if ((strncmp (name, "sd", 2) == 0 ||
       strncmp (name, "hd", 2) == 0 ||
       strncmp (name, "vd", 2) == 0 ||
       strncmp (name, "xvd", 3) == 0)) {
    return !isdigit ((unsigned char)name[len - 1]);
  }

  /* nvme0n1 is whole disk; nvme0n1p1 is partition */
  if (strncmp (name, "nvme", 4) == 0 || strncmp (name, "mmcblk", 6) == 0) {
    const char *p = strrchr (name, 'p');
    if (p && isdigit ((unsigned char)p[1]) && p > name && isdigit ((unsigned char)p[-1]))
      return FALSE;
    return TRUE;
  }

  return FALSE;
}

/* Sample /proc/diskstats for total io_ticks (ms) and in_flight requests. */
static gboolean
read_diskstats (uint64_t *out_io_ticks_ms, uint64_t *out_in_flight)
{
  FILE *fp = fopen ("/proc/diskstats", "r");
  char line[512];
  uint64_t total_ticks = 0;
  uint64_t total_inflight = 0;
  int matched = 0;

  if (!fp)
    return FALSE;

  while (fgets (line, sizeof (line), fp)) {
    unsigned int maj, min;
    char name[64];
    unsigned long long rd_ios, rd_merges, rd_sec, rd_ticks;
    unsigned long long wr_ios, wr_merges, wr_sec, wr_ticks;
    unsigned long long in_flight, io_ticks, time_in_queue;

    int n = sscanf (line,
                    "%u %u %63s %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu",
                    &maj, &min, name,
                    &rd_ios, &rd_merges, &rd_sec, &rd_ticks,
                    &wr_ios, &wr_merges, &wr_sec, &wr_ticks,
                    &in_flight, &io_ticks, &time_in_queue);
    if (n >= 13 && is_whole_physical_disk (name)) {
      total_ticks += io_ticks;
      total_inflight += in_flight;
      matched++;
    }
  }

  fclose (fp);
  if (matched == 0)
    return FALSE;

  *out_io_ticks_ms = total_ticks;
  *out_in_flight = total_inflight;
  return TRUE;
}

gboolean
preload_disk_sample_status (int busy_threshold_pct, preload_disk_status_t *out_status)
{
  preload_disk_status_t st;
  uint64_t io_ticks = 0, in_flight = 0;
  int64_t now_ms = preload_get_boottime_ms ();

  memset (&st, 0, sizeof (st));
  st.io_psi_some10 = read_io_psi_avg10 ();

  if (read_diskstats (&io_ticks, &in_flight)) {
    st.in_flight = in_flight;

    if (have_diskstats_baseline && now_ms > last_sample_ms) {
      int64_t dt_ms = now_ms - last_sample_ms;
      /* Only update rate if >= 100ms elapsed to avoid jitter */
      if (dt_ms >= 100) {
        uint64_t d_ticks = (io_ticks >= last_total_io_ticks_ms)
                             ? (io_ticks - last_total_io_ticks_ms) : 0;
        double util = ((double)d_ticks / (double)dt_ms) * 100.0;
        if (util > 100.0)
          util = 100.0;
        last_io_util_pct = util;
        last_total_io_ticks_ms = io_ticks;
        last_sample_ms = now_ms;
      }
      st.io_util_pct = last_io_util_pct;
    } else {
      last_total_io_ticks_ms = io_ticks;
      last_sample_ms = now_ms;
      have_diskstats_baseline = TRUE;
      st.io_util_pct = 0.0;
    }
  }

  /* Consider disk busy if utilization exceeds threshold, PSI shows stalls,
   * or multiple foreground I/O requests are currently queued on the spindle. */
  if (st.io_util_pct >= (double)busy_threshold_pct)
    st.busy = TRUE;
  if (st.io_psi_some10 >= 5.0)
    st.busy = TRUE;
  if (st.in_flight >= 4)
    st.busy = TRUE;

  if (out_status)
    *out_status = st;

  return st.busy;
}

gboolean
preload_disk_is_busy (int busy_threshold_pct)
{
  return preload_disk_sample_status (busy_threshold_pct, NULL);
}
