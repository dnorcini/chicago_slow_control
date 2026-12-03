/* Program for reading / controlling an INFICON CDG025D2 capacitance diaphragm */
/* gauge over EtherCAT (IgH EtherLAB master, libethercat)                    */
/* Cinyu Zhu, Johns Hopkins, 2026                                            */
/*
 * Instrument config (SC web page):
 *   Runpath:        INFICON/INFICON
 *   Device address: EtherCAT slave position of the gauge (e.g. "0").
 *                   Empty -> 0.
 *   parm1:          EtherCAT master index (normally 0).
 *
 * Sensor subtypes (all values in the gauge's unit, 0xF840:01, see log):
 *   pressure   (read)      : 0x6000:11 Sensor Value                    (4.4.1)
 *                            fails (no value stored) while Reading Valid = 0,
 *                            because the gauge then reports its Safe State
 *                            value (0x4000:01, e.g. 0) instead of a pressure.
 *   SP1        (read/set)  : 0x800E:14 Trip Point 1 Low Trip Pt Limit  (4.5.3)
 *   SP1_state  (read)      : 0x600E:02 Trip Point 1 Status Low Trip    (4.4.5)
 *                            1 = pressure below SP1 (trip asserted)
 *   valid      (read)      : 0x6001:01 Reading Valid                   (4.4.2)
 *
 * Why process data (PDO) and not SDO for the inputs:
 *   The input objects 0x6000/0x6001/0x600E are only updated by the gauge in
 *   SAFEOP/OP (manual 3.3.1: "SAFEOP ... Input values available"). The IgH
 *   master leaves a slave in PREOP unless an application configures it and
 *   runs the cyclic exchange, so reading them by SDO in PREOP returns 0.
 *   This daemon therefore requests the master, configures the slave with its
 *   default PDO mapping, activates the master and runs a cyclic thread
 *   (CYCLE_NS) that keeps the gauge in OP. Configuration objects (unit, SP1,
 *   range) are still accessed by SDO, which works in any state.
 *
 * The `ethercat` CLI keeps working for upload/download/slaves while this
 * daemon runs, but `ethercat states` can no longer change the gauge state.
 *
 * NOTE: this daemon must run as root (/dev/EtherCAT0 is root-only),
 * which is the case when started via slow_start.sh.
 */

#include "SC_aux_fns.h"
#include "SC_db_interface.h"
#include "SC_sensor_interface.h"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <ecrt.h>

// Default instrument name
#define INSTNAME "INFICON"

/* ---- Object dictionary (manual tira68e1-c) ---- */
#define PRESSURE_IDX 0x6000 /* 4.4.1 Input Common CDG     */
#define PRESSURE_SUB 0x11   /*   REAL Sensor Value         */
#define STATUS_IDX 0x6001   /* 4.4.2 Input CDG            */
#define VALID_SUB 0x01      /*   BOOL Reading Valid        */

#define TP1_IN_IDX 0x600E   /* 4.4.5 Input Trip Point 1   */
#define TP1_LOW_STAT 0x02   /*   BOOL Status Low Trip      */

#define TP1_CFG_IDX 0x800E  /* 4.5.3 Config Trip Point 1  */
#define TP1_HIGH_EN 0x01    /*   BOOL High Trip Enable     */
#define TP1_LOW_EN 0x02     /*   BOOL Low Trip Enable      */
#define TP1_LOW_LIMIT 0x14  /*   REAL Low Trip Point Limit = SP1 */

#define INFO_IDX 0x9000     /* 4.6.1 Information Common CDG */
#define INFO_HI_INFO 0x02   /*   REAL Highest Informational Value */
#define INFO_LO_INFO 0x05   /*   REAL Lowest Informational Value  */

#define UNIT_IDX 0xF840     /* 4.7.16 Configure Device    */
#define UNIT_SUB 0x01       /*   UDINT Data Units          */

#define STORE_IDX 0x1010    /* 4.1 Store Parameters       */
#define STORE_SUB 0x01
#define STORE_MAGIC 0x65766173u /* "save" */

