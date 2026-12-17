/* test_adaptive.c - Unit tests for Adaptive Ensemble, PPM-C VOMM, Burst/Reuse, Knapsack & Budgeter
 *
 * Copyright (C) 2026  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <glib.h>

#include "state.h"
#include "state_io.h"
#include "conf.h"
#include "exe.h"
#include "map.h"
#include "vomm.h"
#include "adaptive.h"
#include "prophet.h"
#include "proc.h"

#define TEST_PASS 0
#define TEST_FAIL 1

#define ASSERT_TRUE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "  FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        return TEST_FAIL; \
    } \
} while(0)

#define ASSERT_FALSE(expr) ASSERT_TRUE(!(expr))

static void
init_test_env (void)
{
  preload_conf_load (NULL, FALSE);
  memset (state, 0, sizeof (*state));
  state->time = 10000;
  state->last_running_timestamp = 9900;
  state->exes = g_hash_table_new_full (g_str_hash, g_str_equal, NULL, (GDestroyNotify)preload_exe_free);
  state->bad_exes = g_hash_table_new_full (g_str_hash, g_str_equal, g_free, NULL);
  state->maps = g_hash_table_new ((GHashFunc)preload_map_hash, (GEqualFunc)preload_map_equal);
  state->maps_arr = g_ptr_array_new ();
  preload_metrics_init (&state->metrics);
  state->metrics.boot_session_start = 0; /* Outside boot phase by default */
  state->metrics.last_decay_time = state->time;
  vomm_init ();
}

static void
cleanup_test_env (void)
{
  vomm_cleanup ();
  if (state->running_exes) {
    g_slist_free (state->running_exes);
    state->running_exes = NULL;
  }
  if (state->exes) g_hash_table_destroy (state->exes);
  if (state->bad_exes) g_hash_table_destroy (state->bad_exes);
  if (state->maps) g_hash_table_destroy (state->maps);
  if (state->maps_arr) g_ptr_array_free (state->maps_arr, TRUE);
  memset (state, 0, sizeof (*state));
}

/* Order-2 Suffix-Tree Disambiguation: A->B->C vs D->B->E */
static int
test_vomm_order2_disambiguation (void)
{
  init_test_env ();

  preload_exe_t *a = preload_exe_new ("/usr/bin/a", FALSE, NULL);
  preload_exe_t *b = preload_exe_new ("/usr/bin/b", FALSE, NULL);
  preload_exe_t *c = preload_exe_new ("/usr/bin/c", FALSE, NULL);
  preload_exe_t *d = preload_exe_new ("/usr/bin/d", FALSE, NULL);
  preload_exe_t *e = preload_exe_new ("/usr/bin/e", FALSE, NULL);
  preload_state_register_exe (a, FALSE);
  preload_state_register_exe (b, FALSE);
  preload_state_register_exe (c, FALSE);
  preload_state_register_exe (d, FALSE);
  preload_state_register_exe (e, FALSE);

  for (int i = 0; i < 8; i++) {
    vomm_update (a); vomm_update (b); vomm_update (c);
    vomm_update (d); vomm_update (b); vomm_update (e);
  }

  /* Now observe A -> B: order-2 suffix tree MUST prefer C over E */
  vomm_update (a);
  vomm_update (b);
  c->lnprob = e->lnprob = 0.0;
  vomm_predict ();
  ASSERT_TRUE (c->expert_probs[PRELOAD_EXPERT_VOMM] > e->expert_probs[PRELOAD_EXPERT_VOMM] * 2.0);
  ASSERT_TRUE (c->lnprob < e->lnprob);

  /* Now observe D -> B: order-2 suffix tree MUST prefer E over C */
  vomm_update (d);
  vomm_update (b);
  c->lnprob = e->lnprob = 0.0;
  vomm_predict ();
  ASSERT_TRUE (e->expert_probs[PRELOAD_EXPERT_VOMM] > c->expert_probs[PRELOAD_EXPERT_VOMM] * 2.0);
  ASSERT_TRUE (e->lnprob < c->lnprob);

  cleanup_test_env ();
  return TEST_PASS;
}

