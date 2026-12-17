/* proc.c - Process, memory, map, and read-only asset discovery routines
 *
 * Copyright (C) 2005  Behdad Esfahbod
 * Copyright (C) 2004  Soeren Sandmann
 * Copyright (C) 2024-2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include "common.h"
#include "log.h"
#include "proc.h"
#include "conf.h"
#include "state.h"

#include <dirent.h>

/* Max single mapping size to track (256 MB) to avoid sparse virtual reservations */
#define MAX_SINGLE_MAP_BYTES     (256UL * 1024UL * 1024UL)
/* Bounds for read-only asset files discovered via /proc/<pid>/fd */
#define OPEN_FILE_MIN_BYTES      (16UL * 1024UL)
#define OPEN_FILE_MAX_BYTES      (32UL * 1024UL * 1024UL)
#define OPEN_FILE_MAX_FDS_SCAN   128

gboolean
proc_sanitize_file (char *file)
{
  char *p;

  if (!file || *file != '/')
    return FALSE;

  /* Preserve prelinked original path */
  p = strstr (file, ".#prelink#.");
  if (p) {
    *p = '\0';
    return TRUE;
  }

  /* Ignore deleted files and memfd/anon paths */
  if (strstr (file, "(deleted)") || strncmp (file, "/memfd:", 7) == 0)
    return FALSE;

  return TRUE;
}

gboolean
proc_accept_file (const char *file, char * const *prefix)
{
  if (!file)
    return FALSE;

  if (prefix) {
    for (; *prefix; prefix++) {
      const char *p = *prefix;
      gboolean accept;
      if (*p == '!') {
        p++;
        accept = FALSE;
      } else {
        accept = TRUE;
      }
      if (!strncmp (file, p, strlen (p)))
        return accept;
    }
  }

  return TRUE;
}

/* Universal base C-runtime / locale / system plumbing libraries mapped by almost every
 * tiny CLI process (e.g. cat, sed, iostat, pgrep, ping). Excluded from the `minsize`
 * admission check so short-lived CLI utilities don't pollute the prediction model on the
 * back of glibc + locale-archive (~10MB). Still tracked normally for admitted real apps. */
gboolean
proc_is_universal_base_map (const char *path)
{
  static const char *const base_pats[] = {
    "/libc-", "/libc.so", "/ld-2.", "/ld-linux",
    "locale-archive", "/usr/lib/locale/", "/gconv",
    "/libm-", "/libm.so", "/libpthread", "/libdl-", "/libdl.so",
    "/librt-", "/librt.so", "/libgcc_s", "/libresolv",
    "/libnsl", "/libnss_", "/libselinux", "/libpcre",
    "/libtinfo", "/libncurses", "/libcap.", "/libidn",
    "/libunistring", "/libacl", "/libattr", "/libaudit",
    "/libpam", "/libprocps", "/libsystemd", "/liblzma",
    "/liblz4", "/libgcrypt", "/libgpg-error", "/libz.",
    "/libblkid", "/libmount", "/libuuid", "/libsmartcols", "/libudev",
    "/libcrypto", "/libssl", "/libkrb5", "/libk5crypto", "/libgssapi",
    "/libldap", "/liblber", "/libsasl", "/libkeyutils", "/libcom_err",
    NULL
  };

  if (!path)
    return TRUE;

  for (int i = 0; base_pats[i] != NULL; i++) {
    if (strstr (path, base_pats[i]) != NULL)
      return TRUE;
  }

  return FALSE;
}

/* Reject transient, streaming media, volatile DB/log files, and personal user documents
 * from both mmap and open-fd tracking (protects privacy and prevents cache noise). */
