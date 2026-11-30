/* This is the slow control watchdog system. */
/* The idea is to read the instruments database and */
/* start, stop, or reset instruments when desired. */
/* James Nikkel */
/* james.nikkel@rhul.ac.uk */
/* Copyright 2012 */
/* James public licence. */
/*
 * 2026-11 (LBC): instrument handling rewritten. This file holds the logic
 * (main loop, clean start, crash brake, the decision for each instrument);
 * the mechanics (database, /proc, messages) are in wd_helpers.c.
 *
 *  - Copies of an instrument are found in /proc by program + row name and
 *    stopped by PID. The old `killall "<path> <name>"` never matched anything,
 *    so every "restart" left the old copy running next to a new one.
 *  - Startup is a clean start: all old copies of Watchdog-controlled
 *    instruments are stopped and their PIDs set to -1, then the normal passes
 *    start them again. (A Watchdog start is always supervised.)
 *  - Every pass reads all rows in one query; on a DB error the pass is skipped
 *    instead of acting on leftover data. The 1 s retry loop is gone.
 *  - Duplicates are removed, hung copies restarted, wrong PIDs corrected.
 *  - Crash brake: an instrument that dies < 2 min after being started is
 *    started again 2 min after that start. After 5 such crashes in a row
 *    its `run` flag is set to 0 and a warning is logged.
 *  - parm1 of the Watchdog's own sc_insts row selects the mode:
 *      parm1 = 0  report only: new actions are only logged ("would ...")
 *      parm1 = 1  enforce
 *    In report-only mode nothing is ever stopped, and nothing is started
 *    while a copy of it is alive.
 */

#include "SC_aux_fns.h"
#include "SC_db_interface_raw.h"
#include "SC_sensor_interface.h"
#include "SC_inst_interface.h"
#include "wd_helpers.h"

#define INSTNAME "Watchdog"

#define PID_FIX_AGE       60      // s: only correct the PID of a copy older than this
#define CRASH_WINDOW      120     // s: dying sooner than this after a start is a "quick crash"
#define MAX_QUICK_CRASHES 5       // quick crashes in a row before run is set to 0
#define MAX_FAILED_PASSES 6       // consecutive failed passes before a message

int read_sensor(struct inst_struct *i_s, struct sensor_struct *s_s, double *val_out){return(0);}
int set_sensor(struct inst_struct *i_s, struct sensor_struct *s_s){return(0);}

static char wd_base[PATH_MAX];    // real path of the instrument base directory
static char wd_name[32];          // own row name
static int  enforce = 0;          // mode of the current pass

/////////////////////////////////////////////////////////////////////////////
///  Crash brake
/////////////////////////////////////////////////////////////////////////////

static void reset_brake(struct wd_memory *m)
{
    if (m == NULL)
        return;
    m->launched_at = 0;
    m->crash_counted = 0;
    m->quick_crashes = 0;
    m->last_report[REP_OFF] = 0;
}

static void start_instrument(const struct wd_row *r, struct wd_memory *m)
{
    wd_launch(wd_base, r);
    if (m != NULL)
    {
        m->launched_at = time(NULL);
        m->crash_counted = 0;
    }
}

static int brake_allows_start(const struct wd_row *r, struct wd_memory *m)
{
    // Called when run=1 and no copy is alive. Returns 1 if a start is allowed now.
    if (m == NULL || m->launched_at == 0)
        return(1);                                 // no start of ours pending: start at once
    if (!m->crash_counted)
    {
        // it died before it had run CRASH_WINDOW seconds: a quick crash
        m->crash_counted = 1;
        m->quick_crashes++;
        if (m->quick_crashes >= MAX_QUICK_CRASHES)
        {
            if (enforce)
            {
                wd_switch_off(r->name);
                wd_clear_pid(r->name);
                wd_log("Warning", r->dev_type,
                       "Watchdog switched off %s: it crashed %d times in a row within %d minutes of starting. "
                       "Check it, then switch it on again.",
                       r->name, m->quick_crashes, CRASH_WINDOW / 60);
                reset_brake(m);
                return(0);
            }
            if (wd_may_report(m, REP_OFF))
                wd_log("Warning", r->dev_type,
                       "Watchdog [report-only] would switch off %s: it crashed %d times in a row within %d minutes of starting",
                       r->name, m->quick_crashes, CRASH_WINDOW / 60);
        }
    }
    return(time(NULL) - m->launched_at >= CRASH_WINDOW);   // same 2 minutes after every start
}

