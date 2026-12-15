/* proc_events.c - Event-driven Linux Netlink Process Connector (PROC_EVENT_EXEC)
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "proc_events.h"
#include "proc.h"
#include "conf.h"
#include "time_utils.h"
#include "log.h"

#ifdef __linux__
#include <sys/socket.h>
#include <linux/netlink.h>
#include <linux/connector.h>
#include <linux/cn_proc.h>
#endif

/* Rate-limit netlink exec callbacks so build storms (make -j) cannot burn CPU */
#define MAX_EXEC_EVENTS_PER_SEC 24

static int nl_sock = -1;
static GIOChannel *nl_channel = NULL;
static guint nl_watch_id = 0;
static preload_exec_event_cb exec_callback = NULL;
static gpointer exec_user_data = NULL;
static int64_t rate_window_sec = 0;
static int rate_window_count = 0;

#ifdef __linux__
static gboolean
on_netlink_readable (GIOChannel *source G_GNUC_UNUSED,
                     GIOCondition cond,
                     gpointer data G_GNUC_UNUSED)
{
  char buf[4096] __attribute__((aligned(8)));
  pid_t selfpid = getpid ();

  if (cond & (G_IO_ERR | G_IO_HUP | G_IO_NVAL)) {
    g_debug ("[Netlink] Process connector closed; falling back to /proc polling");
    preload_proc_events_stop ();
    return G_SOURCE_REMOVE;
  }

  for (int iter = 0; iter < 32; iter++) {
    ssize_t len = recv (nl_sock, buf, sizeof (buf), MSG_DONTWAIT);
    if (len <= 0) {
      if (len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        break;
      break;
    }

    struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
    if ((size_t)len < NLMSG_HDRLEN || nlh->nlmsg_type != NLMSG_DONE)
      continue;

    struct cn_msg *cn = (struct cn_msg *)NLMSG_DATA (nlh);
    if ((size_t)len < NLMSG_HDRLEN + sizeof (struct cn_msg) + sizeof (struct proc_event))
      continue;

    if (cn->id.idx != CN_IDX_PROC || cn->id.val != CN_VAL_PROC)
      continue;

    struct proc_event *ev = (struct proc_event *)cn->data;
    if (ev->what != PROC_EVENT_EXEC)
      continue;

    pid_t pid = ev->event_data.exec.process_tgid;
    if (pid <= 1 || pid == selfpid)
      continue;

    /* Rate-limit burst storms */
    int64_t now_s = preload_get_boottime ();
    if (now_s != rate_window_sec) {
      rate_window_sec = now_s;
      rate_window_count = 0;
    }
    if (rate_window_count >= MAX_EXEC_EVENTS_PER_SEC)
      continue;

    char proc_path[64];
    char exe_buf[FILELEN] = {0};
    g_snprintf (proc_path, sizeof (proc_path), "/proc/%d/exe", pid);
    ssize_t rlen = readlink (proc_path, exe_buf, sizeof (exe_buf) - 1);
    if (rlen <= 0 || rlen >= (ssize_t)(sizeof (exe_buf) - 1))
      continue;
    exe_buf[rlen] = '\0';

    if (!proc_sanitize_file (exe_buf) || !proc_accept_file (exe_buf, conf->system.exeprefix))
      continue;

    rate_window_count++;
    if (exec_callback)
      exec_callback (pid, exe_buf, exec_user_data);
  }

  return G_SOURCE_CONTINUE;
}
#endif

gboolean
preload_proc_events_start (preload_exec_event_cb cb, gpointer user_data)
{
#ifdef __linux__
  struct sockaddr_nl sa;
  struct __attribute__((aligned(NLMSG_ALIGNTO))) {
    struct nlmsghdr nl_hdr;
    struct __attribute__((__packed__)) {
      struct cn_msg cn_msg;
      enum proc_cn_mcast_op cn_mcast;
    };
  } msg;

  preload_proc_events_stop ();

  if (!cb)
    return FALSE;

  nl_sock = socket (PF_NETLINK, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, NETLINK_CONNECTOR);
  if (nl_sock < 0) {
    g_debug ("[Netlink] Cannot open NETLINK_CONNECTOR socket (%s); using /proc polling",
             strerror (errno));
    return FALSE;
  }

  memset (&sa, 0, sizeof (sa));
  sa.nl_family = AF_NETLINK;
  sa.nl_groups = CN_IDX_PROC;
  sa.nl_pid = (uint32_t)getpid ();

  if (bind (nl_sock, (struct sockaddr *)&sa, sizeof (sa)) < 0) {
    g_debug ("[Netlink] Cannot bind CN_IDX_PROC (%s); using /proc polling", strerror (errno));
    close (nl_sock);
    nl_sock = -1;
    return FALSE;
  }

  memset (&msg, 0, sizeof (msg));
  msg.nl_hdr.nlmsg_len = sizeof (msg);
  msg.nl_hdr.nlmsg_pid = (uint32_t)getpid ();
  msg.nl_hdr.nlmsg_type = NLMSG_DONE;
  msg.cn_msg.id.idx = CN_IDX_PROC;
  msg.cn_msg.id.val = CN_VAL_PROC;
  msg.cn_msg.len = sizeof (enum proc_cn_mcast_op);
  msg.cn_mcast = PROC_CN_MCAST_LISTEN;

  if (send (nl_sock, &msg, sizeof (msg), 0) < 0) {
    g_debug ("[Netlink] Failed subscribing to PROC_CN_MCAST_LISTEN (%s); using /proc polling",
             strerror (errno));
    close (nl_sock);
    nl_sock = -1;
    return FALSE;
  }

  exec_callback = cb;
  exec_user_data = user_data;
  nl_channel = g_io_channel_unix_new (nl_sock);
  nl_watch_id = g_io_add_watch (nl_channel, G_IO_IN | G_IO_ERR | G_IO_HUP,
                                on_netlink_readable, NULL);

  g_message ("Real-time process exec monitoring enabled (Linux CN_IDX_PROC netlink)");
  return TRUE;
#else
  (void)cb;
  (void)user_data;
  return FALSE;
#endif
}

void
preload_proc_events_stop (void)
{
  if (nl_watch_id > 0) {
    g_source_remove (nl_watch_id);
    nl_watch_id = 0;
  }
  if (nl_channel) {
    g_io_channel_unref (nl_channel);
    nl_channel = NULL;
  }
  if (nl_sock >= 0) {
    close (nl_sock);
    nl_sock = -1;
  }
  exec_callback = NULL;
  exec_user_data = NULL;
}

gboolean
preload_proc_events_active (void)
{
  return nl_sock >= 0 && nl_watch_id > 0;
}
