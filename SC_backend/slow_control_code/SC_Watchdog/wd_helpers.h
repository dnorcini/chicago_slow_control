/* Helper functions for SC_Watchdog: messages, database access, and finding,
 * stopping and starting instrument processes.
 * The decisions themselves (what to do with each instrument) are in SC_Watchdog.c.
 * 2026-11 (LBC). */

#ifndef _WD_HELPERS_H_
#define _WD_HELPERS_H_

#include <limits.h>
#include "SC_aux_fns.h"
#include "SC_db_interface_raw.h"
#include "SC_inst_interface.h"

#define MAX_ROWS          128     // instruments handled per pass
#define MAX_COPIES        32      // copies of one instrument handled at once
#define SETTLE_AGE        30      // s: younger copies are still starting up
#define TERM_WAIT         30      // s: wait after SIGTERM before SIGKILL
#define KILL_WAIT         5       // s: wait after SIGKILL
#define REPORT_INTERVAL   3600    // s: repeat the same message at most this often

/// One sc_insts row, as read in a single query.
struct wd_row {
    char   name[32];
    char   path[PATH_MAX];
    char   dev_type[32];
    int    run;
    int    PID;
    long   last_update_time;
};

/// One running process, from /proc.
struct wd_proc {
    pid_t  pid;
    pid_t  ppid;
    uid_t  uid;
    char   state;
    int    exe_ok;              // exe could be read (our own processes)
    char   exe[PATH_MAX];       // real program file
    char   comm[32];            // kernel process name (max 15 chars)
    char   arg0[512];
    char   arg1[64];            // = sc_insts row name ("" if none)
    unsigned long long start;   // start time, clock ticks since boot
};

/// The live copies of one instrument.
struct wd_copies {
    int    n_all;               // every copy found
    int    n;                   // settled copies (older than SETTLE_AGE, not forked from another copy)
    struct wd_proc *all[MAX_COPIES];
    struct wd_proc *settled[MAX_COPIES];
};

/// Kinds of rate-limited messages.
enum { REP_DUP, REP_RESTART, REP_PIDFIX, REP_CLEAR, REP_OFF, REP_STUCK, REP_N };

/// What the Watchdog remembers about one instrument between passes.
struct wd_memory {
    char   name[32];
    time_t launched_at;        // our last start of it; 0 = no start pending
    int    crash_counted;      // the death after launched_at was counted
    int    quick_crashes;      // quick crashes in a row
    time_t unreg_since;        // first seen alive with PID=-1 / heartbeat -1
    time_t last_report[REP_N];
};

/* ---- messages and memory ------------------------------------------------ */
void wd_log(const char *type, const char *subsys, const char *fmt, ...);   // to msg_log + stderr
struct wd_memory *wd_mem(const char *name);                                 // NULL if table full
int  wd_may_report(struct wd_memory *m, int kind);                          // 1 at most once per REPORT_INTERVAL

/* ---- database: one connection per pass ----------------------------------- */
int  wd_db_open(void);                                    // 0 = connected
void wd_db_close(void);
int  wd_read_mode(const char *own_name);                  // parm1 == 1 -> 1 (enforce); else / on error 0
int  wd_read_rows(const char *only_name, struct wd_row *rows, int max, int *n_rows);  // 0 = ok
int  wd_row_exists(const char *name);                     // 1 yes, 0 no, -1 DB error (opens its own connection)
void wd_clear_pid(const char *name);                      // PID, start_time, last_update_time = -1
void wd_set_pid(const char *name, int pid, int refresh_heartbeat);
void wd_switch_off(const char *name);                     // run = 0

/* ---- processes ------------------------------------------------------------ */
int    wd_scan_procs(void);                               // snapshot of /proc; 0 = ok
int    wd_expected_exe(const char *base, const struct wd_row *r, char *out);   // 0 = ok, inside base
void   wd_find_copies(const struct wd_row *r, const char *exe, struct wd_copies *c);
double wd_proc_age(const struct wd_proc *p);              // seconds since start
int    wd_proc_alive(const struct wd_proc *p);            // same process still alive
int    wd_stop_procs(struct wd_proc **list, int n);       // returns how many are still alive
void   wd_launch(const char *base, const struct wd_row *r);
int    wd_other_watchdog_running(const char *name, const char *self_exe, const char *default_name);  // PID or 0

#endif
