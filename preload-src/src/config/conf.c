/* conf.c - preload configuration handling routines
 *
 * Copyright (C) 2005  Behdad Esfahbod
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "log.h"
#include "conf.h"
#include "state.h"

#include <math.h>
#include <time.h>

preload_conf_t conf[1];

static void
free_conf (preload_conf_t *c)
{
  g_strfreev (c->system.mapprefix);
  g_strfreev (c->system.exeprefix);
  g_strfreev (c->system.warmdirs);
  g_free (c->system.prediction_algorithm);
}

static void
set_default_conf (preload_conf_t *c)
{
#define true TRUE
#define false FALSE
#define default_integer(def, unit) (unit * def)
#define default_boolean(def, unit) def
#define default_enum(def, unit) def
#define default_string_list(def, unit) NULL
#define default_string(def, unit) g_strdup(def)
#define confkey(grp, type, key, def, unit) \
      c->grp.key = default_##type (def, unit);
#include "confkeys.h"
#undef confkey
#undef true
#undef false
}

void
preload_conf_load (const char *conffile, gboolean fail)
{
  GKeyFile *f = NULL;
  GError *e = NULL;
  preload_conf_t newconf;
  memset (&newconf, 0, sizeof (newconf));
  GLogLevelFlags flags = fail ? G_LOG_LEVEL_ERROR : G_LOG_LEVEL_CRITICAL;

  set_default_conf (&newconf);
  if (conffile && *conffile)
    {
      preload_conf_t dummyconf;
      memset (&dummyconf, 0, sizeof (dummyconf));
      g_message ("loading conf from %s", conffile);
      f = g_key_file_new ();
      if (!g_key_file_load_from_file (f, conffile, G_KEY_FILE_NONE, &e)) {
        g_log (G_LOG_DOMAIN, flags, "failed loading conf from %s: %s", conffile, e->message);
        goto error;
      }

#define get_integer(grp, key, unit) (unit * g_key_file_get_integer (f, grp, key, &e))
#define get_enum(grp, key, unit) (g_key_file_get_integer (f, grp, key, &e))
#define get_boolean(grp, key, unit) g_key_file_get_boolean (f, grp, key, &e)
#define get_string_list(grp, key, unit) g_key_file_get_string_list (f, grp, key, NULL, &e)
#define get_string(grp, key, unit) g_key_file_get_string (f, grp, key, &e)
#define free_integer(v)
#define free_enum(v)
#define free_boolean(v)
#define free_string_list(v) g_strfreev(v)
#define free_string(v) g_free(v)
#define confkey(grp, type, key, def, unit) \
        dummyconf.grp.key = get_##type (G_STRINGIFY(grp), G_STRINGIFY(key), unit); \
        if (!e) { \
          free_##type (newconf.grp.key); \
          newconf.grp.key = dummyconf.grp.key; \
        } else if (e->code != G_KEY_FILE_ERROR_KEY_NOT_FOUND && \
                   e->code != G_KEY_FILE_ERROR_GROUP_NOT_FOUND) { \
          g_log (G_LOG_DOMAIN, flags, "failed loading conf key %s.%s: %s", \
                 G_STRINGIFY(grp), G_STRINGIFY(key), e->message); \
          g_error_free (e); \
          e = NULL; \
          goto error; \
        } else { \
          g_error_free (e); \
          e = NULL; \
        }
#include "confkeys.h"
#undef confkey

      /* Backward compatibility: legacy preload.conf used "processes" as alias for maxprocs */
      if (!g_key_file_has_key (f, "system", "maxprocs", NULL) &&
          g_key_file_has_key (f, "system", "processes", NULL)) {
        int legacy_procs = g_key_file_get_integer (f, "system", "processes", &e);
        if (!e) {
          newconf.system.maxprocs = legacy_procs;
        } else {
          g_clear_error (&e);
        }
      }

      g_key_file_free (f);
      f = NULL;
      g_debug ("loading conf done");
    }

  /* Clamp critical parameters to safe ranges */
  if (newconf.model.cycle < 2)
    newconf.model.cycle = 2;
  if (newconf.model.minsize < 4096)
    newconf.model.minsize = 4096;
  if (newconf.model.memreserve < 32)
    newconf.model.memreserve = 32;
  if (newconf.model.maxcachepct < 5)
    newconf.model.maxcachepct = 5;
  if (newconf.model.maxcachepct > 90)
    newconf.model.maxcachepct = 90;
  if (newconf.model.halflifedays < 1)
    newconf.model.halflifedays = 1;
  if (newconf.system.iobudget < 1)
    newconf.system.iobudget = 1;
  if (newconf.system.iobusypct < 5)
    newconf.system.iobusypct = 5;
  if (newconf.system.iobusypct > 100)
    newconf.system.iobusypct = 100;
  if (newconf.system.autosave < 60)
    newconf.system.autosave = 60;
  if (newconf.system.warmdirs_maxmb < 16)
    newconf.system.warmdirs_maxmb = 16;
  if (newconf.system.warmdirs_maxmb > 4096)
    newconf.system.warmdirs_maxmb = 4096;
  if (newconf.system.warmdirs_maxage_days < 0)
    newconf.system.warmdirs_maxage_days = 0;

  if (newconf.system.prediction_algorithm) {
    char *s = newconf.system.prediction_algorithm;
    g_strstrip (s);
    gsize slen = strlen (s);
    if (slen >= 2 && ((s[0] == '"' && s[slen - 1] == '"') ||
                      (s[0] == '\'' && s[slen - 1] == '\''))) {
      s[slen - 1] = '\0';
      memmove (s, s + 1, slen - 1);
    }
  }

  /* free the old configuration */
  free_conf (conf);

  *conf = newconf;
  return;