/* Universal Session-Burst & Reuse-Interval expert tracks current task burst regardless of clock */
static int
test_session_burst_and_reuse_expert (void)
{
  init_test_env ();

  preload_exe_t *old_task = preload_exe_new ("/usr/bin/old_task", FALSE, NULL);
  preload_exe_t *cur_task = preload_exe_new ("/usr/bin/cur_task", FALSE, NULL);
  preload_state_register_exe (old_task, FALSE);
  preload_state_register_exe (cur_task, FALSE);

  /* Task A burst happened 12 hours ago (long ago relative to 2h burst half-life) */
  for (int i = 0; i < 6; i++) {
    adaptive_on_exe_launch (old_task, FALSE);
    state->time += 300;
  }

  state->time += 12LL * 3600LL;

  /* Task B burst is happening RIGHT NOW */
  for (int i = 0; i < 4; i++) {
    adaptive_on_exe_launch (cur_task, FALSE);
    state->time += 240;
  }

  adaptive_predict ();
  ASSERT_TRUE (cur_task->ema_reuse_interval > 100.0 && cur_task->ema_reuse_interval < 600.0);
  ASSERT_TRUE (cur_task->expert_probs[PRELOAD_EXPERT_BURST] >
               old_task->expert_probs[PRELOAD_EXPERT_BURST] * 3.0);

  cleanup_test_env ();
  return TEST_PASS;
}

/* Boot-phase blend prioritizes cold-boot core apps right after daemon start */
static int
test_boot_phase_expert (void)
{
  init_test_env ();

  preload_exe_t *browser = preload_exe_new ("/usr/bin/browser", FALSE, NULL);
  preload_exe_t *rare = preload_exe_new ("/usr/bin/rare", FALSE, NULL);
  preload_state_register_exe (browser, FALSE);
  preload_state_register_exe (rare, FALSE);

  for (int s = 0; s < 6; s++) {
    state->metrics.boot_session_start = state->time;
    state->time += 60;
    adaptive_on_exe_launch (browser, FALSE);
    state->time += 5000;
    adaptive_on_exe_launch (rare, FALSE);
    state->time += 20000; /* Let burst heat cool down between sessions */
  }

  /* Fresh boot session: browser should strongly outscore rare in burst/session expert */
  state->metrics.boot_session_start = state->time;
  state->time += 30;
  adaptive_predict ();
  ASSERT_TRUE (browser->expert_probs[PRELOAD_EXPERT_BURST] >
               rare->expert_probs[PRELOAD_EXPERT_BURST] * 2.0);

  cleanup_test_env ();
  return TEST_PASS;
}

/* Sparse Co-Occurrence working-set affinity */
static int
test_cooccur_expert (void)
{
  init_test_env ();

  preload_exe_t *ide = preload_exe_new ("/usr/bin/vscode", FALSE, NULL);
  preload_exe_t *term = preload_exe_new ("/usr/bin/terminal", FALSE, NULL);
  preload_exe_t *music = preload_exe_new ("/usr/bin/music", FALSE, NULL);
  preload_state_register_exe (ide, FALSE);
  preload_state_register_exe (term, FALSE);
  preload_state_register_exe (music, FALSE);

  ide->running_timestamp = state->last_running_timestamp;
  state->running_exes = g_slist_prepend (state->running_exes, ide);

  for (int i = 0; i < 6; i++) {
    adaptive_on_exe_launch (term, FALSE);
  }

  adaptive_predict ();
  ASSERT_TRUE (term->expert_probs[PRELOAD_EXPERT_COOCCUR] > 0.5);
  ASSERT_TRUE (music->expert_probs[PRELOAD_EXPERT_COOCCUR] == 0.0);

  cleanup_test_env ();
  return TEST_PASS;
}