/* ---- cyclic exchange ---- */
#define CYCLE_NS 10000000L     /* 10 ms -> 100 Hz bus cycle               */
#define STALE_NS 1000000000L   /* PDO data older than 1 s is not used     */
#define OP_WAIT_MS 10000       /* how long set_up_inst waits for OP       */

static ec_master_t *master = NULL;
static ec_domain_t *domain = NULL;
static ec_slave_config_t *sconf = NULL;
static uint8_t *domain_pd = NULL;
static uint16_t slave_pos = 0;

/* PDO entry offsets in the domain; have_* = 0 if the entry is not mapped */
static unsigned int off_press, off_valid, off_tp1;
static unsigned int bit_valid, bit_tp1;
static int have_press = 0, have_valid = 0, have_tp1 = 0;

/* snapshot written by the cyclic thread, read by the main thread */
static pthread_t cyc_thread;
static int cyc_started = 0;
static volatile sig_atomic_t cyc_run = 0;
static pthread_mutex_t pd_lock = PTHREAD_MUTEX_INITIALIZER;
static struct {
  double pressure;
  int valid, tp1_low;
  int op;           /* slave config reports OP          */
  int al_state;     /* slave AL state (1/2/4/8)         */
  int wc_complete;  /* domain working counter complete   */
  struct timespec stamp; /* time of last good data       */
  int have_data;
} pd;

/* allowed SP1 range = gauge's informational range (0 = not known) */
static double sp1_min = 0.0, sp1_max = 0.0;

static const char *unit_name(uint32_t code) {
  switch (code) {
  case 0x00a10000:
    return "Torr";
  case 0xfd4e0000:
    return "mbar";
  case 0x00220000:
    return "Pa";
  default:
    return "unknown";
  }
}

static const char *al_name(int s) {
  switch (s) {
  case 1:
    return "INIT";
  case 2:
    return "PREOP";
  case 3:
    return "BOOT";
  case 4:
    return "SAFEOP";
  case 8:
    return "OP";
  default:
    return "unknown";
  }
}

/* ---- low-level SDO helpers ---- */
static int sdo_read(uint16_t idx, uint8_t sub, void *buf, size_t size) {
  size_t got = 0;
  uint32_t abort_code = 0;

  if (!master)
    return 1;

  memset(buf, 0, size);
  int ret = ecrt_master_sdo_upload(master, slave_pos, idx, sub, (uint8_t *)buf,
                                   size, &got, &abort_code);
  if (ret < 0) {
    log_err("[INFICON] SDO upload 0x%04X:%02X failed: %s (abort 0x%08X)\n",
            idx, sub, strerror(-ret), abort_code);
    return 1;
  }
  if (got != size) {
    log_err("[INFICON] SDO upload 0x%04X:%02X: got %zu bytes, expected %zu\n",
            idx, sub, got, size);
    return 1;
  }
  return 0;
}

static int sdo_write(uint16_t idx, uint8_t sub, const void *buf, size_t size) {
  uint32_t abort_code = 0;

  if (!master)
    return 1;

  int ret = ecrt_master_sdo_download(master, slave_pos, idx, sub,
                                     (const uint8_t *)buf, size, &abort_code);
  if (ret < 0) {
    log_err("[INFICON] SDO download 0x%04X:%02X failed: %s (abort 0x%08X)\n",
            idx, sub, strerror(-ret), abort_code);
    return 1;
  }
  return 0;
}

/* EtherCAT is little-endian, as is x86, so raw copies are fine here. */
static int read_float(uint16_t idx, uint8_t sub, double *out) {
  float f;
  if (sdo_read(idx, sub, &f, sizeof(f)))
    return 1;
  *out = (double)f;
  return 0;
}

static int write_float(uint16_t idx, uint8_t sub, double val) {
  float f = (float)val;
  return sdo_write(idx, sub, &f, sizeof(f));
}

static int read_bool(uint16_t idx, uint8_t sub, double *out) {
  uint8_t b;
  if (sdo_read(idx, sub, &b, sizeof(b)))
    return 1;
  *out = (double)(b & 0x01);
  return 0;
}

