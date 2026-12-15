/* test_main.c - Unit test runner for preload-ng
 *
 * Copyright (C) 2024  Preload-NG Contributors
 *
 * This file is part of preload.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>

/* Test result macros */
#define TEST_PASS 0
#define TEST_FAIL 1

#define ASSERT_TRUE(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "  FAIL: %s:%d: %s\n", __FILE__, __LINE__, #expr); \
        return TEST_FAIL; \
    } \
} while(0)

#define ASSERT_FALSE(expr) ASSERT_TRUE(!(expr))

#define ASSERT_EQ(a, b) do { \
    if ((a) != (b)) { \
        fprintf(stderr, "  FAIL: %s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b); \
        return TEST_FAIL; \
    } \
} while(0)

#define ASSERT_STR_EQ(a, b) do { \
    const char *_val_a = (const char *)(a); \
    const char *_val_b = (const char *)(b); \
    if (_val_a == NULL && _val_b == NULL) { \
        /* equal */ \
    } else if (_val_a == NULL) { \
        fprintf(stderr, "  FAIL: %s:%d: %s is NULL\n", __FILE__, __LINE__, #a); \
        return TEST_FAIL; \
    } else if (_val_b == NULL) { \
        fprintf(stderr, "  FAIL: %s:%d: %s is NULL\n", __FILE__, __LINE__, #b); \
        return TEST_FAIL; \
    } else if (strcmp(_val_a, _val_b) != 0) { \
        fprintf(stderr, "  FAIL: %s:%d: \"%s\" != \"%s\"\n", __FILE__, __LINE__, _val_a, _val_b); \
        return TEST_FAIL; \
    } \
} while(0)

#define ASSERT_NOT_NULL(ptr) do { \
    if ((ptr) == NULL) { \
        fprintf(stderr, "  FAIL: %s:%d: %s is NULL\n", __FILE__, __LINE__, #ptr); \
        return TEST_FAIL; \
    } \
} while(0)

#define RUN_TEST(test_func) do { \
    fprintf(stderr, "  Running %s... ", #test_func); \
    if (test_func() == TEST_PASS) { \
        fprintf(stderr, "PASS\n"); \
        passed++; \
    } else { \
        failed++; \
    } \
    total++; \
} while(0)


/* Forward declarations of test suites */
extern int test_markov_run(void);
extern int test_vomm_run(void);
extern int test_state_io_run(void);
extern int test_exe_run(void);
extern int test_map_run(void);
extern int test_model_utils_run(void);
extern int test_time_utils_run(void);
extern int test_adaptive_run(void);
extern int test_readahead_run(void);
extern int test_simulation_run(void);


int main(int argc, char **argv)
{

    int failed = 0;
    
    (void)argc;
    (void)argv;
    
    fprintf(stderr, "\n=== preload-ng 2.0 Unit & Simulation Tests ===\n\n");
    
    /* Run test suites */
    fprintf(stderr, "[Exe Tests]\n");
    failed += test_exe_run();
    
    fprintf(stderr, "\n[Map Tests]\n");
    failed += test_map_run();
    
    fprintf(stderr, "\n[Markov Tests]\n");
    failed += test_markov_run();
    
    fprintf(stderr, "\n[VOMM Tests]\n");
    failed += test_vomm_run();
    
    fprintf(stderr, "\n[State I/O Tests]\n");
    failed += test_state_io_run();
    
    fprintf(stderr, "\n[Model Utils Tests]\n");
    failed += test_model_utils_run();
    
    fprintf(stderr, "\n[Time Utils Tests]\n");
    failed += test_time_utils_run();

    fprintf(stderr, "\n[Adaptive Ensemble & Spare-RAM Tests]\n");
    failed += test_adaptive_run();

    fprintf(stderr, "\n[Readahead, Mincore & Disk Tests]\n");
    failed += test_readahead_run();

    fprintf(stderr, "\n[30-Day Long-Term Hit-Rate Simulation]\n");
    failed += test_simulation_run();
    
    fprintf(stderr, "\n=== Test Summary ===\n");
    fprintf(stderr, "Failed: %d\n", failed);
    
    return failed > 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}
