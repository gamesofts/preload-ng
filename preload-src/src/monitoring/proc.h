#ifndef PROC_H
#define PROC_H

#include <stdint.h>
#include <sys/types.h>
#include <glib.h>

/* preload_memory_t: system memory and pressure conditions (all sizes in KiB). */
typedef struct _preload_memory_t
{
  int64_t total;          /* MemTotal */
  int64_t free;           /* MemFree */
  int64_t buffers;        /* Buffers */
  int64_t cached;         /* Cached */
  int64_t sreclaimable;   /* SReclaimable */
  int64_t dirty;          /* Dirty */
  int64_t writeback;      /* Writeback */
  int64_t swap_total;     /* SwapTotal */
  int64_t swap_free;      /* SwapFree */

  /* LRU list breakdown (Linux 2.6.28+) */
  int64_t active;
  int64_t inactive;
  int64_t active_anon;
  int64_t inactive_anon;
  int64_t active_file;
  int64_t inactive_file;

  /* Available memory (Linux 3.14+) */
  int64_t available;

  /* Memory PSI some avg10 (0.0 - 100.0, -1.0 if unavailable) */
  double mem_psi_some10;

  int64_t pagein;         /* total data paged in since boot (KiB) */
  int64_t pageout;        /* total data paged out since boot (KiB) */
} preload_memory_t;

/* read system memory information */
void proc_get_memstat (preload_memory_t *mem);

/* returns sum of length of maps (and optionally read-only open files), in bytes, or 0 if failed */
size_t proc_get_maps (pid_t pid, GHashTable *maps, GPtrArray **exemaps);

/* collect read-only regular open files from /proc/<pid>/fd and append to exemaps */
size_t proc_get_open_files (pid_t pid, GHashTable *maps, GPtrArray *exemaps, size_t max_total_bytes);

/* foreach process running, passes pid as key and exe path as value */
void proc_foreach (GHFunc func, gpointer user_data);

/* check if a given path is accepted by prefix filter rules */
gboolean proc_accept_file (const char *file, char * const *prefix);

/* sanitize a /proc path (handles prelink, rejects deleted/non-absolute) */
gboolean proc_sanitize_file (char *file);

/* TRUE if path is a universal base runtime/locale library excluded from exe minsize admission */
gboolean proc_is_universal_base_map (const char *path);

/* TRUE if path is a volatile log/shm/wal/media/personal-document file to exclude from mapping */
gboolean proc_is_excluded_asset (const char *path);

/* TRUE if map_path looks like an injected library (via LD_PRELOAD or /opt/ into a system bin) */
gboolean proc_is_injected_map_for_exe (const char *exe_path,
                                       const char *map_path,
                                       char * const *ld_preload_basenames);

/* TRUE if a system binary (/usr/bin, /bin, /usr/libexec) is running with LD_PRELOAD set,
 * meaning its mapped size is tainted by injected libs and their transitive DT_NEEDED deps. */
gboolean proc_should_skip_tainted_admission (const char *exe_path,
                                             char * const *ld_preload_basenames);

/* Verify /proc/<pid>/exe still resolves to expected_path (guards against PID reuse races) */
gboolean proc_pid_matches_exe (pid_t pid, const char *expected_path);

#endif
