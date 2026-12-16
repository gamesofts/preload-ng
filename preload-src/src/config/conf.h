#ifndef CONF_H
#define CONF_H

#include <glib.h>

/* units */
#define bytes		   1
#define kilobytes	1024
#define megabytes	   1
#define days		   1

#define seconds		   1
#define minutes		  60
#define hours		3600

#define signed_integer_percent	   1
#define processes	   1

typedef enum {
  PRELOAD_ALGO_ADAPTIVE = 0,
  PRELOAD_ALGO_VOMM     = 1,
  PRELOAD_ALGO_MARKOV   = 2
} preload_algo_t;

typedef struct _preload_conf_t
{
  /* conf values. see preload.conf for a description of these */
  struct _conf_model {
    int cycle;
    gboolean usecorrelation;

    int minsize;

    /* memory usage adjustment (signed percentages) */
    int memtotal;
    int memfree;
    int memcached;
    int membuffers;

    /* spare-RAM & long-term learning controls */
    int memreserve;     /* hard minimum reserved RAM in MB */
    int maxcachepct;    /* hard ceiling % of total RAM preload may keep warm */
    int halflifedays;   /* exponential decay half-life in days */
  } model;

  struct _conf_system {
    gboolean doscan;
    gboolean dopredict;
    int autosave;

    char **mapprefix;
    char **exeprefix;

    int maxprocs;       /* 0 = auto (1 sequential on HDD, up to 4 on SSD) */
    enum {
      SORT_NONE  = 0,
      SORT_PATH  = 1,
      SORT_INODE = 2,
      SORT_BLOCK = 3
    } sortstrategy;

    char *prediction_algorithm;  /* "Adaptive", "VOMM", or "Markov" */

    /* HDD protection & discovery controls */
    int iobudget;            /* max MB of cold disk reads per cycle */
    int iobusypct;           /* disk utilization % above which preload yields */
    gboolean trackopenfiles; /* inspect /proc/<pid>/fd for read-only asset files */
    gboolean usenetlink;     /* use Linux CN_IDX_PROC exec events when permitted */
    gboolean pauseonbattery; /* pause heavy disk prefetch on battery power */

    /* Optional hot cache directory warming (e.g. browser/CEF/IDE caches) */
    char **warmdirs;
    int warmdirs_maxmb;
    int warmdirs_maxage_days;
  } system;

} preload_conf_t;

extern preload_conf_t conf[1];

void preload_conf_load (const char *conffile, gboolean fail);
void preload_conf_dump_log (void);

preload_algo_t preload_get_algorithm (void);
gboolean preload_is_vomm_algorithm (void);
gboolean preload_is_adaptive_algorithm (void);
gboolean preload_is_markov_algorithm (void);

#endif
