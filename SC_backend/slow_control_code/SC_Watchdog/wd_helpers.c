/* Helper functions for SC_Watchdog: messages, database access, and finding,
 * stopping and starting instrument processes. See wd_helpers.h.
 * 2026-11 (LBC). */

#include <dirent.h>
#include <ctype.h>

#include "wd_helpers.h"

#define MAX_PROCS 2048            // processes considered per scan

void print_my_error(MYSQL *c, char *message);     // in SC_db_interface.c

static MYSQL            *wd_conn = NULL;          // the connection of the current pass
static struct wd_proc    procs[MAX_PROCS];        // last /proc snapshot
static int               num_procs = 0;
static double            uptime_now = 0;
static struct wd_memory  memory[MAX_ROWS];
static int               num_memory = 0;

static const char *base_name(const char *path)
{
    const char *b = strrchr(path, '/');
    return(b ? b + 1 : path);
}

/////////////////////////////////////////////////////////////////////////////
///  Messages and memory
/////////////////////////////////////////////////////////////////////////////

void wd_log(const char *type, const char *subsys, const char *fmt, ...)
{
    // Write a message to msg_log (and stderr). Type "Warning": not e-mailed.
    struct sys_message_struct m;
    va_list ap;

    memset(&m, 0, sizeof(m));
    va_start(ap, fmt);
    vsnprintf(m.msgs, sizeof(m.msgs), fmt, ap);
    va_end(ap);
    snprintf(m.ip_address, sizeof(m.ip_address), " ");
    snprintf(m.subsys, sizeof(m.subsys), "%s", subsys);
    snprintf(m.type, sizeof(m.type), "%s", type);
    m.is_error = 0;
    fprintf(stderr, "%s\n", m.msgs);
    fflush(stderr);
    insert_mysql_system_message(&m);
}

struct wd_memory *wd_mem(const char *name)
{
    int i;
    for (i = 0; i < num_memory; i++)
        if (strcmp(memory[i].name, name) == 0)
            return(&memory[i]);
    if (num_memory >= MAX_ROWS)
        return(NULL);
    memset(&memory[num_memory], 0, sizeof(struct wd_memory));
    snprintf(memory[num_memory].name, sizeof(memory[num_memory].name), "%s", name);
    return(&memory[num_memory++]);
}

int wd_may_report(struct wd_memory *m, int kind)
{
    if (m == NULL)
        return(1);
    if (time(NULL) - m->last_report[kind] < REPORT_INTERVAL)
        return(0);
    m->last_report[kind] = time(NULL);
    return(1);
}

/////////////////////////////////////////////////////////////////////////////
///  Database: one connection per pass, all-or-nothing reads
/////////////////////////////////////////////////////////////////////////////

int wd_db_open(void)
{
    wd_conn = mysql_init(NULL);
    if (wd_conn == NULL)
    {
        print_my_error(NULL, "Watchdog: mysql_init() failed");
        return(1);
    }
    if (mysql_options(wd_conn, MYSQL_READ_DEFAULT_FILE, db_conf_file) != 0 ||
        mysql_real_connect(wd_conn, opt_host_name, opt_user_name, opt_password,
                           opt_db_name, opt_port_num, opt_socket_name, opt_flags) == NULL)
    {
        print_my_error(wd_conn, "Watchdog: cannot connect to database");
        mysql_close(wd_conn);
        wd_conn = NULL;
        return(1);
    }
    return(0);
}

void wd_db_close(void)
{
    if (wd_conn != NULL)
        mysql_close(wd_conn);
    wd_conn = NULL;
}

static int wd_db_exec(const char *fmt, ...)
{
    // Run an UPDATE on the pass connection. Returns 0 on success.
    char    stmt[1024];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(stmt, sizeof(stmt), fmt, ap);
    va_end(ap);
    if (wd_conn == NULL || mysql_query(wd_conn, stmt) != 0)
    {
        print_my_error(wd_conn, "Watchdog: statement failed");
        return(1);
    }
    return(0);
}

static void sql_escape(char *out, size_t out_size, const char *in)
{
    char tmp[2 * 64 + 1];
    mysql_real_escape_string(wd_conn, tmp, in, strnlen(in, 64));
    snprintf(out, out_size, "%s", tmp);
}

void wd_clear_pid(const char *name)
{
    char esc[160];
    sql_escape(esc, sizeof(esc), name);
    wd_db_exec("UPDATE `sc_insts` SET `PID` = -1, `start_time` = -1, `last_update_time` = -1 "
               "WHERE `name` = '%s'", esc);
}

