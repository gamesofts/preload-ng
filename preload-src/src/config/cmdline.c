/* cmdline.c - preload command-line options handling routines
 *
 * Copyright (C) 2005,2006,2007  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "cmdline.h"
#include "preload.h"
#include "context.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>

#define DEFAULT_LOGLEVEL_STRING		G_STRINGIFY(DEFAULT_LOGLEVEL)
#define DEFAULT_NICELEVEL_STRING	G_STRINGIFY(DEFAULT_NICELEVEL)

static const struct option opts[] = {
  {"help", 0, 0, 'h'},
  {"version", 0, 0, 'v'},
  {"conffile", 1, 0, 'c'},
  {"statefile", 1, 0, 's'},
  {"logfile", 1, 0, 'l'},
  {"foreground", 0, 0, 'f'},
  {"nice", 1, 0, 'n'},
  {"verbose", 1, 0, 'V'},
  {"debug", 0, 0, 'd'},
  {"stats", 0, 0, 'S'},
  {NULL, 0, 0, 0},
};

static const char *help2man_str = "Display command line parameters and their default values, and exit.";
static const char *opts_help[] = {
  "Display this information and exit.",
  "Display version information and exit.",
  "Set configuration file. Empty string means no conf file.",
  "Set state file to load/save. Empty string means no state.",
  "Set log file. Empty string means to log to stderr.",
  "Run in foreground, do not daemonize.",
  "Nice level.",
  "Set the verbosity level. Levels 0 to 10 are recognized.",
  "Debug mode: --logfile '' --foreground --verbose 9",
  "Print adaptive cache hit-rate & model telemetry from statefile and exit.",
};
static const char *opts_default[] = {
  NULL,
  NULL,
  DEFAULT_CONFFILE,
  DEFAULT_STATEFILE,
  DEFAULT_LOGFILE,
  NULL,
  DEFAULT_NICELEVEL_STRING,
  DEFAULT_LOGLEVEL_STRING,
  NULL,
  NULL,
};

static void version_func (void) G_GNUC_NORETURN;
static void help_func (gboolean err, gboolean help2man) G_GNUC_NORETURN;

static int
parse_int_option (const char *name, const char *value)
{
  char *end = NULL;
  long parsed;

  errno = 0;
  parsed = strtol (value, &end, 10);
  if (errno || !end || *end || parsed < INT_MIN || parsed > INT_MAX) {
    fprintf (stderr, "%s: invalid integer for --%s: %s\n", PACKAGE, name, value);
    exit (EXIT_FAILURE);
  }

  return (int)parsed;
}

void
preload_cmdline_parse (preload_ctx_t *ctx, int *argc, char ***argv)
{
  for (;;) {
    int i = getopt_long (*argc, *argv, "hHvc:s:l:fn:V:dS", opts, NULL);
    if (i == -1)
      break;
    switch (i) {
      case 'c':
        g_free (ctx->conffile);
        ctx->conffile = g_strdup (optarg);
        break;
      case 's':
        g_free (ctx->statefile);
        ctx->statefile = g_strdup (optarg);
        break;
      case 'l':
        g_free (ctx->logfile);
        ctx->logfile = g_strdup (optarg);
        break;
      case 'f':
        ctx->foreground = TRUE;
        break;
      case 'n':
        ctx->nicelevel = parse_int_option ("nice", optarg);
        break;
      case 'V':
        preload_log_level = parse_int_option ("verbose", optarg);
        break;
      case 'd':
        g_free (ctx->logfile);
        ctx->logfile = NULL;
        ctx->foreground = TRUE;
        preload_log_level = 9;
        break;
      case 'S':
        ctx->show_stats = TRUE;
        ctx->foreground = TRUE;
        g_free (ctx->logfile);
        ctx->logfile = NULL;
        preload_log_level = 1;
        break;
      case 'v':
        version_func ();
      case 'H':
      case 'h':
      default:
        help_func (i != 'h' && i != 'H', i == 'H');
    }
  }

  *argc -= optind;
  *argv += optind;
}

static void
version_func (void)
{
  printf ("%s\n\n"
          "Adaptive HDD & Spare-RAM Readahead Daemon for Linux.\n"
          "Copyright (C) 2005-2008 Behdad Esfahbod.\n"
          "Copyright (C) 2024-2026 Preload-NG Contributors.\n"
          "Licensed under GNU GPL v2+. There is NO warranty.\n",
          PACKAGE_STRING);
  exit (EXIT_SUCCESS);
}

static void
help_func (gboolean err, gboolean help2man)
{
  FILE *f = err ? stderr : stdout;
  const struct option *opt;
  const char **hlp, **dft;
  int max = 0;

  fprintf (f, "Usage: %s [OPTION]...\n"
           "%s is an adaptive readahead daemon that prefetches high-value files\n"
           "into spare RAM to accelerate HDD Linux systems over long-term use.\n\n",
           PACKAGE, PACKAGE_NAME);

  for (opt = opts; opt->name; opt++) {
    int size = (int)strlen (opt->name);
    if (size > max)
      max = size;
  }

  for (opt = opts, hlp = opts_help, dft = opts_default;
       opt->name; opt++, hlp++, dft++) {
    fprintf (f, "  -%c, --%-*s  %s\n",
             opt->val, max, opt->name,
             opt->val == 'h' && help2man ? help2man_str : *hlp);
    if (*dft)
      fprintf (f, "          %*s(default is %s)\n", max, "", *dft);
  }

  fprintf (f, "\nReport bugs to <%s>\n", PACKAGE_BUGREPORT);
  exit (err ? EXIT_FAILURE : EXIT_SUCCESS);
}