/////////////////////////////////////////////////////////////////////////////
///  The decision for one instrument. Returns 1 if it stopped processes
///  (the caller then ends the pass, so the next pass uses fresh data).
/////////////////////////////////////////////////////////////////////////////

static int reread_row(struct wd_row *r)
{
    // Fresh copy of one row just before stopping anything. 0 = ok.
    struct wd_row fresh;
    int n = 0;
    if (wd_read_rows(r->name, &fresh, 1, &n) != 0 || n != 1)
        return(1);
    *r = fresh;
    return(0);
}

static int still_stale(struct wd_row *r, int want_run, time_t now)
{
    // Re-read the row: is it still in the state we are about to act on?
    return(reread_row(r) == 0 && r->run == want_run && r->last_update_time > 0 &&
           now - r->last_update_time > WATCHDOG_PERIOD);
}

static int handle_duplicates(struct wd_row *r, struct wd_copies *c, struct wd_memory *m)
{
    struct wd_proc *keep = NULL;
    struct wd_proc *extra[MAX_COPIES];
    int n_extra = 0, left, i;

    if (!enforce)
    {
        if (wd_may_report(m, REP_DUP))
            wd_log("Warning", r->dev_type,
                   "Watchdog [report-only] would remove %d duplicate copies of %s", c->n - 1, r->name);
        return(0);
    }
    if (reread_row(r) != 0)
        return(0);
    for (i = 0; i < c->n; i++)                   // keep the registered copy, else the oldest
        if (c->settled[i]->pid == r->PID)
            keep = c->settled[i];
    if (keep == NULL)
    {
        keep = c->settled[0];
        for (i = 1; i < c->n; i++)
            if (c->settled[i]->start < keep->start)
                keep = c->settled[i];
    }
    for (i = 0; i < c->n; i++)
        if (c->settled[i] != keep)
            extra[n_extra++] = c->settled[i];
    left = wd_stop_procs(extra, n_extra);
    // the stopped copies unregister themselves: register the survivor again,
    // with a fresh heartbeat so a hung survivor still goes stale later
    if (wd_proc_alive(keep))
        wd_set_pid(r->name, (int)keep->pid, 1);
    wd_log("Warning", r->dev_type, "Watchdog removed %d duplicate copies of %s (kept PID %d)%s",
           n_extra - left, r->name, (int)keep->pid, left ? "; some could not be stopped" : "");
    return(1);
}