void wd_set_pid(const char *name, int pid, int refresh_heartbeat)
{
    // refresh_heartbeat: also set the heartbeat to now (and start_time if unset),
    // so that a copy which is hung goes stale normally afterwards.
    char esc[160];
    sql_escape(esc, sizeof(esc), name);
    if (refresh_heartbeat)
        wd_db_exec("UPDATE `sc_insts` SET `PID` = %d, `last_update_time` = UNIX_TIMESTAMP(), "
                   "`start_time` = IF(`start_time` > 0, `start_time`, UNIX_TIMESTAMP()) WHERE `name` = '%s'",
                   pid, esc);
    else
        wd_db_exec("UPDATE `sc_insts` SET `PID` = %d WHERE `name` = '%s'", pid, esc);
}

void wd_switch_off(const char *name)
{
    char esc[160];
    sql_escape(esc, sizeof(esc), name);
    wd_db_exec("UPDATE `sc_insts` SET `run` = 0 WHERE `name` = '%s'", esc);
}

int wd_read_mode(const char *own_name)
{
    char        esc[160];
    char        stmt[512];
    MYSQL_RES  *res;
    MYSQL_ROW   row;
    int         mode = 0;

    sql_escape(esc, sizeof(esc), own_name);
    snprintf(stmt, sizeof(stmt), "SELECT `parm1` FROM `sc_insts` WHERE `name` = '%s' LIMIT 1", esc);
    if (mysql_query(wd_conn, stmt) != 0 || (res = mysql_store_result(wd_conn)) == NULL)
        return(0);
    if ((row = mysql_fetch_row(res)) != NULL && row[0] != NULL)
        mode = (atof(row[0]) == 1.0);
    mysql_free_result(res);
    return(mode);
}

int wd_read_rows(const char *only_name, struct wd_row *rows, int max, int *n_rows)
{
    // Read Watchdog-controlled rows in ONE query (all, or only `only_name`).
    char        stmt[512];
    char        esc[160];
    MYSQL_RES  *res;
    MYSQL_ROW   row;
    int         n = 0;

    *n_rows = 0;
    if (only_name != NULL)
    {
        sql_escape(esc, sizeof(esc), only_name);
        snprintf(stmt, sizeof(stmt), "SELECT `name`, `path`, `dev_type`, `run`, `PID`, `last_update_time` "
                 "FROM `sc_insts` WHERE `WD_ctrl` = 1 AND `name` = '%s'", esc);
    }
    else
        snprintf(stmt, sizeof(stmt), "SELECT `name`, `path`, `dev_type`, `run`, `PID`, `last_update_time` "
                 "FROM `sc_insts` WHERE `WD_ctrl` = 1");
    if (mysql_query(wd_conn, stmt) != 0 || (res = mysql_store_result(wd_conn)) == NULL)
    {
        print_my_error(wd_conn, "Watchdog: cannot read sc_insts");
        return(1);
    }
    while ((row = mysql_fetch_row(res)) != NULL && n < max)
    {
        if (row[0] == NULL || row[1] == NULL || row[3] == NULL || row[4] == NULL || row[5] == NULL)
            continue;                                   // incomplete row: ignore it
        memset(&rows[n], 0, sizeof(struct wd_row));
        snprintf(rows[n].name, sizeof(rows[n].name), "%s", row[0]);
        snprintf(rows[n].path, sizeof(rows[n].path), "%s", row[1]);
        snprintf(rows[n].dev_type, sizeof(rows[n].dev_type), "%s", row[2] ? row[2] : "");
        rows[n].run = atoi(row[3]);
        rows[n].PID = atoi(row[4]);
        rows[n].last_update_time = atol(row[5]);
        n++;
    }
    mysql_free_result(res);
    *n_rows = n;
    return(0);
}

int wd_row_exists(const char *name)
{
    char        esc[160];
    char        stmt[512];
    MYSQL_RES  *res;
    int         n = -1;

    if (wd_db_open() != 0)
        return(-1);
    sql_escape(esc, sizeof(esc), name);
    snprintf(stmt, sizeof(stmt), "SELECT COUNT(*) FROM `sc_insts` WHERE `name` = '%s'", esc);
    if (mysql_query(wd_conn, stmt) == 0 && (res = mysql_store_result(wd_conn)) != NULL)
    {
        MYSQL_ROW row = mysql_fetch_row(res);
        if (row != NULL && row[0] != NULL)
            n = (atoi(row[0]) > 0);
        mysql_free_result(res);
    }
    wd_db_close();
    return(n);
}