/* Online Hedge meta-learner shifts weight to Session-Burst under irregular task-burst workloads */
static int
test_hedge_meta_learner_adapts (void)
{
  init_test_env ();

  /* Online Hedge Meta-Learner convergence test:
   * Under a structured workflow (A -> B -> C -> D -> E -> A ...), VOMM predicts
   * the next app with ~85% confidence while Habit spreads ~20% across all 5 and
   * CoOccur has no running partners. Hedge must shift weight strongly to VOMM. */
  preload_exe_t *apps[5];
  for (int i = 0; i < 5; i++) {
    char path[64];
    g_snprintf (path, sizeof (path), "/usr/bin/seq_app_%d", i);
    apps[i] = preload_exe_new (path, FALSE, NULL);
    preload_state_register_exe (apps[i], FALSE);
  }

  double init_vomm_w = state->metrics.expert_weights[PRELOAD_EXPERT_VOMM];

  for (int cycle = 0; cycle < 15; cycle++) {
    for (int i = 0; i < 5; i++) {
      adaptive_predict ();
      adaptive_on_exe_launch (apps[i], FALSE);
      state->time += 300;
    }
  }

  ASSERT_TRUE (state->metrics.expert_weights[PRELOAD_EXPERT_VOMM] > init_vomm_w + 0.20);
  ASSERT_TRUE (state->metrics.expert_weights[PRELOAD_EXPERT_VOMM] >
               state->metrics.expert_weights[PRELOAD_EXPERT_HABIT] * 2.0);
  ASSERT_TRUE (state->metrics.ema_launch_hit_rate > 0.85);

  cleanup_test_env ();
  return TEST_PASS;
}

/* Exponential aging allows new daily habits to overtake abandoned old apps */
static int
test_exponential_aging_habit_drift (void)
{
  init_test_env ();
  conf->model.halflifedays = 7;

  preload_exe_t *old_app = preload_exe_new ("/usr/bin/old_app", FALSE, NULL);
  preload_exe_t *new_app = preload_exe_new ("/usr/bin/new_app", FALSE, NULL);
  preload_state_register_exe (old_app, FALSE);
  preload_state_register_exe (new_app, FALSE);

  for (int i = 0; i < 30; i++) {
    adaptive_on_exe_launch (old_app, FALSE);
    state->time += 300;
  }

  state->time += 28LL * 86400LL;
  adaptive_maybe_decay ();

  for (int i = 0; i < 8; i++) {
    adaptive_on_exe_launch (new_app, FALSE);
    state->time += 300;
  }

  adaptive_predict ();
  ASSERT_TRUE (new_app->predicted_prob > old_app->predicted_prob);

  cleanup_test_env ();
  return TEST_PASS;
}

/* Bayesian false-positive suppression down-weights chronic false alarms */
static int
test_bayesian_false_positive_suppression (void)
{
  init_test_env ();

  preload_exe_t *good = preload_exe_new ("/usr/bin/reliable", FALSE, NULL);
  preload_exe_t *noisy = preload_exe_new ("/usr/bin/noisy", FALSE, NULL);
  preload_state_register_exe (good, FALSE);
  preload_state_register_exe (noisy, FALSE);

  good->launch_score = 10.0;
  noisy->launch_score = 10.0;
  good->prefetch_hits = 10.0;
  good->prefetch_misses = 0.0;
  noisy->prefetch_hits = 0.0;
  noisy->prefetch_misses = 12.0;

  adaptive_predict ();
  ASSERT_TRUE (good->predicted_prob > noisy->predicted_prob * 2.0);

  cleanup_test_env ();
  return TEST_PASS;
}