gboolean
proc_is_excluded_asset (const char *path)
{
  static const char *const bad_exts[] = {
    ".mp4", ".mkv", ".avi", ".mov", ".webm", ".flv", ".wmv",
    ".mp3", ".flac", ".ogg", ".wav", ".iso", ".img", ".vdi", ".qcow2",
    ".log", ".klog", ".tmp", ".temp", ".lock", ".pid", ".swp",
    ".sqlite-wal", ".sqlite-shm", ".sqlite-journal",
    ".db-wal", ".db-shm", ".db-journal",
    NULL
  };
  static const char *const home_doc_exts[] = {
    ".pdf", ".doc", ".docx", ".xls", ".xlsx", ".ppt", ".pptx",
    ".odt", ".ods", ".odp", ".epub", ".zip", ".tar", ".gz", ".7z", ".rar",
    NULL
  };
  static const char *const bad_substrs[] = {
    "/.cache/Trash/", "/Trash/", "/gvfs-metadata/",
    NULL
  };
  static const char *const home_private_dirs[] = {
    "/Downloads/", "/Documents/", "/Desktop/", "/Pictures/", "/Videos/", "/Music/",
    "/下载/", "/文档/", "/桌面/", "/图片/", "/视频/", "/音乐/",
    NULL
  };
  size_t len;

  if (!path)
    return TRUE;

  for (int i = 0; bad_substrs[i] != NULL; i++) {
    if (strstr (path, bad_substrs[i]) != NULL)
      return TRUE;
  }

  len = strlen (path);
  for (int i = 0; bad_exts[i] != NULL; i++) {
    size_t elen = strlen (bad_exts[i]);
    if (len > elen && g_ascii_strcasecmp (path + len - elen, bad_exts[i]) == 0)
      return TRUE;
  }

  if (strncmp (path, "/home/", 6) == 0) {
    for (int i = 0; home_private_dirs[i] != NULL; i++) {
      if (strstr (path, home_private_dirs[i]) != NULL)
        return TRUE;
    }
    for (int i = 0; home_doc_exts[i] != NULL; i++) {
      size_t elen = strlen (home_doc_exts[i]);
      if (len > elen && g_ascii_strcasecmp (path + len - elen, home_doc_exts[i]) == 0)
        return TRUE;
    }
  }

  return FALSE;
}

gboolean
proc_pid_matches_exe (pid_t pid, const char *expected_path)
{
  char proc_path[64];
  char exe_buf[FILELEN] = {0};
  ssize_t rlen;

  if (pid <= 0 || !expected_path)
    return FALSE;

  g_snprintf (proc_path, sizeof (proc_path), "/proc/%d/exe", pid);
  rlen = readlink (proc_path, exe_buf, sizeof (exe_buf) - 1);
  if (rlen <= 0 || rlen >= (ssize_t)(sizeof (exe_buf) - 1))
    return FALSE;
  exe_buf[rlen] = '\0';

  if (!proc_sanitize_file (exe_buf))
    return FALSE;

  return strcmp (exe_buf, expected_path) == 0;
}

