/* preload.c - preload daemon body
 *
 * Copyright (C) 2005  Behdad Esfahbod
 * Portions Copyright (C) 2000  Andrew Henroid
 * Portions Copyright (C) 2001  Sun Microsystems (thockin@sun.com)
 *
 * This file is part of preload.
 * 
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston,
 * MA  02110-1301  USA
 */

#include "common.h"
#include "preload.h"
#include "log.h"
#include "cmdline.h"
#include "conf.h"
#include "state.h"
#include "context.h"

#include <glib-unix.h>
#include <signal.h>
#include <grp.h>

/* variables */

/* variables */

static preload_ctx_t *ctx = NULL;

/* local variables */



/* local variables */





/* Functions */

static void
daemonize (void)
{
  switch (fork ())
    {
    case -1:
      g_error ("fork failed, exiting: %s", strerror (errno));
      exit (EXIT_FAILURE);
      break;
    case 0:
      /* child */
      break;
    default:
      /* parent */
      if (getpid () == 1)
        {
          /* chain to /sbin/init if we are called as init! */
          execl ("/sbin/init", "init", NULL);
          execl ("/bin/init", "init", NULL);
        }
      exit (EXIT_SUCCESS);
    }

  /* disconnect */
  setsid ();
  umask (0007);

  /* get outta the way */
  (void) chdir ("/");
}


/* signal handling */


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
    default: /* everything else is an exit request */
      g_message ("exit requested");
      g_main_loop_quit (ctx->main_loop);
      return G_SOURCE_REMOVE;
  }
}

static void
set_sig_handlers (void)
{
  /* trap key signals */
  g_unix_signal_add (SIGINT,  sig_handler_sync, GINT_TO_POINTER (SIGINT));
  g_unix_signal_add (SIGQUIT, sig_handler_sync, GINT_TO_POINTER (SIGQUIT));
  g_unix_signal_add (SIGTERM, sig_handler_sync, GINT_TO_POINTER (SIGTERM));
  g_unix_signal_add (SIGHUP,  sig_handler_sync, GINT_TO_POINTER (SIGHUP));
  g_unix_signal_add (SIGUSR1, sig_handler_sync, GINT_TO_POINTER (SIGUSR1));
  g_unix_signal_add (SIGUSR2, sig_handler_sync, GINT_TO_POINTER (SIGUSR2));
  signal (SIGPIPE, SIG_IGN);
}


int
main (int argc, char **argv)
{
  /* initialize */
  /* initialize */
  ctx = preload_context_new();
  
  preload_cmdline_parse (ctx, &argc, &argv);
  
  preload_log_init (ctx->logfile);
  preload_conf_load (ctx->conffile, TRUE);
  if (!ctx->foreground)
    daemonize ();
  if (0 > nice (ctx->nicelevel))
    g_warning ("%s", strerror (errno));
  g_debug ("starting up");
  ctx->main_loop = g_main_loop_new (NULL, FALSE);
  /* GLib signal sources run in the main context; install them after daemonizing
   * and after the loop exists so exit signals can safely quit it. */
  set_sig_handlers ();
  preload_state_load (ctx->statefile);

  /* main loop */
  preload_state_run (ctx->statefile);
  g_main_loop_run (ctx->main_loop);

  /* clean up */
  preload_state_save (ctx->statefile);
  if (preload_is_debugging ())
    preload_state_free ();
  g_debug ("exiting");
  
  preload_context_free(ctx);
  return EXIT_SUCCESS;
}