/* Spare-RAM budgeter respects safety brakes & value-density knapsack */
static int
test_spare_ram_budget_and_knapsack (void)
{
  init_test_env ();

  preload_memory_t mem;
  memset (&mem, 0, sizeof (mem));
  mem.total = 8LL * 1024LL * 1024LL;     /* 8 GB total */
  mem.available = 6LL * 1024LL * 1024LL; /* 6 GB spare RAM */
  mem.mem_psi_some10 = 0.0;

  int64_t budget_kb = preload_prophet_compute_mem_budget_kb (&mem);
  ASSERT_TRUE (budget_kb > 3LL * 1024LL * 1024LL);
  ASSERT_TRUE (budget_kb <= 6LL * 1024LL * 1024LL);

  /* High memory PSI must pause prefetch immediately */
  mem.mem_psi_some10 = 15.0;
  ASSERT_TRUE (preload_prophet_compute_mem_budget_kb (&mem) == 0);

  /* MemAvailable below memreserve (256 MB) must pause prefetch */
  mem.mem_psi_some10 = 0.0;
  mem.available = 200LL * 1024LL;
  ASSERT_TRUE (preload_prophet_compute_mem_budget_kb (&mem) == 0);

  /* Value-density knapsack: at equal probability, 256KB shared lib beats 100MB blob */
  double score_lib  = preload_prophet_map_value_density (0.50, 256UL * 1024UL);
  double score_blob = preload_prophet_map_value_density (0.50, 100UL * 1024UL * 1024UL);
  ASSERT_TRUE (score_lib > score_blob);

  cleanup_test_env ();
  return TEST_PASS;
}

/* State v2 persistence roundtrip + legacy 0.6.x migration */
static int
test_state_v2_roundtrip_and_legacy_compat (void)
{
  init_test_env ();

  char tmpfile[] = "/tmp/preload_v2_test_XXXXXX";
  int fd = mkstemp (tmpfile);
  ASSERT_TRUE (fd >= 0);
  close (fd);

  preload_exe_t *a = preload_exe_new ("/usr/bin/alpha", FALSE, NULL);
  preload_exe_t *b = preload_exe_new ("/usr/bin/beta", FALSE, NULL);
  preload_state_register_exe (a, FALSE);
  preload_state_register_exe (b, FALSE);

  a->running_timestamp = state->last_running_timestamp;
  state->running_exes = g_slist_prepend (state->running_exes, a);
  adaptive_on_exe_launch (b, FALSE);
  state->time += 400;
  adaptive_on_exe_launch (b, FALSE);
  a->prefetch_hits = 5.0;
  b->prefetch_misses = 2.0;
  state->metrics.expert_weights[PRELOAD_EXPERT_VOMM] = 0.42;
  state->metrics.total_launches = 77;
  state->metrics.predicted_hits = 61;
  state->metrics.ema_launch_hit_rate = 0.81;

  char *err = preload_state_write_file (tmpfile);
  ASSERT_TRUE (err == NULL);

  cleanup_test_env ();
  init_test_env ();

  err = preload_state_read_file (tmpfile);
  ASSERT_TRUE (err == NULL);

  preload_exe_t *ra = g_hash_table_lookup (state->exes, "/usr/bin/alpha");
  preload_exe_t *rb = g_hash_table_lookup (state->exes, "/usr/bin/beta");
  ASSERT_TRUE (ra != NULL && rb != NULL);
  ASSERT_TRUE (fabs (ra->prefetch_hits - 5.0) < 1e-4);
  ASSERT_TRUE (fabs (rb->prefetch_misses - 2.0) < 1e-4);
  ASSERT_TRUE (rb->launch_count == 2);
  ASSERT_TRUE (rb->burst_score > 1.5);
  ASSERT_TRUE (fabs (rb->ema_reuse_interval - 400.0) < 1.0);
  ASSERT_TRUE (ra->cooccurs != NULL && ra->cooccurs->len == 1);
  ASSERT_TRUE (state->metrics.total_launches == 77);
  ASSERT_TRUE (state->metrics.predicted_hits == 61);
  ASSERT_TRUE (fabs (state->metrics.expert_weights[PRELOAD_EXPERT_VOMM] - 0.42) < 1e-4);

  /* Legacy 0.6.4 state file loads cleanly without error */
  FILE *fp = fopen (tmpfile, "w");
  ASSERT_TRUE (fp != NULL);
  fprintf (fp, "PRELOAD\t0.6.4\t1234\n");
  fprintf (fp, "EXE\t1\t100\t500\t-1\tfile:///usr/bin/legacy_app\n");
  fprintf (fp, "VOMMNODE\t1\t1\t7\t0\n");
  fclose (fp);

  cleanup_test_env ();
  init_test_env ();

  err = preload_state_read_file (tmpfile);
  ASSERT_TRUE (err == NULL);
  ASSERT_TRUE (state->time == 1234);
  ASSERT_TRUE (g_hash_table_lookup (state->exes, "/usr/bin/legacy_app") != NULL);
  ASSERT_TRUE (vomm_has_model ());

  unlink (tmpfile);
  cleanup_test_env ();
  return TEST_PASS;
}

