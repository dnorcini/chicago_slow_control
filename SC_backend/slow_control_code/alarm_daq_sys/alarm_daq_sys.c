/* alarm_daq_sys.c                                                          */
/* Slow control instrument: TCP heartbeat link to the DAQ server.           */
/*                                                                          */
/* Two sensors — dispatch is by s_s->subtype:                               */
/*   subtype "conn"  -> daq_link_conn  (read-only: 0=down, 1=up)           */
/*   subtype "alarm" -> daq_link_alarm (settable:  0=disconnect,            */
/*                                                 1=normal, 2=alert)      */
/*                                     discrete_vals = "disconnect,normal,alert" */
/*                                                                          */
/* inst_struct fields consumed:                                             */
/*   dev_address : DAQ server IPv4 address (written by frontend)            */
/*   user1       : DAQ server port as a decimal string  (e.g. "9000")      */

#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "SC_db_interface.h"
#include "SC_aux_fns.h"
#include "SC_sensor_interface.h"

#define INSTNAME  "alarm_daq_sys"

/* Numeric encoding matching sc_sensors.discrete_vals = "disconnect,normal,alert" */
#define DAQ_CMD_DISCONNECT  0
#define DAQ_CMD_NORMAL      1
#define DAQ_CMD_ALERT       2

/* ── shared state (instrument fns write; socket thread reads) ───────────── */

static volatile int    g_conn_status = 0;
static volatile int    g_cmd         = DAQ_CMD_NORMAL;
static volatile int    g_running     = 0;

static char            g_daq_ip[26]  = "";
static int             g_daq_port    = 9000;
static pthread_mutex_t g_cfg_mutex   = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_sock_thread;

/* ── socket helpers ─────────────────────────────────────────────────────── */

static int open_daq_socket(const char *ip, int port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port   = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) <= 0) { close(fd); return -1; }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd); return -1;
    }
    return fd;
}

static int sock_send(int fd, const char *msg)
{
    return (send(fd, msg, strlen(msg), MSG_NOSIGNAL) < 0) ? -1 : 0;
}

/* ── socket thread: 1 Hz, CLOCK_MONOTONIC aligned (no drift) ───────────── */

static void *socket_thread(void *arg)
{
    (void)arg;

    int  sock_fd  = -1;
    char cur_ip[26] = "";
    int  cur_port   = 0;

    struct timespec tick;
    clock_gettime(CLOCK_MONOTONIC, &tick);
    tick.tv_sec++;
    tick.tv_nsec = 0;

    while (g_running) {
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &tick, NULL);
        tick.tv_sec++;

        /* pick up IP / port updates */
        char new_ip[26];
        int  new_port;
        pthread_mutex_lock(&g_cfg_mutex);
        memcpy(new_ip, g_daq_ip, sizeof(new_ip));
        new_port = g_daq_port;
        pthread_mutex_unlock(&g_cfg_mutex);

        if (strcmp(new_ip, cur_ip) != 0 || new_port != cur_port) {
            if (sock_fd >= 0) { close(sock_fd); sock_fd = -1; }
            memcpy(cur_ip, new_ip, sizeof(cur_ip));
            cur_port = new_port;
        }

        int cmd = g_cmd;

        /* disconnect commanded: drop socket and stay idle */
        if (cmd == DAQ_CMD_DISCONNECT) {
            if (sock_fd >= 0) { close(sock_fd); sock_fd = -1; }
            g_conn_status = 0;
            continue;
        }

        /* (re)connect when we have an IP and no live socket */
        if (sock_fd < 0 && cur_ip[0] != '\0') {
            sock_fd = open_daq_socket(cur_ip, cur_port);
            if (sock_fd < 0) { g_conn_status = 0; continue; }
        }

        if (sock_fd < 0) { g_conn_status = 0; continue; }
        g_conn_status = 1;

        /* 1 Hz state message: STOP_DAQ while alert is active, HEARTBEAT otherwise */
        const char *msg = (cmd == DAQ_CMD_ALERT) ? "STOP_DAQ\n" : "HEARTBEAT\n";
        if (sock_send(sock_fd, msg) < 0) {
            close(sock_fd); sock_fd = -1;
            g_conn_status = 0;
        }
    }

    if (sock_fd >= 0) close(sock_fd);
    return NULL;
}

/* ── set_up_inst / clean_up_inst ────────────────────────────────────────── */

#define _def_set_up_inst
int set_up_inst(struct inst_struct *i_s, struct sensor_struct *s_s_a)
{
    pthread_mutex_lock(&g_cfg_mutex);
    strncpy(g_daq_ip, i_s->dev_address, sizeof(g_daq_ip) - 1);
    if (!is_null(i_s->user1))
        g_daq_port = atoi(i_s->user1);
    pthread_mutex_unlock(&g_cfg_mutex);

    g_running = 1;
    if (pthread_create(&g_sock_thread, NULL, socket_thread, NULL) != 0) {
        fprintf(stderr, "alarm_daq_sys: failed to start socket thread\n");
        g_running = 0;
        return 1;
    }
    return 0;
}

#define _def_clean_up_inst
void clean_up_inst(struct inst_struct *i_s, struct sensor_struct *s_s_a)
{
    g_running = 0;
    pthread_join(g_sock_thread, NULL);
}

/* ── read_sensor ────────────────────────────────────────────────────────── */

#define _def_read_sensor
int read_sensor(struct inst_struct *i_s, struct sensor_struct *s_s, double *val_out)
{
    if (strncmp(s_s->subtype, "conn", 4) == 0) {
        /* re-read inst_struct every 60 s to pick up IP / port edits from frontend */
        static time_t s_last_inst_read = 0;
        time_t now = time(NULL);
        if (now - s_last_inst_read > 60) {
            struct inst_struct fresh;
            read_mysql_inst_struct(&fresh, i_s->name);
            pthread_mutex_lock(&g_cfg_mutex);
            strncpy(g_daq_ip, fresh.dev_address, sizeof(g_daq_ip) - 1);
            if (!is_null(fresh.user1))
                g_daq_port = atoi(fresh.user1);
            pthread_mutex_unlock(&g_cfg_mutex);
            s_last_inst_read = now;
        }
        *val_out = (double)g_conn_status;
        return 0;
    }

    if (strncmp(s_s->subtype, "alarm", 5) == 0) {
        *val_out = (double)g_cmd;
        return 0;
    }

    fprintf(stderr, "alarm_daq_sys: unknown subtype \"%s\" for sensor %s\n",
            s_s->subtype, s_s->name);
    return 1;
}

/* ── set_sensor ─────────────────────────────────────────────────────────── */

#define _def_set_sensor
int set_sensor(struct inst_struct *i_s, struct sensor_struct *s_s)
{
    if (strncmp(s_s->subtype, "alarm", 5) == 0) {
        int cmd = (int)s_s->new_set_val;
        if (cmd < DAQ_CMD_DISCONNECT || cmd > DAQ_CMD_ALERT) {
            fprintf(stderr, "alarm_daq_sys: invalid alarm cmd %d for %s\n",
                    cmd, s_s->name);
            return 1;
        }
        g_cmd = cmd;
        return 0;
    }

    fprintf(stderr, "alarm_daq_sys: set_sensor called on non-settable subtype \"%s\"\n",
            s_s->subtype);
    return 1;
}

#include "main.h"