/* Extract basenames from LD_PRELOAD= in /proc/<pid>/environ (caller frees with g_strfreev). */
static char **
proc_read_ld_preload_basenames (pid_t pid)
{
  char env_path[64];
  char buf[16384];
  int fd;
  ssize_t n;
  GPtrArray *list = NULL;

  g_snprintf (env_path, sizeof (env_path), "/proc/%d/environ", pid);
  fd = open (env_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return NULL;

  n = read (fd, buf, sizeof (buf) - 1);
  close (fd);
  if (n <= 0)
    return NULL;
  buf[n] = '\0';

  ssize_t pos = 0;
  while (pos < n) {
    const char *entry = buf + pos;
    size_t elen = strlen (entry);
    if (strncmp (entry, "LD_PRELOAD=", 11) == 0 && entry[11] != '\0') {
      const char *p = entry + 11;
      list = g_ptr_array_new ();
      while (*p) {
        while (*p == ':' || *p == ' ' || *p == '\t')
          p++;
        if (!*p)
          break;
        const char *start = p;
        while (*p && *p != ':' && *p != ' ' && *p != '\t')
          p++;
        const char *slash = p;
        while (slash > start && slash[-1] != '/')
          slash--;
        if (p > slash)
          g_ptr_array_add (list, g_strndup (slash, (gsize)(p - slash)));
      }
      break;
    }
    pos += (ssize_t)elen + 1;
  }

  if (!list || list->len == 0) {
    if (list)
      g_ptr_array_free (list, TRUE);
    return NULL;
  }

  g_ptr_array_add (list, NULL);
  return (char **)g_ptr_array_free (list, FALSE);
}

static gboolean
is_system_bin_path (const char *exe_path)
{
  return exe_path != NULL &&
         (strncmp (exe_path, "/usr/bin/", 9) == 0 ||
          strncmp (exe_path, "/bin/", 5) == 0 ||
          strncmp (exe_path, "/usr/libexec/", 13) == 0);
}

gboolean
proc_should_skip_tainted_admission (const char *exe_path,
                                    char * const *ld_preload_basenames)
{
  return is_system_bin_path (exe_path) &&
         ld_preload_basenames != NULL &&
         ld_preload_basenames[0] != NULL;
}

gboolean
proc_is_injected_map_for_exe (const char *exe_path,
                              const char *map_path,
                              char * const *ld_preload_basenames)
{
  if (!map_path)
    return FALSE;

  if (ld_preload_basenames) {
    const char *base = strrchr (map_path, '/');
    base = base ? (base + 1) : map_path;
    for (int i = 0; ld_preload_basenames[i] != NULL; i++) {
      if (strcmp (base, ld_preload_basenames[i]) == 0)
        return TRUE;
    }
  }

  /* Standard distro binaries in /usr/bin, /bin, /usr/libexec do not legitimately
   * link /opt/ libraries; any /opt/ mapping inside them comes from LD_PRELOAD or
   * third-party wrapper injection (e.g. Electron/CEF apps spawning head/ip/tr). */
  if (is_system_bin_path (exe_path) && strncmp (map_path, "/opt/", 5) == 0)
    return TRUE;

  return FALSE;
}

/* Helper to insert or deduplicate a map into maps table and exemaps array.
 * Returns TRUE if a unique map was added (or counted), FALSE if skipped as duplicate. */
static gboolean
register_map_entry (const char *file,
                    size_t offset,
                    size_t length,
                    gboolean is_open_file,
                    GHashTable *maps,
                    GPtrArray **exemaps,
                    GHashTable *seen_exemaps)
{
  gpointer orig_map;
  gpointer value;
  preload_map_t *map;
  gboolean map_is_new = FALSE;

  map = preload_map_new (file, offset, length);
  if (!map)
    return FALSE;
  map->is_open_file = is_open_file;

  if (maps) {
    if (g_hash_table_lookup_extended (maps, map, &orig_map, &value)) {
      preload_map_free (map);
      map = (preload_map_t *)orig_map;
    } else {
      map_is_new = TRUE;
    }
  } else {
    map_is_new = TRUE;
  }

  if (exemaps) {
    if (seen_exemaps && g_hash_table_contains (seen_exemaps, map)) {
      if (map_is_new)
        preload_map_free (map);
      return FALSE;
    }
    preload_exemap_t *exemap = preload_exemap_new (map);
    g_ptr_array_add (*exemaps, exemap);
    if (seen_exemaps)
      g_hash_table_add (seen_exemaps, map);
    return TRUE;
  } else if (map_is_new) {
    preload_map_free (map);
  }
  return TRUE;
}

size_t
proc_get_maps (pid_t pid, GHashTable *maps, GPtrArray **exemaps)
{
  char name[64] = {0};
  char exe_buf[FILELEN] = {0};
  const char *exe_path = NULL;
  char **ld_preload = NULL;
  GHashTable *seen_exemaps = NULL;
  FILE *in;
  size_t size = 0;
  char buffer[2048] = {0};

  if (exemaps)
    *exemaps = g_ptr_array_new ();

  g_snprintf (name, sizeof (name), "/proc/%d/maps", pid);
  in = fopen (name, "r");
  if (!in)
    return 0;

  gboolean admission_only = (maps == NULL && exemaps == NULL);
  if (admission_only) {
    char exe_link[64];
    g_snprintf (exe_link, sizeof (exe_link), "/proc/%d/exe", pid);
    ssize_t rlen = readlink (exe_link, exe_buf, sizeof (exe_buf) - 1);
    if (rlen > 0 && rlen < (ssize_t)(sizeof (exe_buf) - 1)) {
      exe_buf[rlen] = '\0';
      if (proc_sanitize_file (exe_buf))
        exe_path = exe_buf;
    }
    ld_preload = proc_read_ld_preload_basenames (pid);
    if (proc_should_skip_tainted_admission (exe_path, ld_preload)) {
      /* Defer admission: LD_PRELOAD pulls transitive DT_NEEDED system libs into
       * tiny child utilities (e.g. tr/head/ip spawned by Electron/CEF wrappers). */
      fclose (in);
      g_strfreev (ld_preload);
      return 0;
    }
  } else if (exemaps) {
    seen_exemaps = g_hash_table_new ((GHashFunc)preload_map_hash, (GEqualFunc)preload_map_equal);
  }

  while (fgets (buffer, sizeof (buffer) - 1, in)) {
    char file[FILELEN] = {0};
    char perms[16] = {0};
    unsigned long start = 0, end = 0, offset = 0;
    size_t length;
    int count;

    count = sscanf (buffer, "%lx-%lx %15s %lx %*x:%*x %*u %" FILELENSTR "[^\n]",
                    &start, &end, perms, &offset, file);

    if (count != 5)
      continue;

    /* Trim leading spaces left by %[^\n] */
    char *fpath = file;
    while (*fpath == ' ' || *fpath == '\t')
      fpath++;

    /* Only readable mappings (skip guard pages '---p') */
    if (perms[0] != 'r')
      continue;

    if (!proc_sanitize_file (fpath) ||
        !proc_accept_file (fpath, conf->system.mapprefix) ||
        proc_is_excluded_asset (fpath))
      continue;

    if (end <= start)
      continue;
    length = (size_t)(end - start);
    if (length == 0 || length > MAX_SINGLE_MAP_BYTES)
      continue;

    if (admission_only) {
      /* Exclude universal libc/locale/plumbing maps AND LD_PRELOAD / /opt/ injected libs
       * when checking whether a new executable is large enough to track. */
      if (!proc_is_universal_base_map (fpath) &&
          !proc_is_injected_map_for_exe (exe_path, fpath, ld_preload))
        size += length;
      continue;
    }

    if (register_map_entry (fpath, (size_t)offset, length, FALSE, maps, exemaps, seen_exemaps))
      size += length;
  }

  fclose (in);
  g_strfreev (ld_preload);
  if (seen_exemaps)
    g_hash_table_destroy (seen_exemaps);

  if (size > 0 && conf->system.trackopenfiles && exemaps) {
    size += proc_get_open_files (pid, maps, *exemaps, 64UL * 1024UL * 1024UL);
  }

  return size;
}

/* Check /proc/<pid>/fdinfo/<fd> flags to verify the fd was opened read-only (O_RDONLY). */
static gboolean
fd_is_readonly (pid_t pid, const char *fd_name)
{
  char info_path[96];
  char buf[256];
  int fd;
  ssize_t n;
  const char *p;

  g_snprintf (info_path, sizeof (info_path), "/proc/%d/fdinfo/%s", pid, fd_name);
  fd = open (info_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return FALSE;
  n = read (fd, buf, sizeof (buf) - 1);
  close (fd);
  if (n <= 0)
    return FALSE;
  buf[n] = '\0';

  p = strstr (buf, "flags:");
  if (!p)
    return FALSE;

  unsigned long flags = strtoul (p + 6, NULL, 8);
  return (flags & O_ACCMODE) == O_RDONLY;
}

size_t
proc_get_open_files (pid_t pid, GHashTable *maps, GPtrArray *exemaps, size_t max_total_bytes)
{
  char dir_path[64];
  DIR *dir;
  struct dirent *ent;
  GHashTable *seen_paths;
  size_t added_bytes = 0;
  int scanned = 0;

  if (!exemaps || max_total_bytes == 0)
    return 0;

  g_snprintf (dir_path, sizeof (dir_path), "/proc/%d/fd", pid);
  dir = opendir (dir_path);
  if (!dir)
    return 0;

  /* Track paths already mapped so we don't duplicate full-file entries */
  seen_paths = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  for (guint i = 0; i < exemaps->len; i++) {
    preload_exemap_t *em = g_ptr_array_index (exemaps, i);
    if (em && em->map && em->map->path)
      g_hash_table_add (seen_paths, g_strdup (em->map->path));
  }

  while ((ent = readdir (dir)) != NULL && scanned < OPEN_FILE_MAX_FDS_SCAN && added_bytes < max_total_bytes) {
    char link_path[96];
    char target[FILELEN] = {0};
    ssize_t len;
    struct stat st;

    if (ent->d_name[0] == '.')
      continue;
    scanned++;

    g_snprintf (link_path, sizeof (link_path), "/proc/%d/fd/%s", pid, ent->d_name);
    len = readlink (link_path, target, sizeof (target) - 1);
    if (len <= 0 || len >= (ssize_t)(sizeof (target) - 1))
      continue;
    target[len] = '\0';

    if (!proc_sanitize_file (target) ||
        !proc_accept_file (target, conf->system.mapprefix) ||
        proc_is_excluded_asset (target) ||
        g_hash_table_contains (seen_paths, target))
      continue;

    if (!fd_is_readonly (pid, ent->d_name))
      continue;

    if (stat (target, &st) != 0 || !S_ISREG (st.st_mode))
      continue;

    if ((size_t)st.st_size < OPEN_FILE_MIN_BYTES || (size_t)st.st_size > OPEN_FILE_MAX_BYTES)
      continue;

    if (added_bytes + (size_t)st.st_size > max_total_bytes)
      continue;

    register_map_entry (target, 0, (size_t)st.st_size, TRUE, maps, &exemaps, NULL);
    g_hash_table_add (seen_paths, g_strdup (target));
    added_bytes += (size_t)st.st_size;
  }

  closedir (dir);
  g_hash_table_destroy (seen_paths);
  return added_bytes;
}

static gboolean
parse_pid (const char *s, pid_t *pid)
{
  char *end = NULL;
  long value;

  if (!s || !*s)
    return FALSE;

  errno = 0;
  value = strtol (s, &end, 10);
  if (errno || !end || *end || value <= 0 || value > G_MAXINT)
    return FALSE;

  *pid = (pid_t)value;
  return TRUE;
}

void
proc_foreach (GHFunc func, gpointer user_data)
{
  DIR *proc;
  struct dirent *entry;
  pid_t selfpid = getpid ();

  proc = opendir ("/proc");
  if (!proc)
    g_error ("failed opening /proc: %s", strerror (errno));

  while ((entry = readdir (proc))) {
    if (entry->d_name) {
      pid_t pid;
      char name[64] = {0};
      char exe_buffer[FILELEN] = {0};
      ssize_t len;

      if (!parse_pid (entry->d_name, &pid))
        continue;

      if (pid == selfpid)
        continue;

      g_snprintf (name, sizeof (name), "/proc/%s/exe", entry->d_name);
      len = readlink (name, exe_buffer, sizeof (exe_buffer) - 1);
      if (len <= 0 || len >= (ssize_t)(sizeof (exe_buffer) - 1))
        continue;
      exe_buffer[len] = '\0';

      if (!proc_sanitize_file (exe_buffer) || !proc_accept_file (exe_buffer, conf->system.exeprefix))
        continue;

      func (GUINT_TO_POINTER (pid), exe_buffer, user_data);
    }
  }

  closedir (proc);
}

#define read_proc_file(filename, buf) G_STMT_START { \
  int _fd; ssize_t _len = 0; \
  if ((_fd = open (filename, O_RDONLY | O_CLOEXEC)) != -1) { \
    if ((_len = read (_fd, buf, sizeof (buf) - 1)) < 0) _len = 0; \
    close (_fd); \
  } \
  buf[_len] = '\0'; \
} G_STMT_END

#define read_tag64(buf, tag, v) G_STMT_START { \
  const char *_b = strstr (buf, tag " "); \
  if (_b) { \
    long long _tmp = 0; \
    if (sscanf (_b, tag " %lld", &_tmp) == 1) (v) = (int64_t)_tmp; \
  } \
} G_STMT_END