/* Verify daily reboot continuity: long-term learning accumulates across reboots,
 * overnight downtime cools short-term burst heat, and morning boot prioritizes boot_score */
static int
test_daily_reboot_continuity (void)
{
  init_test_env ();

  char tmpfile[] = "/tmp/preload_reboot_test_XXXXXX";
  int fd = mkstemp (tmpfile);
  ASSERT_TRUE (fd >= 0);
  close (fd);

  preload_exe_t *boot_app  = preload_exe_new ("/usr/bin/boot_core", FALSE, NULL);
  preload_exe_t *night_app = preload_exe_new ("/usr/bin/night_game", FALSE, NULL);
  preload_state_register_exe (boot_app, FALSE);
  preload_state_register_exe (night_app, FALSE);

  /* Simulate 4 daily sessions: each day boot_app runs right after boot, night_app runs before shutdown */
  for (int day = 0; day < 4; day++) {
    state->metrics.boot_session_start = state->time;
    state->time += 60;
    adaptive_on_exe_launch (boot_app, FALSE);

    state->time += 7200;
    adaptive_on_exe_launch (night_app, FALSE);
    state->time += 120;
    adaptive_on_exe_launch (night_app, FALSE);

    /* Simulate shutdown save 12 hours before next boot */
    state->metrics.last_save_wall_time = (int64_t)time (NULL) - (12LL * 3600LL);
    char *err = preload_state_write_file (tmpfile);
    ASSERT_TRUE (err == NULL);

    /* Full memory wipe (reboot) and reload from statefile */
    cleanup_test_env ();
    init_test_env ();
    err = preload_state_read_file (tmpfile);
    ASSERT_TRUE (err == NULL);

    int64_t now_wall = (int64_t)time (NULL);
    ASSERT_TRUE (state->metrics.last_save_wall_time > 0);
    adaptive_on_session_start (now_wall - state->metrics.last_save_wall_time);
    state->metrics.boot_session_start = state->time;

    boot_app  = g_hash_table_lookup (state->exes, "/usr/bin/boot_core");
    night_app = g_hash_table_lookup (state->exes, "/usr/bin/night_game");
    ASSERT_TRUE (boot_app != NULL && night_app != NULL);
  }

  /* After 4 daily reboots:
   * 1. Long-term launch counts and boot_score accumulated across all reboots */
  ASSERT_TRUE (boot_app->launch_count == 4);
  ASSERT_TRUE (boot_app->boot_score >= 3.5);
  ASSERT_TRUE (state->metrics.total_launches == 12);

  /* 2. Overnight 12h shutdown cooled last night's night_app burst heat (< 0.1) */
  ASSERT_TRUE (night_app->burst_score < 0.1);

  /* 3. Right after morning reboot, boot_app must outscore last night's night_app in Burst/Session expert */
  state->time += 30;
  adaptive_predict ();
  ASSERT_TRUE (boot_app->expert_probs[PRELOAD_EXPERT_BURST] >
               night_app->expert_probs[PRELOAD_EXPERT_BURST] * 2.0);

  /* 4. First launch of night_app in a new session must NOT corrupt its 120s within-session reuse interval */
  double prev_tau = night_app->ema_reuse_interval;
  ASSERT_TRUE (prev_tau > 60.0 && prev_tau < 300.0);
  adaptive_on_exe_launch (night_app, FALSE);
  ASSERT_TRUE (fabs (night_app->ema_reuse_interval - prev_tau) < 1e-6);

  unlink (tmpfile);
  cleanup_test_env ();
  return TEST_PASS;
}