/* ---- cyclic thread ---- */
static void ts_add_ns(struct timespec *t, long ns) {
  t->tv_nsec += ns;
  while (t->tv_nsec >= 1000000000L) {
    t->tv_nsec -= 1000000000L;
    t->tv_sec++;
  }
}

static long ts_diff_ns(const struct timespec *a, const struct timespec *b) {
  return (a->tv_sec - b->tv_sec) * 1000000000L + (a->tv_nsec - b->tv_nsec);
}

static void *cyclic_task(void *arg) {
  struct timespec next;
  ec_domain_state_t ds;
  ec_slave_config_state_t ss;
  sigset_t all;

  (void)arg;
  /* signals are handled by the main thread only */
  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, NULL);

  clock_gettime(CLOCK_MONOTONIC, &next);
  while (cyc_run) {
    ecrt_master_receive(master);
    ecrt_domain_process(domain);
    ecrt_domain_state(domain, &ds);
    ecrt_slave_config_state(sconf, &ss);

    pthread_mutex_lock(&pd_lock);
    pd.op = ss.operational;
    pd.al_state = ss.al_state;
    pd.wc_complete = (ds.wc_state == EC_WC_COMPLETE);
    if (pd.op && pd.wc_complete) {
      if (have_press)
        pd.pressure = (double)EC_READ_REAL(domain_pd + off_press);
      if (have_valid)
        pd.valid = EC_READ_BIT(domain_pd + off_valid, bit_valid);
      if (have_tp1)
        pd.tp1_low = EC_READ_BIT(domain_pd + off_tp1, bit_tp1);
      clock_gettime(CLOCK_MONOTONIC, &pd.stamp);
      pd.have_data = 1;
    }
    pthread_mutex_unlock(&pd_lock);

    ecrt_domain_queue(domain);
    ecrt_master_send(master);

    ts_add_ns(&next, CYCLE_NS);
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
  }
  return NULL;
}

/* Copy the latest PDO snapshot. Returns 0 if it is fresh and from OP. */
static int get_pd(double *pressure, int *valid, int *tp1_low) {
  static int last_ok = -1, last_al = -1;
  struct timespec now;
  int ok, al, wc;

  clock_gettime(CLOCK_MONOTONIC, &now);
  pthread_mutex_lock(&pd_lock);
  ok = pd.have_data && pd.op && pd.wc_complete &&
       ts_diff_ns(&now, &pd.stamp) < STALE_NS;
  al = pd.al_state;
  wc = pd.wc_complete;
  if (pressure)
    *pressure = pd.pressure;
  if (valid)
    *valid = pd.valid;
  if (tp1_low)
    *tp1_low = pd.tp1_low;
  pthread_mutex_unlock(&pd_lock);

  /* log only on changes to keep the log readable */
  if (ok != last_ok || al != last_al) {
    if (ok)
      log_err("[INFICON] Process data OK, slave in %s\n", al_name(al));
    else
      log_err("[INFICON] No process data: slave in %s (0x%X), working "
              "counter %s\n",
              al_name(al), al, wc ? "complete" : "incomplete");
    last_ok = ok;
    last_al = al;
  }
  return ok ? 0 : 1;
}

static void shutdown_master(void) {
  if (cyc_started) {
    cyc_run = 0;
    pthread_join(cyc_thread, NULL);
    cyc_started = 0;
  }
  if (master) {
    ecrt_release_master(master); /* also deactivates */
    master = NULL;
  }
  domain = NULL;
  sconf = NULL;
  domain_pd = NULL;
  have_press = have_valid = have_tp1 = 0;
}

/* register one PDO entry; bit != NULL for BOOL entries */
static int reg_entry(uint16_t idx, uint8_t sub, unsigned int *off,
                     unsigned int *bit, const char *name) {
  int ret = ecrt_slave_config_reg_pdo_entry(sconf, idx, sub, domain, bit);
  if (ret < 0) {
    log_err("[INFICON] PDO entry 0x%04X:%02X (%s) is not in the gauge's PDO "
            "mapping (check `ethercat pdos -p %u`)\n",
            idx, sub, name, slave_pos);
    return 0;
  }
  *off = (unsigned int)ret;
  return 1;
}