static int check_one(struct wd_row *r)
{
    char              exe[PATH_MAX];
    struct wd_copies  c;
    struct wd_memory *m = wd_mem(r->name);
    time_t            now = time(NULL);
    int               hb_known, hb_stale, unregistered;
    long              hb_age;

    if (wd_expected_exe(wd_base, r, exe) != 0)
        return(0);                               // can't identify its processes: do nothing
    wd_find_copies(r, exe, &c);

    hb_known = (r->last_update_time > 0);
    hb_age = (long)(now - r->last_update_time);
    hb_stale = hb_known && hb_age > WATCHDOG_PERIOD;
    unregistered = (r->PID == -1 && !hb_known);

    // crash brake bookkeeping: a start that has survived CRASH_WINDOW is fine
    if (m != NULL && m->launched_at > 0 && c.n_all > 0 && now - m->launched_at >= CRASH_WINDOW)
        reset_brake(m);
    if (m != NULL && !(c.n_all > 0 && unregistered))
        m->unreg_since = 0;

    if (c.n_all != c.n && c.n_all > 0)
        return(0);                               // a copy is still starting up: look again later

    // ---- Duplicates ---------------------------------------------------------
    if (c.n >= 2)
        return(handle_duplicates(r, &c, m));

    // ---- run = 0: should be stopped (the daemon normally stops by itself) ----
    if (r->run != 1)
    {
        reset_brake(m);                          // switching off releases the crash brake
        if (c.n_all == 0)
        {
            if (r->PID != -1)
            {
                if (enforce || hb_stale || !hb_known)
                    wd_clear_pid(r->name);
                else if (wd_may_report(m, REP_CLEAR))
                    wd_log("Warning", r->dev_type,
                           "Watchdog [report-only] would clear PID %d of stopped instrument %s", r->PID, r->name);
            }
            return(0);
        }
        if (!hb_stale)
            return(0);
        if (!enforce)
        {
            if (wd_may_report(m, REP_RESTART))
                wd_log("Warning", r->dev_type,
                       "Watchdog [report-only] would stop %s (PID %d): run=0 but still alive",
                       r->name, (int)c.settled[0]->pid);
            return(0);
        }
        if (!still_stale(r, 0, now))
            return(0);                           // changed meanwhile: look again next pass
        if (wd_stop_procs(c.settled, c.n) == 0)
            wd_clear_pid(r->name);
        else if (wd_may_report(m, REP_STUCK))
            wd_log("Warning", r->dev_type, "Watchdog could not stop %s", r->name);
        return(1);
    }

    // ---- run = 1, nothing alive ---------------------------------------------
    if (c.n_all == 0)
    {
        // stale PID (crash, reboot, ...). Report-only mode clears it only
        // once the heartbeat is stale, as the old Watchdog did.
        if (r->PID != -1 && !enforce && hb_known && !hb_stale)
        {
            if (wd_may_report(m, REP_CLEAR))
                wd_log("Warning", r->dev_type,
                       "Watchdog [report-only] would clear stale PID %d of %s and restart it", r->PID, r->name);
            return(0);
        }
        if (!brake_allows_start(r, m))
            return(0);
        if (r->PID != -1)
        {
            wd_clear_pid(r->name);
            wd_log("Warning", r->dev_type, "Watchdog restarting instrument: %s (PID %d not running)",
                   r->name, r->PID);
        }
        start_instrument(r, m);
        return(0);
    }

    // ---- run = 1, exactly one copy alive --------------------------------------
    if (unregistered)
    {
        // PID -1 and heartbeat -1: it is restarting itself (restart flag) or
        // still starting up. Leave it alone, unless that lasts far too long.
        if (m != NULL && m->unreg_since == 0)
            m->unreg_since = now;
        if (m == NULL || now - m->unreg_since <= WATCHDOG_PERIOD)
            return(0);
        hb_stale = 1;
        hb_age = (long)(now - m->unreg_since);
    }
    if (hb_stale)
    {
        if (!enforce)
        {
            if (wd_may_report(m, REP_RESTART))
                wd_log("Warning", r->dev_type,
                       "Watchdog [report-only] would restart %s (PID %d): heartbeat %ld s old",
                       r->name, (int)c.settled[0]->pid, hb_age);
            return(0);
        }
        if (!unregistered && !still_stale(r, 1, now))
            return(0);                           // recovered meanwhile (e.g. after a DB stall)
        if (wd_stop_procs(c.settled, c.n) == 0)
        {
            wd_clear_pid(r->name);
            wd_log("Warning", r->dev_type, "Watchdog restarting instrument: %s (heartbeat %ld s old)",
                   r->name, hb_age);
            reset_brake(m);
            if (m != NULL)
                m->unreg_since = 0;
        }
        else if (wd_may_report(m, REP_STUCK))
            wd_log("Warning", r->dev_type, "Watchdog could not stop hung instrument %s (PID %d)",
                   r->name, (int)c.settled[0]->pid);
        return(1);                               // started again by the next pass
    }
    if (r->PID != c.settled[0]->pid && hb_known && wd_proc_age(c.settled[0]) > PID_FIX_AGE)
    {
        // healthy, but the DB holds another PID
        if (enforce)
            wd_set_pid(r->name, (int)c.settled[0]->pid, 0);
        else if (wd_may_report(m, REP_PIDFIX))
            wd_log("Warning", r->dev_type, "Watchdog [report-only] would correct PID of %s from %d to %d",
                   r->name, r->PID, (int)c.settled[0]->pid);
    }
    return(0);
}