/* Verify CoOccur stays a calibrated sub-probability distribution (sum <= 1.0)
 * even with 80 always-on background daemons running, so it cannot cheat Hedge. */
static int
test_cooccur_calibrated_with_many_daemons (void)
{
  init_test_env ();

  preload_exe_t *daemons[80];
  preload_exe_t *apps[10];

  for (int i = 0; i < 80; i++) {
    char p[64];
    g_snprintf (p, sizeof (p), "/usr/bin/bg_daemon_%02d", i);
    daemons[i] = preload_exe_new (p, FALSE, NULL);
    preload_state_register_exe (daemons[i], FALSE);
    daemons[i]->running_timestamp = state->last_running_timestamp;
    state->running_exes = g_slist_prepend (state->running_exes, daemons[i]);
  }

  for (int i = 0; i < 10; i++) {
    char p[64];
    g_snprintf (p, sizeof (p), "/usr/bin/desktop_app_%02d", i);
    apps[i] = preload_exe_new (p, FALSE, NULL);
    preload_state_register_exe (apps[i], FALSE);
  }

  /* Launch the 10 desktop apps in round-robin alongside all 80 background daemons */
  for (int r = 0; r < 6; r++) {
    for (int i = 0; i < 10; i++) {
      adaptive_predict ();
      adaptive_on_exe_launch (apps[i], FALSE);
      state->time += 60;
    }
  }

  adaptive_predict ();
  double sum_cooccur = 0.0;
  for (int i = 0; i < 10; i++) {
    ASSERT_TRUE (apps[i]->expert_probs[PRELOAD_EXPERT_COOCCUR] < 0.25);
    sum_cooccur += apps[i]->expert_probs[PRELOAD_EXPERT_COOCCUR];
  }
  ASSERT_TRUE (sum_cooccur <= 1.0 + 1e-6);
  /* CoOccur must not crush VOMM on a deterministic round-robin sequence */
  ASSERT_TRUE (state->metrics.expert_weights[PRELOAD_EXPERT_VOMM] >
               state->metrics.expert_weights[PRELOAD_EXPERT_COOCCUR]);

  cleanup_test_env ();
  return TEST_PASS;
}