/* ---- slow control hooks ---- */
#define _def_set_up_inst
int set_up_inst(struct inst_struct *i_s, struct sensor_struct *s_s_a) {
  unsigned int master_idx = (unsigned int)i_s->parm1;
  uint32_t unit = 0;
  double hi_en = -1, lo_en = -1, sp1 = 0;
  ec_slave_info_t info;
  int waited;

  if (strlen(i_s->dev_address) > 0)
    slave_pos = (uint16_t)strtoul(i_s->dev_address, NULL, 0);
  else
    slave_pos = 0;

  /* Request (reserve) the master: needed to configure the slave and bring it
   * to OP. The `ethercat` CLI can still do SDO up/downloads meanwhile. */
  master = ecrt_request_master(master_idx);
  if (!master) {
    log_err("[INFICON] Cannot request EtherCAT master %u (running as root? "
            "another application using it?)\n",
            master_idx);
    return 1;
  }

  if (ecrt_master_get_slave(master, slave_pos, &info)) {
    log_err("[INFICON] No slave at position %u\n", slave_pos);
    shutdown_master();
    return 1;
  }

  /* configuration read by SDO (works in PREOP, before activation) */
  if (sdo_read(UNIT_IDX, UNIT_SUB, &unit, sizeof(unit))) {
    log_err("[INFICON] Cannot talk to slave %u\n", slave_pos);
    shutdown_master();
    return 1;
  }

  /* informational range -> sanity limits for SP1 (not fatal if missing) */
  if (read_float(INFO_IDX, INFO_LO_INFO, &sp1_min) ||
      read_float(INFO_IDX, INFO_HI_INFO, &sp1_max) || sp1_max <= sp1_min)
    sp1_min = sp1_max = 0.0;

  read_bool(TP1_CFG_IDX, TP1_HIGH_EN, &hi_en);
  read_bool(TP1_CFG_IDX, TP1_LOW_EN, &lo_en);
  read_float(TP1_CFG_IDX, TP1_LOW_LIMIT, &sp1);

  /* process data: default PDO mapping of the gauge */
  domain = ecrt_master_create_domain(master);
  if (!domain) {
    log_err("[INFICON] Cannot create domain\n");
    shutdown_master();
    return 1;
  }
  sconf = ecrt_master_slave_config(master, 0, slave_pos, info.vendor_id,
                                   info.product_code);
  if (!sconf) {
    log_err("[INFICON] Cannot create slave config (vendor 0x%08X, product "
            "0x%08X)\n",
            info.vendor_id, info.product_code);
    shutdown_master();
    return 1;
  }
  have_press = reg_entry(PRESSURE_IDX, PRESSURE_SUB, &off_press, NULL,
                         "Sensor Value");
  have_valid =
      reg_entry(STATUS_IDX, VALID_SUB, &off_valid, &bit_valid, "Reading Valid");
  have_tp1 =
      reg_entry(TP1_IN_IDX, TP1_LOW_STAT, &off_tp1, &bit_tp1, "TP1 Low Trip");
  if (!have_press || !have_valid) {
    log_err("[INFICON] Pressure / Reading Valid not available as process "
            "data, cannot read pressure\n");
    shutdown_master();
    return 1;
  }

  if (ecrt_master_activate(master)) {
    log_err("[INFICON] Cannot activate master\n");
    shutdown_master();
    return 1;
  }
  domain_pd = ecrt_domain_data(domain);
  if (!domain_pd) {
    log_err("[INFICON] Cannot get domain data\n");
    shutdown_master();
    return 1;
  }

  memset(&pd, 0, sizeof(pd));
  cyc_run = 1;
  if (pthread_create(&cyc_thread, NULL, cyclic_task, NULL)) {
    log_err("[INFICON] Cannot start cyclic thread\n");
    cyc_run = 0;
    shutdown_master();
    return 1;
  }
  cyc_started = 1;

  log_err("[INFICON] Connected: master %u, slave %u (%s, vendor 0x%08X, "
          "product 0x%08X), unit 0x%08X (%s), range %g..%g\n",
          master_idx, slave_pos, info.name, info.vendor_id, info.product_code,
          unit, unit_name(unit), sp1_min, sp1_max);
  log_err("[INFICON] Trip Point 1: high enable=%g, low enable=%g, "
          "SP1 (low limit)=%g %s\n",
          hi_en, lo_en, sp1, unit_name(unit));
  if (lo_en == 0)
    log_err("[INFICON] WARNING: Trip Point 1 Low Trip is disabled "
            "(0x800E:02 = 0); SP1 value has no effect.\n");

  /* wait for OP (not fatal: reads simply fail until it gets there) */
  for (waited = 0; waited < OP_WAIT_MS; waited += 100) {
    if (get_pd(NULL, NULL, NULL) == 0)
      break;
    msleep(100);
  }
  if (waited >= OP_WAIT_MS)
    log_err("[INFICON] WARNING: slave not in OP after %d ms\n", OP_WAIT_MS);
  return 0;
}

