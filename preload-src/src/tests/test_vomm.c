/* test_vomm.c - Unit tests for VOMM algorithm
 *
 * Copyright (C) 2024  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>

#include "state.h"
#include "exe.h"
#include "vomm.h"

/* Test macros */
#define TEST_PASS 0
#define TEST_FAIL 1

#define ASSERT_TRUE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "  FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        return TEST_FAIL; \
    } \
} while(0)

#define ASSERT_FALSE(expr) ASSERT_TRUE(!(expr))

#define ASSERT_NOT_NULL(ptr) do { \
    if ((ptr) == NULL) { \
        fprintf(stderr, "  FAIL: %s:%d: %s is NULL\n", __FILE__, __LINE__, #ptr); \
        return TEST_FAIL; \
    } \
} while(0)


/* Initialize minimal state for tests */
static void test_init_state(void)
{
    memset(state, 0, sizeof(*state));
    state->time = 100;
    state->last_running_timestamp = 90;
    state->exes = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, NULL);
    state->bad_exes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    state->maps = g_hash_table_new(NULL, NULL);
    state->maps_arr = g_ptr_array_new();
}

static void test_cleanup_state(void)
{
    if (state->exes) g_hash_table_destroy(state->exes);
    if (state->bad_exes) g_hash_table_destroy(state->bad_exes);
    if (state->maps) g_hash_table_destroy(state->maps);
    if (state->maps_arr) g_ptr_array_free(state->maps_arr, TRUE);
    memset(state, 0, sizeof(*state));
}


static int test_vomm_init_cleanup(void)
{
    test_init_state();

    /* Initialize VOMM */
    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    /* Cleanup should not crash */
    vomm_cleanup();

    /* Should be safe to call cleanup again */
    vomm_cleanup();

    test_cleanup_state();
    return TEST_PASS;
}


static int test_vomm_update_single(void)
{
    test_init_state();

    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    /* Create an executable */
    preload_exe_t *exe = preload_exe_new("/usr/bin/firefox", FALSE, NULL);
    ASSERT_NOT_NULL(exe);
    preload_state_register_exe(exe, FALSE);

    /* Update VOMM with the exe - should not crash */
    vomm_update(exe);
    ASSERT_TRUE(vomm_has_model());
    
    /* Update again - should handle duplicates */
    vomm_update(exe);

    vomm_cleanup();
    preload_exe_free(exe);
    test_cleanup_state();

    return TEST_PASS;
}


static int test_vomm_has_model_accepts_unigram(void)
{
    test_init_state();

    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    preload_exe_t *exe1 = preload_exe_new("/usr/bin/one", FALSE, NULL);
    preload_exe_t *exe2 = preload_exe_new("/usr/bin/two", FALSE, NULL);
    preload_state_register_exe(exe1, FALSE);
    preload_state_register_exe(exe2, FALSE);

    vomm_update(exe1);
    ASSERT_TRUE(vomm_has_model());

    vomm_update(exe2);
    ASSERT_TRUE(vomm_has_model());

    vomm_cleanup();
    preload_exe_free(exe1);
    preload_exe_free(exe2);
    test_cleanup_state();

    return TEST_PASS;
}


static int test_vomm_single_app_frequency_prediction(void)
{
    test_init_state();

    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    preload_exe_t *frequent = preload_exe_new("/usr/bin/frequent", FALSE, NULL);
    preload_exe_t *unused = preload_exe_new("/usr/bin/unused", FALSE, NULL);
    preload_state_register_exe(frequent, FALSE);
    preload_state_register_exe(unused, FALSE);

    vomm_update(frequent);
    vomm_predict();

    ASSERT_TRUE(frequent->lnprob < 0.0);
    ASSERT_TRUE(unused->lnprob == 0.0);

    vomm_cleanup();
    preload_exe_free(frequent);
    preload_exe_free(unused);
    test_cleanup_state();

    return TEST_PASS;
}


static int test_vomm_update_sequence(void)
{
    test_init_state();

    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    /* Create multiple executables */
    preload_exe_t *exe1 = preload_exe_new("/usr/bin/firefox", FALSE, NULL);
    preload_exe_t *exe2 = preload_exe_new("/usr/bin/vim", FALSE, NULL);
    preload_exe_t *exe3 = preload_exe_new("/usr/bin/bash", FALSE, NULL);

    preload_state_register_exe(exe1, FALSE);
    preload_state_register_exe(exe2, FALSE);
    preload_state_register_exe(exe3, FALSE);

    /* Simulate sequence: firefox -> vim -> bash -> firefox */
    vomm_update(exe1);
    vomm_update(exe2);
    vomm_update(exe3);
    vomm_update(exe1);  /* Back to firefox */

    /* Predict should not crash */
    vomm_predict();

    vomm_cleanup();
    preload_exe_free(exe1);
    preload_exe_free(exe2);
    preload_exe_free(exe3);
    test_cleanup_state();

    return TEST_PASS;
}


static int test_vomm_predict_empty(void)
{
    test_init_state();

    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    /* Predict with no history - should not crash */
    vomm_predict();

    vomm_cleanup();
    test_cleanup_state();

    return TEST_PASS;
}


static int test_vomm_null_safety(void)
{
    test_init_state();

    /* vomm_update with NULL should not crash */
    vomm_update(NULL);

    /* vomm_predict without init should not crash */
    vomm_predict();

    test_cleanup_state();
    return TEST_PASS;
}