error:
  if (e)
    g_error_free (e);
  if (f)
    g_key_file_free (f);
  free_conf (&newconf);
}

void
preload_conf_dump_log (void)
{
  const char *curgrp = "";
  time_t curtime;
  char *timestr;

  g_message ("conf log dump requested");
  curtime = time (NULL);
  timestr = ctime (&curtime);
  fprintf (stderr, "#\n");
  fprintf (stderr, "# loaded configuration at %s", timestr);
#define print_integer(v, unit) \
        fprintf (stderr, "%d", v / unit);
#define print_enum(v, unit) \
        fprintf (stderr, "%d", v);
#define print_boolean(v, unit) \
        fprintf (stderr, "%s", v ? "true" : "false");
#define print_string(v, unit) \
        fprintf (stderr, "%s", v ? v : "");
#define print_string_list(v, unit) G_STMT_START {\
          char **p = v; \
          if (p && *p) \
            fprintf (stderr, "%s", *p++); \
          while (p && *p) \
            fprintf (stderr, ";%s", *p++); \
        } G_STMT_END
#define confkey(grp, type, key, def, unit) \
        if (strcmp (G_STRINGIFY(grp), curgrp)) \
          fprintf (stderr, "[%s]\n", curgrp = G_STRINGIFY(grp)); \
        fprintf (stderr, "%s = ", G_STRINGIFY(key)); \
        print_##type (conf->grp.key, unit); \
        fprintf (stderr, "\n");
#include "confkeys.h"
#undef confkey
  fprintf (stderr, "# loaded configuration - end\n");
  fprintf (stderr, "#\n");
  g_debug ("conf log dump done");
}

static char *
normalize_algo_name (const char *algo)
{
  char *normalized;
  gsize len;

  if (!algo)
    return NULL;

  normalized = g_strdup (algo);
  g_strstrip (normalized);
  len = strlen (normalized);
  if (len >= 2 &&
      ((normalized[0] == '"' && normalized[len - 1] == '"') ||
       (normalized[0] == '\'' && normalized[len - 1] == '\''))) {
    normalized[len - 1] = '\0';
    memmove (normalized, normalized + 1, len - 1);
  }
  return normalized;
}

preload_algo_t
preload_get_algorithm (void)
{
  char *norm = normalize_algo_name (conf->system.prediction_algorithm);
  preload_algo_t algo = PRELOAD_ALGO_ADAPTIVE;

  if (!norm || !*norm) {
    g_free (norm);
    return PRELOAD_ALGO_ADAPTIVE;
  }

  if (g_ascii_strcasecmp (norm, "Adaptive") == 0 ||
      g_ascii_strcasecmp (norm, "Ensemble") == 0) {
    algo = PRELOAD_ALGO_ADAPTIVE;
  } else if (g_ascii_strcasecmp (norm, "VOMM") == 0) {
    algo = PRELOAD_ALGO_VOMM;
  } else if (g_ascii_strcasecmp (norm, "Markov") == 0) {
    algo = PRELOAD_ALGO_MARKOV;
  }

  g_free (norm);
  return algo;
}

gboolean
preload_is_vomm_algorithm (void)
{
  preload_algo_t a = preload_get_algorithm ();
  return a == PRELOAD_ALGO_VOMM || a == PRELOAD_ALGO_ADAPTIVE;
}

gboolean
preload_is_adaptive_algorithm (void)
{
  return preload_get_algorithm () == PRELOAD_ALGO_ADAPTIVE;
}

gboolean
preload_is_markov_algorithm (void)
{
  return preload_get_algorithm () == PRELOAD_ALGO_MARKOV;
}