/////////////////////////////////////////////////////////////////////////////
///  Processes
/////////////////////////////////////////////////////////////////////////////

static void strip_deleted(char *path)
{
    // After a program file is replaced, /proc/<pid>/exe ends in " (deleted)".
    size_t n = strlen(path);
    const char *suffix = " (deleted)";
    size_t s = strlen(suffix);
    if (n > s && strcmp(path + n - s, suffix) == 0)
        path[n - s] = 0;
}

static int read_stat(pid_t pid, struct wd_proc *p)
{
    // comm, state, ppid and start time from /proc/<pid>/stat (readable for every process)
    char  file[64];
    char  buf[1024];
    char *open_p, *close_p, *tok;
    int   field;
    FILE *f;

    snprintf(file, sizeof(file), "/proc/%d/stat", (int)pid);
    if ((f = fopen(file, "r")) == NULL)
        return(1);
    if (fgets(buf, sizeof(buf), f) == NULL)
    {
        fclose(f);
        return(1);
    }
    fclose(f);
    open_p = strchr(buf, '(');
    close_p = strrchr(buf, ')');
    if (open_p == NULL || close_p == NULL || close_p < open_p)
        return(1);
    *close_p = 0;
    snprintf(p->comm, sizeof(p->comm), "%s", open_p + 1);
    // fields after "(comm)": 3 state, 4 ppid, ..., 22 starttime
    field = 2;
    tok = strtok(close_p + 1, " ");
    while (tok != NULL)
    {
        field++;
        if (field == 3) p->state = tok[0];
        if (field == 4) p->ppid = (pid_t)atoi(tok);
        if (field == 22) { p->start = strtoull(tok, NULL, 10); break; }
        tok = strtok(NULL, " ");
    }
    return(field == 22 ? 0 : 1);
}

static int read_proc_info(pid_t pid, struct wd_proc *p)
{
    char        file[64];
    char        buf[4096];
    char       *c;
    int         fd;
    ssize_t     len;
    struct stat st;

    memset(p, 0, sizeof(struct wd_proc));
    p->pid = pid;

    snprintf(file, sizeof(file), "/proc/%d", (int)pid);
    if (stat(file, &st) != 0)
        return(1);
    p->uid = st.st_uid;
    if (read_stat(pid, p) != 0 || p->state == 'Z')
        return(1);                                    // gone, or a zombie: not alive

    snprintf(file, sizeof(file), "/proc/%d/exe", (int)pid);
    len = readlink(file, p->exe, sizeof(p->exe) - 1);
    if (len > 0)
    {
        p->exe[len] = 0;
        strip_deleted(p->exe);
        p->exe_ok = 1;
    }

    snprintf(file, sizeof(file), "/proc/%d/cmdline", (int)pid);
    if ((fd = open(file, O_RDONLY)) < 0)
        return(1);
    len = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (len <= 0)
        return(1);                                    // kernel thread: no command line
    buf[len] = 0;
    snprintf(p->arg0, sizeof(p->arg0), "%s", buf);
    c = memchr(buf, 0, len);
    if (c != NULL && c + 1 < buf + len)
        snprintf(p->arg1, sizeof(p->arg1), "%s", c + 1);
    return(0);
}

double wd_proc_age(const struct wd_proc *p)
{
    return(uptime_now - (double)p->start / (double)sysconf(_SC_CLK_TCK));
}

int wd_scan_procs(void)
{
    DIR           *d;
    struct dirent *e;
    FILE          *f;
    pid_t          self = getpid();

    num_procs = 0;
    if ((f = fopen("/proc/uptime", "r")) == NULL)
        return(1);
    if (fscanf(f, "%lf", &uptime_now) != 1)
    {
        fclose(f);
        return(1);
    }
    fclose(f);
    if ((d = opendir("/proc")) == NULL)
        return(1);
    while ((e = readdir(d)) != NULL && num_procs < MAX_PROCS)
    {
        pid_t pid;
        if (!isdigit((unsigned char)e->d_name[0]))
            continue;
        pid = (pid_t)atoi(e->d_name);
        if (pid == self)
            continue;
        if (read_proc_info(pid, &procs[num_procs]) == 0)
            num_procs++;
    }
    closedir(d);
    return(0);
}