/////////////////////////////////////////////////////////////////////////////
///  One pass, and the clean start
/////////////////////////////////////////////////////////////////////////////

static int check_instruments(void)
{
    // One Watchdog pass. Returns 0 on success, 1 if the pass was skipped.
    struct wd_row rows[MAX_ROWS];
    int           n_rows = 0;
    int           i;

    if (wd_db_open() != 0)
        return(1);
    enforce = wd_read_mode(wd_name);
    if (wd_read_rows(NULL, rows, MAX_ROWS, &n_rows) != 0 || wd_scan_procs() != 0)
    {
        wd_db_close();
        return(1);
    }
    for (i = 0; i < n_rows; i++)
        if (check_one(&rows[i]))
            break;                               // stopped something: next pass starts from fresh data
    wd_db_close();
    return(0);
}

static int clean_start(void)
{
    // Stop every old copy of every Watchdog-controlled instrument and set
    // their PIDs to -1. Report-only: only log, and clear PIDs where nothing
    // is alive (the reboot case). Returns 0 when done, 1 on a DB error.
    struct wd_row     rows[MAX_ROWS];
    struct wd_copies  c[MAX_ROWS];
    struct wd_proc   *all[MAX_ROWS * 4];
    int               has_copies[MAX_ROWS];
    int               n_rows = 0, n_all = 0, n_insts = 0, i, j, left;
    char              exe[PATH_MAX];

    if (wd_db_open() != 0)
        return(1);
    enforce = wd_read_mode(wd_name);
    if (wd_read_rows(NULL, rows, MAX_ROWS, &n_rows) != 0 || wd_scan_procs() != 0)
    {
        wd_db_close();
        return(1);
    }
    for (i = 0; i < n_rows; i++)
    {
        has_copies[i] = 0;
        memset(&c[i], 0, sizeof(c[i]));
        if (wd_expected_exe(wd_base, &rows[i], exe) != 0)
        {
            wd_log("Warning", rows[i].dev_type,
                   "Watchdog: program for %s not found (%s/%s); left alone", rows[i].name, wd_base, rows[i].path);
            has_copies[i] = -1;
            continue;
        }
        wd_find_copies(&rows[i], exe, &c[i]);
        if (c[i].n_all > 0)
        {
            has_copies[i] = 1;
            n_insts++;
            for (j = 0; j < c[i].n_all && n_all < (int)(sizeof(all) / sizeof(all[0])); j++)
                all[n_all++] = c[i].all[j];
        }
    }

    if (!enforce)
    {
        if (n_all > 0)
            wd_log("Warning", "watchdog",
                   "Watchdog [report-only] clean start: would stop %d old copies of %d instruments", n_all, n_insts);
        for (i = 0; i < n_rows; i++)
            if (has_copies[i] == 0 && rows[i].PID != -1)
                wd_clear_pid(rows[i].name);
        wd_db_close();
        return(0);
    }

    left = wd_stop_procs(all, n_all);
    for (i = 0; i < n_rows; i++)
    {
        int still = 0;
        if (has_copies[i] < 0)
            continue;
        for (j = 0; j < c[i].n_all; j++)
            still += wd_proc_alive(c[i].all[j]);
        if (still)
            wd_log("Warning", rows[i].dev_type,
                   "Watchdog clean start: could not stop %d old copies of %s; left alone", still, rows[i].name);
        else
            wd_clear_pid(rows[i].name);
    }
    wd_log("Warning", "watchdog", "Watchdog clean start: stopped %d old copies of %d instruments",
           n_all - left, n_insts);
    wd_db_close();
    return(0);
}

/////////////////////////////////////////////////////////////////////////////
///  Main
/////////////////////////////////////////////////////////////////////////////

