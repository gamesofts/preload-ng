/* disk.h - Disk rotational detection and foreground I/O contention monitor
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#ifndef PRELOAD_DISK_H
#define PRELOAD_DISK_H

#include <stdint.h>
#include <sys/types.h>
#include <glib.h>

typedef struct _preload_disk_status_t
{
  double io_util_pct;       /* Estimated disk busy % over recent interval [0..100] */
  double io_psi_some10;     /* /proc/pressure/io some avg10 (-1.0 if unavailable) */
  uint64_t in_flight;       /* Current total in-flight I/O requests across physical disks */
  gboolean busy;            /* TRUE if foreground disk activity exceeds threshold */
} preload_disk_status_t;

/* Initialize/cleanup disk monitor caches */
void preload_disk_init (void);
void preload_disk_cleanup (void);

/* Detect whether the backing block device for path is a rotational HDD.
 * Returns TRUE for rotational HDD, FALSE for SSD/NVMe/tmpfs/virtual. */
gboolean preload_disk_is_rotational (const char *path);
gboolean preload_disk_dev_is_rotational (dev_t dev);

/* Sample current disk utilization & IO PSI and test against busy threshold (0..100). */
gboolean preload_disk_sample_status (int busy_threshold_pct, preload_disk_status_t *out_status);

/* Convenience check: returns TRUE if disk is currently busy with foreground I/O. */
gboolean preload_disk_is_busy (int busy_threshold_pct);

#endif /* PRELOAD_DISK_H */