#define read_tag64_2(buf, tag, v1, v2) G_STMT_START { \
  const char *_b = strstr (buf, tag " "); \
  if (_b) { \
    long long _t1 = 0, _t2 = 0; \
    if (sscanf (_b, tag " %lld %lld", &_t1, &_t2) == 2) { \
      (v1) = (int64_t)_t1; (v2) = (int64_t)_t2; \
    } \
  } \
} G_STMT_END

void
proc_get_memstat (preload_memory_t *mem)
{
  static long pagesize = 0;
  char buf[8192] = {0};

  memset (mem, 0, sizeof (*mem));
  mem->mem_psi_some10 = -1.0;

  if (!pagesize)
    pagesize = sysconf (_SC_PAGESIZE);
  if (pagesize <= 0)
    pagesize = 4096;

  read_proc_file ("/proc/meminfo", buf);
  read_tag64 (buf, "MemTotal:", mem->total);
  read_tag64 (buf, "MemFree:", mem->free);
  read_tag64 (buf, "MemAvailable:", mem->available);
  read_tag64 (buf, "Buffers:", mem->buffers);
  read_tag64 (buf, "Cached:", mem->cached);
  read_tag64 (buf, "SReclaimable:", mem->sreclaimable);
  read_tag64 (buf, "Dirty:", mem->dirty);
  read_tag64 (buf, "Writeback:", mem->writeback);
  read_tag64 (buf, "SwapTotal:", mem->swap_total);
  read_tag64 (buf, "SwapFree:", mem->swap_free);
  read_tag64 (buf, "Active:", mem->active);
  read_tag64 (buf, "Inactive:", mem->inactive);
  read_tag64 (buf, "Active(anon):", mem->active_anon);
  read_tag64 (buf, "Inactive(anon):", mem->inactive_anon);
  read_tag64 (buf, "Active(file):", mem->active_file);
  read_tag64 (buf, "Inactive(file):", mem->inactive_file);

  read_proc_file ("/proc/vmstat", buf);
  read_tag64 (buf, "pgpgin", mem->pagein);
  read_tag64 (buf, "pgpgout", mem->pageout);

  if (!mem->pagein) {
    read_proc_file ("/proc/stat", buf);
    read_tag64_2 (buf, "page", mem->pagein, mem->pageout);
  }

  mem->pagein *= (int64_t)(pagesize / 1024);
  mem->pageout *= (int64_t)(pagesize / 1024);

  /* Optional Linux 4.20+ Memory Pressure Stall Information (PSI) */
  read_proc_file ("/proc/pressure/memory", buf);
  if (buf[0]) {
    const char *p = strstr (buf, "some ");
    if (p) {
      const char *avg = strstr (p, "avg10=");
      if (avg)
        mem->mem_psi_some10 = strtod (avg + 6, NULL);
    }
  }

  /* Fallback for MemAvailable (pre Linux 3.14) */
  if (!mem->available && mem->free) {
    mem->available = mem->free + (mem->cached * 80 / 100) + (mem->buffers * 75 / 100);
  }

  if (!mem->total)
    g_warning ("failed to read memory stat, is /proc mounted?");
}