/* Verify universal base-library admission filter and volatile/privacy asset exclusions */
static int
test_proc_base_and_asset_filters (void)
{
  /* Base C-runtime/locale/crypto libs excluded from exe admission sizing */
  ASSERT_TRUE (proc_is_universal_base_map ("/usr/lib/x86_64-linux-gnu/libc-2.31.so"));
  ASSERT_TRUE (proc_is_universal_base_map ("/usr/lib/locale/locale-archive"));
  ASSERT_TRUE (proc_is_universal_base_map ("/lib/x86_64-linux-gnu/ld-2.31.so"));
  ASSERT_TRUE (proc_is_universal_base_map ("/usr/lib/x86_64-linux-gnu/libcrypto.so.1.1.1k"));
  ASSERT_TRUE (proc_is_universal_base_map ("/usr/lib/x86_64-linux-gnu/libssl.so.1.1"));
  ASSERT_FALSE (proc_is_universal_base_map ("/opt/google/chrome/chrome"));
  ASSERT_FALSE (proc_is_universal_base_map ("/usr/lib/x86_64-linux-gnu/libQt5Core.so.5.12.8"));

  /* Volatile DB shm/wal, logs, gvfs-metadata, and personal home docs excluded */
  ASSERT_TRUE (proc_is_excluded_asset ("/home/u/app/ahbox.db-shm"));
  ASSERT_TRUE (proc_is_excluded_asset ("/home/u/app/im.sqlite-shm"));
  ASSERT_TRUE (proc_is_excluded_asset ("/home/u/.local/share/Kingsoft/log/test.klog"));
  ASSERT_TRUE (proc_is_excluded_asset ("/home/u/.local/share/gvfs-metadata/root-123.log"));
  ASSERT_TRUE (proc_is_excluded_asset ("/home/u/\xe4\xb8\x8b\xe8\xbd\xbd/report.pdf"));
  ASSERT_TRUE (proc_is_excluded_asset ("/home/u/Downloads/notes.docx"));

  /* Legitimate user app libs, fonts, and caches remain allowed */
  ASSERT_FALSE (proc_is_excluded_asset ("/home/u/.local/lib/ibus-rime/librime.so.1.17.0"));
  ASSERT_FALSE (proc_is_excluded_asset ("/home/u/.cache/fontconfig/abc-le64.cache-11"));
  ASSERT_FALSE (proc_is_excluded_asset ("/usr/share/fonts/truetype/noto/NotoSans.ttf"));

  /* Injected LD_PRELOAD and /opt/ libs inside system /usr/bin tools must be ignored for admission */
  char *preload_list[] = { "libcef.so", NULL };
  ASSERT_TRUE (proc_is_injected_map_for_exe (
      "/usr/bin/head",
      "/opt/apps/com.example.cefapp/plugins/libcef.so",
      preload_list));
  ASSERT_TRUE (proc_is_injected_map_for_exe (
      "/usr/bin/dpkg",
      "/opt/example-vendor/libhook.so",
      NULL));
  ASSERT_FALSE (proc_is_injected_map_for_exe (
      "/opt/apps/com.example.cefapp/cefapp",
      "/opt/apps/com.example.cefapp/plugins/libcef.so",
      NULL));
  ASSERT_FALSE (proc_is_injected_map_for_exe (
      "/usr/bin/mate-terminal",
      "/usr/lib/x86_64-linux-gnu/libgtk-3.so.0",
      NULL));

  /* System binaries launched under inherited LD_PRELOAD defer admission entirely */
  ASSERT_TRUE (proc_should_skip_tainted_admission ("/usr/bin/tr", preload_list));
  ASSERT_FALSE (proc_should_skip_tainted_admission ("/opt/apps/com.example.cefapp/cefapp", preload_list));
  ASSERT_FALSE (proc_should_skip_tainted_admission ("/usr/bin/mate-terminal", NULL));
  return TEST_PASS;
}

/* Verify duplicate EXEMAP entries in persisted state files are deduplicated cleanly on load */
static int
test_state_exemap_dedup_on_load (void)
{
  init_test_env ();

  char tmpfile[] = "/tmp/preload_dedup_test_XXXXXX";
  int fd = mkstemp (tmpfile);
  ASSERT_TRUE (fd >= 0);
  close (fd);

  FILE *fp = fopen (tmpfile, "w");
  ASSERT_TRUE (fp != NULL);
  fprintf (fp, "PRELOAD\t2.0.0\t500\n");
  fprintf (fp, "MAP\t1\t10\t0\t1048576\t-1\tfile:///usr/share/fonts/test.ttc\n");
  fprintf (fp, "EXE\t1\t10\t100\t-1\tfile:///opt/kingsoft/wps-office/office6/et\n");
  fprintf (fp, "EXEMAP\t1\t1\t0.4\n");
  fprintf (fp, "EXEMAP\t1\t1\t0.95\n");
  fprintf (fp, "EXEMAP\t1\t1\t0.6\n");
  fclose (fp);

  char *err = preload_state_read_file (tmpfile);
  ASSERT_TRUE (err == NULL);

  preload_exe_t *et = g_hash_table_lookup (state->exes, "/opt/kingsoft/wps-office/office6/et");
  ASSERT_TRUE (et != NULL);
  ASSERT_TRUE (et->exemaps->len == 1);
  ASSERT_TRUE (et->size == 1048576);
  preload_exemap_t *em = g_ptr_array_index (et->exemaps, 0);
  ASSERT_TRUE (fabs (em->prob - 0.95) < 1e-6);

  unlink (tmpfile);
  cleanup_test_env ();
  return TEST_PASS;
}