int wd_expected_exe(const char *base, const struct wd_row *r, char *out)
{
    // Real path of the instrument's program file, which must lie inside the
    // base directory. Anything else is never touched.
    char   joined[2 * PATH_MAX];
    size_t nb = strlen(base);

    snprintf(joined, sizeof(joined), "%s/%s", base, r->path);
    if (realpath(joined, out) == NULL)
        return(1);                                   // program file missing (e.g. mid-deploy)
    if (strncmp(out, base, nb) != 0 || out[nb] != '/')
        return(1);
    return(0);
}

static int same_program(const struct wd_proc *p, const char *exe)
{
    // Our own processes: compare the real program file.
    // Other users' processes (exe unreadable): compare kernel name and argv[0] name.
    const char *b = base_name(exe);
    if (p->exe_ok)
        return(strcmp(p->exe, exe) == 0);
    return(strncmp(p->comm, b, 15) == 0 && strcmp(base_name(p->arg0), b) == 0);
}

void wd_find_copies(const struct wd_row *r, const char *exe, struct wd_copies *c)
{
    // Copies = live processes of this program serving this row name.
    // A copy started without a name argument counts if it is the registered
    // PID, or if the row name equals the program name (the usual default).
    int i, j;

    memset(c, 0, sizeof(*c));
    for (i = 0; i < num_procs && c->n_all < MAX_COPIES; i++)
    {
        struct wd_proc *p = &procs[i];
        if (!same_program(p, exe))
            continue;
        if (strcmp(p->arg1, r->name) == 0 ||
            (p->arg1[0] == 0 && (p->pid == r->PID || strcmp(base_name(exe), r->name) == 0)))
            c->all[c->n_all++] = p;
    }
    // settled = not starting up: old enough, and not forked from another copy
    for (i = 0; i < c->n_all; i++)
    {
        int child_of_copy = 0;
        for (j = 0; j < c->n_all; j++)
            if (c->all[i]->ppid == c->all[j]->pid)
                child_of_copy = 1;
        if (!child_of_copy && wd_proc_age(c->all[i]) >= SETTLE_AGE)
            c->settled[c->n++] = c->all[i];
    }
}

int wd_proc_alive(const struct wd_proc *p)
{
    struct wd_proc q;
    memset(&q, 0, sizeof(q));
    if (read_stat(p->pid, &q) != 0 || q.state == 'Z')
        return(0);
    return(q.start == p->start);                     // same start time: not a reused PID
}

int wd_stop_procs(struct wd_proc **list, int n)
{
    // SIGTERM all at once, one wait, then SIGKILL the rest.
    int i, t, alive = 0;

    for (i = 0; i < n; i++)
        if (wd_proc_alive(list[i]))
            kill(list[i]->pid, SIGTERM);
    for (t = 0; t < TERM_WAIT * 10; t++)
    {
        alive = 0;
        for (i = 0; i < n; i++)
            alive += wd_proc_alive(list[i]);
        if (alive == 0)
            return(0);
        msleep(100);
    }
    for (i = 0; i < n; i++)
        if (wd_proc_alive(list[i]))
            kill(list[i]->pid, SIGKILL);
    for (t = 0; t < KILL_WAIT * 10; t++)
    {
        alive = 0;
        for (i = 0; i < n; i++)
            alive += wd_proc_alive(list[i]);
        if (alive == 0)
            return(0);
        msleep(100);
    }
    return(alive);
}

void wd_launch(const char *base, const struct wd_row *r)
{
    char cmd[3 * PATH_MAX];

    snprintf(cmd, sizeof(cmd), "%s/%s %s > /dev/null &", base, r->path, r->name);
    if (system(cmd) == -1)
        fprintf(stderr, "Watchdog: could not run: %s\n", cmd);
}

int wd_other_watchdog_running(const char *name, const char *self_exe, const char *default_name)
{
    // Another Watchdog serving this row (any user), found by kernel name + arguments.
    const char *b = base_name(self_exe);
    int i;

    if (wd_scan_procs() != 0)
        return(0);
    for (i = 0; i < num_procs; i++)
    {
        const struct wd_proc *p = &procs[i];
        if (strncmp(p->comm, b, 15) != 0 || strcmp(base_name(p->arg0), b) != 0)
            continue;
        if (strcmp(p->arg1, name) == 0 || (p->arg1[0] == 0 && strcmp(name, default_name) == 0))
            return((int)p->pid);
    }
    return(0);
}