int main (int argc, char *argv[])
{
    char                       **my_argv;
    char                       self_exe[PATH_MAX];
    ssize_t                    len;
    int                        i, other, exists;
    struct inst_struct         this_inst;
    int                        failed_passes = 0;
    time_t                     time_between_checks = 5;       // seconds

    // Restart arguments. argv[0] becomes our absolute path, so a restart works
    // even if we were started as ./SC_Watchdog (daemonize() changes dir to /).
    len = readlink("/proc/self/exe", self_exe, sizeof(self_exe) - 1);
    if (len <= 0)
    {
        fprintf(stderr, "Cannot find own program path.\n");
        exit(1);
    }
    self_exe[len] = 0;
    my_argv = malloc(sizeof(char *) * (argc + 1));
    for (i = 0; i < argc; i++)
        my_argv[i] = strdup(i == 0 ? self_exe : argv[i]);
    my_argv[i] = NULL;

    sprintf(db_conf_file, DEF_DB_CONF_FILE);
    snprintf(wd_name, sizeof(wd_name), "%s", argc > 1 ? argv[1] : INSTNAME);
    if (strlen(argc > 1 ? argv[1] : INSTNAME) > 16)
    {
        fprintf(stderr, "Watchdog name '%s' is too long (max 16 characters).\n", argv[1]);
        exit(1);
    }

    // Our own row must exist. Retry only on database errors.
    while ((exists = wd_row_exists(wd_name)) < 0)
    {
        fprintf(stderr, "Cannot reach the database; retrying in 10 s.\n");
        sleep(10);
    }
    if (exists == 0)
    {
        fprintf(stderr, "No row named '%s' in sc_insts. Check the name.\n", wd_name);
        exit(1);
    }
    memset(&this_inst, 0, sizeof(this_inst));
    while (read_mysql_inst_struct(&this_inst, wd_name) != 0 || strcmp(this_inst.name, wd_name) != 0)
    {
        fprintf(stderr, "Cannot read sc_insts row '%s'; retrying in 10 s.\n", wd_name);
        memset(&this_inst, 0, sizeof(this_inst));
        sleep(10);
    }

    // Another Watchdog for this row running? Otherwise take over, whatever PID the DB holds.
    if ((other = wd_other_watchdog_running(wd_name, self_exe, INSTNAME)) != 0)
    {
        fprintf(stderr, "Watchdog '%s' is already running (PID %d).\n", wd_name, other);
        exit(1);
    }
    if (this_inst.PID != -1)
        fprintf(stderr, "Ignoring old PID %d for '%s'.\n", this_inst.PID, wd_name);
    this_inst.PID = -1;

    if (realpath(this_inst.path, wd_base) == NULL)
    {
        fprintf(stderr, "Watchdog path '%s' does not exist.\n", this_inst.path);
        exit(1);
    }

    // detach current process
    daemonize(this_inst.name);

    my_signal = 0;
    // ignore these signals
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    // install signal handler
    signal(SIGHUP, handler);
    signal(SIGINT, handler);
    signal(SIGQUIT, handler);
    signal(SIGTERM, handler);

    register_inst(&this_inst);
    mysql_inst_run_status(&this_inst);

    // Clean start (retried until the database answers)
    while (my_signal == 0 && clean_start() != 0)
        sleep(10);

    while (my_signal == 0)         //  main loop here!
    {
        if (check_instruments() != 0)
        {
            failed_passes++;
            if (failed_passes == MAX_FAILED_PASSES)
                wd_log("Warning", this_inst.dev_type,
                       "Watchdog: %d checks in a row failed (database problem?). Still trying.", failed_passes);
        }
        else
            failed_passes = 0;
        mysql_inst_run_status(&this_inst);
        if (my_signal == 0)
            sleep(time_between_checks);
    }

    /////////////  Clean up if we get a signal
    unregister_inst(&this_inst);

    if (my_signal == SIGHUP)         ///  restart called
    {
        long fd;
        // close all files before restart
        for (fd = sysconf(_SC_OPEN_MAX); fd > 2; fd--)
        {
            int flag;
            if ((flag = fcntl(fd, F_GETFD, 0)) != -1)
                fcntl(fd, F_SETFD, flag | FD_CLOEXEC);
        }
        sleep(2);
        execv(my_argv[0], my_argv);
        fprintf(stderr, "execv() failed.");
        exit(1);
    }

    for (i = 0; my_argv[i] != NULL; i++)
        free(my_argv[i]);

    free(my_argv);

    exit(0);
}