static int test_vomm_deep_sequence(void)
{
    test_init_state();

    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    /* Create several executables */
    preload_exe_t *exes[8];
    for (int i = 0; i < 8; i++) {
        char path[64];
        g_snprintf(path, sizeof(path), "/usr/bin/app%d", i);
        exes[i] = preload_exe_new(path, FALSE, NULL);
        preload_state_register_exe(exes[i], FALSE);
    }

    /* Simulate a long sequence to exercise depth limit */
    for (int i = 0; i < 20; i++) {
        vomm_update(exes[i % 8]);
    }

    /* Predict should still work */
    vomm_predict();

    vomm_cleanup();
    for (int i = 0; i < 8; i++) {
        preload_exe_free(exes[i]);
    }
    test_cleanup_state();

    return TEST_PASS;
}


static int test_vomm_repeated_exe(void)
{
    test_init_state();

    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    preload_exe_t *exe = preload_exe_new("/usr/bin/repeated", FALSE, NULL);
    preload_state_register_exe(exe, FALSE);

    /* Update with same exe many times */
    for (int i = 0; i < 10; i++) {
        vomm_update(exe);
    }

    vomm_predict();

    vomm_cleanup();
    preload_exe_free(exe);
    test_cleanup_state();

    return TEST_PASS;
}


static int test_vomm_probability_prefers_higher_confidence(void)
{
    test_init_state();

    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    preload_exe_t *exe_a = preload_exe_new("/usr/bin/a", FALSE, NULL);
    preload_exe_t *exe_b = preload_exe_new("/usr/bin/b", FALSE, NULL);
    preload_exe_t *exe_c = preload_exe_new("/usr/bin/c", FALSE, NULL);

    preload_state_register_exe(exe_a, FALSE);
    preload_state_register_exe(exe_b, FALSE);
    preload_state_register_exe(exe_c, FALSE);

    /* A -> B is observed twice, A -> C once. B should receive a stronger bid. */
    vomm_update(exe_a);
    vomm_update(exe_b);
    vomm_update(exe_a);
    vomm_update(exe_c);
    vomm_update(exe_a);
    vomm_update(exe_b);

    vomm_predict();

    ASSERT_TRUE(exe_b->lnprob < exe_c->lnprob);

    vomm_cleanup();
    preload_exe_free(exe_a);
    preload_exe_free(exe_b);
    preload_exe_free(exe_c);
    test_cleanup_state();

    return TEST_PASS;
}


static int test_vomm_forget_exe(void)
{
    test_init_state();

    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    preload_exe_t *exe_a = preload_exe_new("/usr/bin/a", FALSE, NULL);
    preload_exe_t *exe_b = preload_exe_new("/usr/bin/b", FALSE, NULL);

    preload_state_register_exe(exe_a, FALSE);
    preload_state_register_exe(exe_b, FALSE);

    vomm_update(exe_a);
    vomm_update(exe_b);
    ASSERT_TRUE(vomm_has_model());

    vomm_forget_exe(exe_b);
    vomm_predict();

    ASSERT_TRUE(exe_b->lnprob == 0.0);

    vomm_cleanup();
    preload_exe_free(exe_a);
    preload_exe_free(exe_b);
    test_cleanup_state();

    return TEST_PASS;
}


static int test_vomm_double_cleanup(void)
{
    test_init_state();

    gboolean ok = vomm_init();
    ASSERT_TRUE(ok);

    vomm_cleanup();
    vomm_cleanup();  /* Should be safe to call twice */

    test_cleanup_state();
    return TEST_PASS;
}


int test_vomm_run(void)
{
    int failed = 0;

    fprintf(stderr, "  Running test_vomm_init_cleanup... ");
    if (test_vomm_init_cleanup() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    fprintf(stderr, "  Running test_vomm_update_single... ");
    if (test_vomm_update_single() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    fprintf(stderr, "  Running test_vomm_has_model_accepts_unigram... ");
    if (test_vomm_has_model_accepts_unigram() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    fprintf(stderr, "  Running test_vomm_single_app_frequency_prediction... ");
    if (test_vomm_single_app_frequency_prediction() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }
    
    fprintf(stderr, "  Running test_vomm_update_sequence... ");
    if (test_vomm_update_sequence() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    fprintf(stderr, "  Running test_vomm_predict_empty... ");
    if (test_vomm_predict_empty() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    fprintf(stderr, "  Running test_vomm_null_safety... ");
    if (test_vomm_null_safety() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    fprintf(stderr, "  Running test_vomm_deep_sequence... ");
    if (test_vomm_deep_sequence() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    fprintf(stderr, "  Running test_vomm_repeated_exe... ");
    if (test_vomm_repeated_exe() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    fprintf(stderr, "  Running test_vomm_probability_prefers_higher_confidence... ");
    if (test_vomm_probability_prefers_higher_confidence() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    fprintf(stderr, "  Running test_vomm_forget_exe... ");
    if (test_vomm_forget_exe() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    fprintf(stderr, "  Running test_vomm_double_cleanup... ");
    if (test_vomm_double_cleanup() == TEST_PASS) {
        fprintf(stderr, "PASS\n");
    } else {
        failed++;
    }

    return failed;
}
