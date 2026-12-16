/* This is the alarm system for the slow control. */
/* that checks for free disk space.  It will insert an error */
/* if the free space % goes below a set value. */
/* This should be run on the master db computer. */
/* Sensors with subtype "disk_ssh" read a remote host's free space over ssh. */
/* James Nikkel */
/* james.nikkel@yale.edu */
/* Copyright 2011 */
/* James public licence. */

#include "SC_db_interface.h"
#include "SC_aux_fns.h"
#include "SC_sensor_interface.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/statvfs.h>

#define INSTNAME "disk_free"

// Remote sensors (subtype "disk_ssh"), read with `df -P -k` over ssh:
//   user1 = host IP, user2 = remote user, user3 = remote path (default "/")
// The daemon runs as root; ssh runs as the local user that owns the key.
#define SSH_LOCAL_USER "damicm"
#define SSH_CMD "/usr/bin/timeout 20 /usr/sbin/runuser -u " SSH_LOCAL_USER " -- " \
                "/usr/bin/ssh -n -o BatchMode=yes -o ConnectTimeout=5 "           \
                "-o ServerAliveInterval=5 -o ServerAliveCountMax=2"
#define MAX_REMOTE 8

// One ssh call per sensor per update_period; reads in between use the cached result.
struct remote_cache { char name[18]; time_t t; double val; int err; };
static struct remote_cache r_cache[MAX_REMOTE];

static struct remote_cache *get_cache(const char *name)
{
    int i;
    for (i = 0; i < MAX_REMOTE; i++)
	if (strcmp(r_cache[i].name, name) == 0)
	    return &r_cache[i];
    for (i = 0; i < MAX_REMOTE; i++)
	if (r_cache[i].name[0] == '\0')
	{
	    strncpy(r_cache[i].name, name, sizeof(r_cache[i].name) - 1);
	    return &r_cache[i];
	}
    return NULL;
}

// free % = Avail / Size, same definition as the local statvfs sensors
static int ssh_df(struct sensor_struct *s_s, double *val_out)
{
    char cmd[256], line[256];
    unsigned long long blocks, used, avail;
    const char *path = is_null(s_s->user3) ? "/" : s_s->user3;
    FILE *fp;
    int ok = 0;

    snprintf(cmd, sizeof(cmd), SSH_CMD " %s@%s 'df -P -k %s' 2>/dev/null",
	     s_s->user2, s_s->user1, path);
    if ((fp = popen(cmd, "r")) == NULL)
    {
	perror("popen");
	return(1);
    }
    while (fgets(line, sizeof(line), fp))
	if (sscanf(line, "%*s %llu %llu %llu", &blocks, &used, &avail) == 3 && blocks > 0)
	    ok = 1;
    if (pclose(fp) != 0 || !ok)
	return(1);

    *val_out = 100.0 * (double)avail / (double)blocks;
    return(0);
}

static int read_remote(struct sensor_struct *s_s, double *val_out)
{
    struct remote_cache *c = get_cache(s_s->name);
    time_t now = time(NULL);

    if (c == NULL)
	return(1);
    if (c->t == 0 || now - c->t >= s_s->update_period)   // refresh, also after a failure
    {
	c->err = ssh_df(s_s, &c->val);
	c->t = now;
    }
    if (c->err)
	return(1);
    *val_out = c->val;
    return(0);
}

#define _def_read_sensor
int read_sensor(struct inst_struct *i_s, struct sensor_struct *s_s, double *val_out)
{
    struct statvfs this_fs;

    if (strcmp(s_s->subtype, "disk_ssh") == 0)
    {
	sleep(2);
	return(read_remote(s_s, val_out));
    }

    if (statvfs(s_s->user1, &this_fs) == -1)
    {
	perror("Read FS Status");
   	return(1);
    }  
    
    *val_out = 100.0 * (this_fs.f_bavail) / (double)(this_fs.f_blocks);
    
    //log_out("%s, blocks: %d, avail: %d, free: %d, block size: %d \n", s_s->user1, this_fs.f_blocks, this_fs.f_bavail, this_fs.f_bfree, this_fs.f_frsize);

    sleep(2);
    return(0);
}


#include "main.h"