#define _def_clean_up_inst
void clean_up_inst(struct inst_struct *i_s, struct sensor_struct *s_s_a) {
  shutdown_master();
}

#define _def_read_sensor
int read_sensor(struct inst_struct *i_s, struct sensor_struct *s_s,
                double *val_out) {
  static int last_valid = -1;
  double p;
  int valid, tp1;

  if (strcmp(s_s->subtype, "SP1") == 0)
    return read_float(TP1_CFG_IDX, TP1_LOW_LIMIT, val_out);

  if (strcmp(s_s->subtype, "pressure") == 0) {
    if (get_pd(&p, &valid, NULL))
      return 1;
    if (valid != last_valid) {
      if (!valid)
        log_err("[INFICON] Reading Valid = 0 (out of measurement range or "
                "not ready): pressure not stored\n");
      else if (last_valid == 0)
        log_err("[INFICON] Reading Valid = 1 again\n");
      last_valid = valid;
    }
    if (!valid)
      return 1;
    *val_out = p;
    return 0;
  }

  if (strcmp(s_s->subtype, "valid") == 0) {
    if (get_pd(NULL, &valid, NULL))
      return 1;
    *val_out = valid;
    return 0;
  }

  if (strcmp(s_s->subtype, "SP1_state") == 0) {
    if (have_tp1) {
      if (get_pd(NULL, NULL, &tp1))
        return 1;
      *val_out = tp1;
      return 0;
    }
    return read_bool(TP1_IN_IDX, TP1_LOW_STAT, val_out);
  }

  log_err("[INFICON] Unsupported sensor subtype for read: %s\n", s_s->subtype);
  return 1;
}

#define _def_set_sensor
int set_sensor(struct inst_struct *i_s, struct sensor_struct *s_s) {
  if (strcmp(s_s->subtype, "SP1") == 0) {
    double val = s_s->new_set_val, check;
    uint32_t store = STORE_MAGIC;

    if (val <= 0 ||
        (sp1_max > sp1_min && (val < sp1_min || val > sp1_max))) {
      log_err("[INFICON] Refusing SP1 = %g (allowed %g..%g)\n", val, sp1_min,
              sp1_max);
      return 1;
    }
    if (write_float(TP1_CFG_IDX, TP1_LOW_LIMIT, val))
      return 1;

    /* read back to confirm the gauge accepted it */
    msleep(100);
    if (read_float(TP1_CFG_IDX, TP1_LOW_LIMIT, &check))
      return 1;
    if (fabs(check - val) > 1e-4 * fabs(val)) {
      log_err("[INFICON] SP1 readback %g != requested %g\n", check, val);
      return 1;
    }

    /* save to non-volatile memory so SP1 survives a power cycle
     * (0x1010:01 <- "save"). Not fatal: the new value is already active. */
    if (sdo_write(STORE_IDX, STORE_SUB, &store, sizeof(store)))
      log_err("[INFICON] SP1 set to %g but storing to EEPROM failed\n", val);
    return 0;
  }

  log_err("[INFICON] Unsupported sensor subtype for set: %s\n", s_s->subtype);
  return 1;
}

#include "main.h"
