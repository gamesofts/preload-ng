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
#include <stddef.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <linux/netlink.h>
#include <linux/connector.h>
#include <linux/cn_proc.h>
#include <linux/filter.h>
#endif

/* Rate-limit netlink exec callbacks so build storms (make -j) cannot burn CPU */
#define MAX_EXEC_EVENTS_PER_SEC       32
#define MAX_NETLINK_DRAIN_PER_DISPATCH 256
#define NETLINK_RCVBUF_BYTES          (2 * 1024 * 1024)
#define NETLINK_RECONNECT_DELAY_SEC   30

static int nl_sock = -1;
static GIOChannel *nl_channel = NULL;
static guint nl_watch_id = 0;
static guint nl_reconnect_id = 0;
static preload_exec_event_cb exec_callback = NULL;
static gpointer exec_user_data = NULL;
static int64_t rate_window_sec = 0;
static int rate_window_count = 0;
static int64_t last_enobufs_warn_sec = 0;

#ifdef __linux__
static void close_netlink_socket_only (void)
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
}

/* Attach a classic socket BPF filter so the kernel ONLY wakes preload on
 * PROC_EVENT_EXEC messages, discarding FORK/EXIT/UID/GID/COMM in kernel space. */
static gboolean
attach_exec_only_bpf (int sock)
{
  const uint32_t off_type = (uint32_t)offsetof (struct nlmsghdr, nlmsg_type);
  const uint32_t off_idx  = (uint32_t)(NLMSG_HDRLEN + offsetof (struct cn_msg, id) + offsetof (struct cb_id, idx));
  const uint32_t off_val  = (uint32_t)(NLMSG_HDRLEN + offsetof (struct cn_msg, id) + offsetof (struct cb_id, val));
  const uint32_t off_what = (uint32_t)(NLMSG_HDRLEN + offsetof (struct cn_msg, data) + offsetof (struct proc_event, what));
  const uint32_t min_len  = (uint32_t)(NLMSG_HDRLEN + sizeof (struct cn_msg) + sizeof (struct proc_event));

  /* BPF_LD|BPF_ABS reads in network byte order; netlink fields are host order. */
  struct sock_filter filter[] = {
    /* 0: verify packet length >= min_len */
    BPF_STMT (BPF_LD  | BPF_W   | BPF_LEN, 0),
    BPF_JUMP (BPF_JMP | BPF_JGE | BPF_K,   min_len, 0, 9),
    /* 2: nlmsg_type == NLMSG_DONE */
    BPF_STMT (BPF_LD  | BPF_H   | BPF_ABS, off_type),
    BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K,   (uint32_t)htons (NLMSG_DONE), 0, 7),
    /* 4: cn_msg.id.idx == CN_IDX_PROC */
    BPF_STMT (BPF_LD  | BPF_W   | BPF_ABS, off_idx),
    BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K,   (uint32_t)htonl (CN_IDX_PROC), 0, 5),
    /* 6: cn_msg.id.val == CN_VAL_PROC */
    BPF_STMT (BPF_LD  | BPF_W   | BPF_ABS, off_val),
    BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K,   (uint32_t)htonl (CN_VAL_PROC), 0, 3),
    /* 8: proc_event.what == PROC_EVENT_EXEC */
    BPF_STMT (BPF_LD  | BPF_W   | BPF_ABS, off_what),
    BPF_JUMP (BPF_JMP | BPF_JEQ | BPF_K,   (uint32_t)htonl (PROC_EVENT_EXEC), 0, 1),
    /* 10: accept full message */
    BPF_STMT (BPF_RET | BPF_K, 0xffffffffU),
    /* 11: drop */
    BPF_STMT (BPF_RET | BPF_K, 0),
  };

  struct sock_fprog prog = {
    .len = (unsigned short)(sizeof (filter) / sizeof (filter[0])),
    .filter = filter,
  };

  if (setsockopt (sock, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof (prog)) < 0) {
    g_debug ("[Netlink] SO_ATTACH_FILTER unavailable (%s); filtering in userspace", strerror (errno));
    return FALSE;
  }
  return TRUE;
}

