/* Program for controlling and reading relays RL0 and RL1 on an Advantech ADAM-6060 over Modbus/TCP */
/* Cinyu Zhu, Hopkins, 2026 */
/*
 * Modbus map (ADAM-6000 User Manual Ed. 12, Appendix B, ADAM-6060/6066):
 *   DO (relay) value, channels 0-5 -> 0X addresses 00017-00022 (R/W)
 *   Write: function code 05 (Force Single Coil), FF00 = ON, 0000 = OFF
 *   Read:  function code 01 (Read Coil Status)
 *   libmodbus addresses are zero-based, so relay N -> address 16 + N.
 */

#include "SC_db_interface.h"
#include "SC_aux_fns.h"
#include "SC_sensor_interface.h"
#include "modbus.h"
#include <string.h>

#define INSTNAME "ADAM6060"

#define MAX_RELAY_CHANNELS 2    // only RL0 and RL1 are used (module has 6)
#define RELAY_BASE_ADDR    16   // 00017 in the manual = zero-based address 16

// These are modbus parameters:
#define SLAVE    0xFF
#define mod_port 502

modbus_param_t inst_dev;

#define _def_set_up_inst
int set_up_inst(struct inst_struct *i_s, struct sensor_struct *s_s_a)
{
    modbus_init_tcp(&inst_dev, i_s->dev_address, mod_port);

    if (modbus_connect(&inst_dev) == -1)
    {
        log_err("ERROR Connection failed\n");
        exit(1);
    }

    return(0);
}

#define _def_clean_up_inst
void clean_up_inst(struct inst_struct *i_s, struct sensor_struct *s_s_a)
{
    modbus_close(&inst_dev);
}

#define _def_read_sensor
int read_sensor(struct inst_struct *i_s, struct sensor_struct *s_s, double *val_out)
{
    uint8_t relay_val = 0;
    int     max_tries = 0;
    int     ret;

    if (strncmp(s_s->subtype, "relay", 5) == 0)
    {
        if (s_s->num < 0 || s_s->num >= MAX_RELAY_CHANNELS)
        {
            log_err("Relay channel %d is invalid. Must be between 0 and %d.\n", s_s->num, MAX_RELAY_CHANNELS - 1);
            return(1);
        }

        // Read one relay status bit with FC 01 (Read Coil Status)
        do
        {
            ret = read_coil_status(&inst_dev, SLAVE, RELAY_BASE_ADDR + s_s->num, 1, &relay_val);
            if (ret >= 1)
                break;

            msleep(100);
            max_tries++;
            if (max_tries > 10)
            {
                log_err("RL%d Modbus read failed (ret=%d)\n", s_s->num, ret);
                return(1);
            }
        }
        while (1);

        *val_out = (relay_val ? 1.0 : 0.0);
        return(0);
    }

    log_err("Wrong subtype for %s \n", s_s->name);
    return(1);
}

#define _def_set_sensor
int set_sensor(struct inst_struct *i_s, struct sensor_struct *s_s)
{
    uint8_t relay_val = 0;
    int     state;
    int     max_tries = 0;
    int     ret;

    if (strncmp(s_s->subtype, "relay", 5) == 0)  // open/close relay RL0 or RL1
    {
        if (s_s->num < 0 || s_s->num >= MAX_RELAY_CHANNELS)
        {
            log_err("Relay channel %d is invalid. Must be between 0 and %d.\n", s_s->num, MAX_RELAY_CHANNELS - 1);
            return(1);
        }

        // 0 = open (OFF), 1 = closed (ON)
        if ((int)s_s->new_set_val == 0)      state = 0;
        else if ((int)s_s->new_set_val == 1) state = 1;
        else
        {
            log_err("Invalid set value %f for %s. Must be 0 (open) or 1 (closed).\n", s_s->new_set_val, s_s->name);
            return(1);
        }

        // Write the relay with FC 05 (Force Single Coil)
        do
        {
            ret = force_single_coil(&inst_dev, SLAVE, RELAY_BASE_ADDR + s_s->num, state);
            if (ret >= 1)
                break;

            msleep(100);
            max_tries++;
            if (max_tries > 10)
            {
                log_err("RL%d Modbus write failed (ret=%d)\n", s_s->num, ret);
                return(1);
            }
        }
        while (1);

        msleep(200);

        // Read back the relay status to confirm the change
        max_tries = 0;
        do
        {
            ret = read_coil_status(&inst_dev, SLAVE, RELAY_BASE_ADDR + s_s->num, 1, &relay_val);
            if (ret >= 1)
                break;

            msleep(100);
            max_tries++;
            if (max_tries > 10)
            {
                log_err("RL%d Modbus read-back failed (ret=%d)\n", s_s->num, ret);
                return(1);
            }
        }
        while (1);

        if ((relay_val ? 1 : 0) != state)
        {
            log_err("RL%d set to %d but read back %d\n", s_s->num, state, relay_val ? 1 : 0);
            return(1);
        }
    }

    else       // Print an error if invalid subtype is entered
    {
        log_err("Wrong subtype for %s \n", s_s->name);
        return(1);
    }

    return(0);
}

#include "main.h"