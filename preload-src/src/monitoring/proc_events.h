/* proc_events.h - Event-driven Linux Netlink Process Connector (PROC_EVENT_EXEC)
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#ifndef PRELOAD_PROC_EVENTS_H
#define PRELOAD_PROC_EVENTS_H

#include <sys/types.h>
#include <glib.h>

typedef void (*preload_exec_event_cb)(pid_t pid, const char *exe_path, gpointer user_data);

/* Attempt to attach a non-blocking CN_IDX_PROC netlink listener to the default
 * GLib GMainContext. Returns TRUE if active, FALSE if unavailable/unprivileged
 * (caller seamlessly relies on periodic /proc scanning). */
gboolean preload_proc_events_start (preload_exec_event_cb cb, gpointer user_data);

/* Stop and release netlink listener resources. */
void preload_proc_events_stop (void);

/* Returns TRUE if real-time netlink exec monitoring is currently active. */
gboolean preload_proc_events_active (void);

#endif /* PRELOAD_PROC_EVENTS_H */