/* Verify initial startup discovery does not pollute OOS launch hit-rate or VOMM order,
 * and repeated consecutive launches of a single tool do not erase workflow suffix context. */
static int
test_discovery_and_vomm_self_repeat_guard (void)
{
  init_test_env ();

  preload_exe_t *a = preload_exe_new ("/usr/bin/app_a", FALSE, NULL);
  preload_exe_t *b = preload_exe_new ("/usr/bin/app_b", FALSE, NULL);
  preload_exe_t *c = preload_exe_new ("/usr/bin/app_c", FALSE, NULL);
  preload_state_register_exe (a, FALSE);
  preload_state_register_exe (b, FALSE);
  preload_state_register_exe (c, FALSE);

  /* Initial bulk discovery must NOT count as OOS misses */
  adaptive_on_exe_discovered (a, TRUE);
  adaptive_on_exe_discovered (b, TRUE);
  adaptive_on_exe_discovered (c, TRUE);
  ASSERT_TRUE (state->metrics.total_launches == 0);
  ASSERT_TRUE (state->metrics.predicted_hits == 0);
  ASSERT_TRUE (a->launch_count == 1 && b->launch_count == 1 && c->launch_count == 1);

  /* Learn A -> B -> C workflow, then repeat B five times in a row before predicting */
  for (int i = 0; i < 6; i++) {
    vomm_update (a);
    vomm_update (b);
    vomm_update (c);
  }
  vomm_update (a);
  vomm_update (b);
  vomm_update (b);
  vomm_update (b);
  vomm_update (b);

  /* Because consecutive self-repeats collapse, context is still [A, B] -> must still predict C! */
  a->lnprob = b->lnprob = c->lnprob = 0.0;
  vomm_predict ();
  ASSERT_TRUE (c->expert_probs[PRELOAD_EXPERT_VOMM] > a->expert_probs[PRELOAD_EXPERT_VOMM] * 2.0);

  cleanup_test_env ();
  return TEST_PASS;
}

int
test_adaptive_run (void)
{
  int failed = 0;

  struct { const char *name; int (*fn)(void); } tests[] = {
    { "test_vomm_order2_disambiguation",          test_vomm_order2_disambiguation },
    { "test_session_burst_and_reuse_expert",      test_session_burst_and_reuse_expert },
    { "test_boot_phase_expert",                   test_boot_phase_expert },
    { "test_cooccur_expert",                      test_cooccur_expert },
    { "test_cooccur_calibrated_with_many_daemons",test_cooccur_calibrated_with_many_daemons },
    { "test_proc_base_and_asset_filters",         test_proc_base_and_asset_filters },
    { "test_state_exemap_dedup_on_load",          test_state_exemap_dedup_on_load },
    { "test_discovery_and_vomm_self_repeat_guard",test_discovery_and_vomm_self_repeat_guard },
    { "test_hedge_meta_learner_adapts",           test_hedge_meta_learner_adapts },
    { "test_exponential_aging_habit_drift",       test_exponential_aging_habit_drift },
    { "test_bayesian_false_positive_suppression", test_bayesian_false_positive_suppression },
    { "test_spare_ram_budget_and_knapsack",       test_spare_ram_budget_and_knapsack },
    { "test_state_v2_roundtrip_and_legacy_compat",test_state_v2_roundtrip_and_legacy_compat },
    { "test_daily_reboot_continuity",             test_daily_reboot_continuity },
    { NULL, NULL }
  };

  for (int i = 0; tests[i].name != NULL; i++) {
    fprintf (stderr, "  Running %s... ", tests[i].name);
    if (tests[i].fn () == TEST_PASS) {
      fprintf (stderr, "PASS\n");
    } else {
      failed++;
    }
  }

  return failed;
}