static gboolean
on_netlink_reconnect (gpointer data G_GNUC_UNUSED)
{
  preload_exec_event_cb cb = exec_callback;
  gpointer ud = exec_user_data;

  nl_reconnect_id = 0;
  if (cb && nl_sock < 0) {
    if (!preload_proc_events_start (cb, ud)) {
      exec_callback = cb;
      exec_user_data = ud;
      nl_reconnect_id = g_timeout_add_seconds (NETLINK_RECONNECT_DELAY_SEC,
                                               on_netlink_reconnect, NULL);
    }
  }
  return G_SOURCE_REMOVE;
}

static void
schedule_netlink_reconnect (void)
{
  if (nl_reconnect_id == 0 && exec_callback != NULL) {
    nl_reconnect_id = g_timeout_add_seconds (NETLINK_RECONNECT_DELAY_SEC,
                                             on_netlink_reconnect, NULL);
  }
}

static gboolean
on_netlink_readable (GIOChannel *source G_GNUC_UNUSED,
                     GIOCondition cond,
                     gpointer data G_GNUC_UNUSED)
{
  char buf[4096] __attribute__((aligned(8)));
  pid_t selfpid = getpid ();

  if (cond & (G_IO_HUP | G_IO_NVAL)) {
    g_warning ("[Netlink] Process connector hangup/invalid; falling back to /proc polling and retrying in %ds",
               NETLINK_RECONNECT_DELAY_SEC);
    close_netlink_socket_only ();
    schedule_netlink_reconnect ();
    return G_SOURCE_REMOVE;
  }

  if (cond & G_IO_ERR) {
    int so_err = 0;
    socklen_t so_len = sizeof (so_err);
    if (getsockopt (nl_sock, SOL_SOCKET, SO_ERROR, &so_err, &so_len) == 0 &&
        (so_err == ENOBUFS || so_err == 0)) {
      int64_t now_s = preload_get_boottime ();
      if (now_s - last_enobufs_warn_sec >= 60) {
        g_warning ("[Netlink] Receive buffer overflow (ENOBUFS); continuing real-time monitoring");
        last_enobufs_warn_sec = now_s;
      }
      /* Drain any queued messages below and stay subscribed */
    } else {
      g_warning ("[Netlink] Process connector error (%s); falling back to /proc polling and retrying in %ds",
                 strerror (so_err ? so_err : errno), NETLINK_RECONNECT_DELAY_SEC);
      close_netlink_socket_only ();
      schedule_netlink_reconnect ();
      return G_SOURCE_REMOVE;
    }
  }

  for (int iter = 0; iter < MAX_NETLINK_DRAIN_PER_DISPATCH; iter++) {
    ssize_t len = recv (nl_sock, buf, sizeof (buf), MSG_DONTWAIT);
    if (len <= 0) {
      if (len < 0 && errno == ENOBUFS) {
        int64_t now_s = preload_get_boottime ();
        if (now_s - last_enobufs_warn_sec >= 60) {
          g_warning ("[Netlink] Receive queue dropped events (ENOBUFS); continuing");
          last_enobufs_warn_sec = now_s;
        }
        continue;
      }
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

  /* Enlarge receive buffer to absorb fork/exec bursts without ENOBUFS */
  int rcvbuf = NETLINK_RCVBUF_BYTES;
#ifdef SO_RCVBUFFORCE
  if (setsockopt (nl_sock, SOL_SOCKET, SO_RCVBUFFORCE, &rcvbuf, sizeof (rcvbuf)) < 0)
#endif
    (void)setsockopt (nl_sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof (rcvbuf));

#ifdef NETLINK_NO_ENOBUFS
  int no_enobufs = 1;
  (void)setsockopt (nl_sock, SOL_NETLINK, NETLINK_NO_ENOBUFS, &no_enobufs, sizeof (no_enobufs));
#endif

  /* Filter strictly to PROC_EVENT_EXEC in kernel space before binding/subscribing */
  gboolean bpf_attached = attach_exec_only_bpf (nl_sock);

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

  g_message ("Real-time process exec monitoring enabled (Linux CN_IDX_PROC netlink, bpf=%s)",
             bpf_attached ? "exec-only" : "userspace");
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
  if (nl_reconnect_id > 0) {
    g_source_remove (nl_reconnect_id);
    nl_reconnect_id = 0;
  }
#ifdef __linux__
  close_netlink_socket_only ();
#else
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
#endif
  exec_callback = NULL;
  exec_user_data = NULL;
}

gboolean
preload_proc_events_active (void)
{
  return nl_sock >= 0 && nl_watch_id > 0;
}
