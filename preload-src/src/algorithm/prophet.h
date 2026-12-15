#ifndef PROPHET_H
#define PROPHET_H

#include <stdint.h>
#include <glib.h>
#include "proc.h"

/* Compute safe spare-RAM cache budget in kilobytes from memory stats & config. */
int64_t preload_prophet_compute_mem_budget_kb (const preload_memory_t *memstat);

/* Compute HDD value-density score for a single map given its probability & length. */
double preload_prophet_map_value_density (double prob, size_t length);

/* Run full prediction, knapsack selection, and HDD-safe readahead cycle. */
void preload_prophet_predict (gpointer data);

/* Perform knapsack cutoff & readahead on sorted maps array. */
void preload_prophet_readahead (GPtrArray *maps_arr);

#endif
