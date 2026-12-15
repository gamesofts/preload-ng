#ifndef SPY_H
#define SPY_H

#include <sys/types.h>
#include <glib.h>

void preload_spy_scan (gpointer data);
void preload_spy_update_model (gpointer data);
void preload_spy_on_exec_event (pid_t pid, const char *path, gpointer user_data);
void preload_spy_cleanup (void);

#endif
