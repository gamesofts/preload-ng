/* preload.c - preload daemon body
 *
 * Copyright (C) 2005  Behdad Esfahbod
 * Portions Copyright (C) 2000  Andrew Henroid
 * Portions Copyright (C) 2001  Sun Microsystems (thockin@sun.com)
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "preload.h"
#include "log.h"
#include "cmdline.h"
#include "conf.h"
#include "state.h"
#include "adaptive.h"
#include "vomm.h"
#include "context.h"

#include <glib-unix.h>
#include <signal.h>
#include <grp.h>

static preload_ctx_t *ctx = NULL;

static void
daemonize (void)
{
  switch (fork ()) {
    case -1:
      g_error ("fork failed, exiting: %s", strerror (errno));
      exit (EXIT_FAILURE);
    case 0:
      break;
    default:
      if (getpid () == 1) {
        execl ("/sbin/init", "init", NULL);
        execl ("/bin/init", "init", NULL);
      }
      exit (EXIT_SUCCESS);
  }

  setsid ();
  umask (0007);
  (void)chdir ("/");
}

static gboolean
sig_handler_sync (gpointer data)
{
  switch (GPOINTER_TO_INT (data)) {
    case SIGHUP:
      preload_conf_load (ctx->conffile, FALSE);
      preload_log_reopen (ctx->logfile);
      return G_SOURCE_CONTINUE;
    case SIGUSR1:
      preload_state_dump_log ();
      preload_conf_dump_log ();
      return G_SOURCE_CONTINUE;
    case SIGUSR2:
      preload_state_save (ctx->statefile);
      return G_SOURCE_CONTINUE;
    default:
      g_message ("exit requested");
      g_main_loop_quit (ctx->main_loop);
      return G_SOURCE_REMOVE;
  }
}

static void
set_sig_handlers (void)
{
  g_unix_signal_add (SIGINT,  sig_handler_sync, GINT_TO_POINTER (SIGINT));
  g_unix_signal_add (SIGTERM, sig_handler_sync, GINT_TO_POINTER (SIGTERM));
  g_unix_signal_add (SIGHUP,  sig_handler_sync, GINT_TO_POINTER (SIGHUP));
  g_unix_signal_add (SIGUSR1, sig_handler_sync, GINT_TO_POINTER (SIGUSR1));
  g_unix_signal_add (SIGUSR2, sig_handler_sync, GINT_TO_POINTER (SIGUSR2));
  signal (SIGPIPE, SIG_IGN);
}

int
main (int argc, char **argv)
{
  ctx = preload_context_new ();
  preload_cmdline_parse (ctx, &argc, &argv);

  preload_log_init (ctx->logfile);
  preload_conf_load (ctx->conffile, !ctx->show_stats);

  if (ctx->show_stats) {
    preload_state_load (ctx->statefile);
    if (preload_is_adaptive_algorithm ()) {
      adaptive_predict ();
    } else if (preload_is_vomm_algorithm ()) {
      vomm_predict ();
    }
    preload_state_print_stats (stdout);
    preload_state_free ();
    preload_context_free (ctx);
    return EXIT_SUCCESS;
  }

  if (!ctx->foreground)
    daemonize ();
  if (0 > nice (ctx->nicelevel))
    g_warning ("%s", strerror (errno));
  g_debug ("starting up");

  ctx->main_loop = g_main_loop_new (NULL, FALSE);
  set_sig_handlers ();
  preload_state_load (ctx->statefile);

  preload_state_run (ctx->statefile);
  g_main_loop_run (ctx->main_loop);

  preload_state_save (ctx->statefile);
  preload_state_free ();
  g_debug ("exiting");

  preload_context_free (ctx);
  return EXIT_SUCCESS;
}
