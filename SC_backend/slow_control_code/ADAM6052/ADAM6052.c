/* Program for reading digital inputs on an Advantech ADAM-6052D over Modbus/TCP */
/* Cinyu Zhu, Hopkins, 2026 */
/*
 * Modbus map (ADAM-6000 User Manual Ed. 12, Appendix B.2.7, ADAM-6052):
 *   DI value, channels 0-7  -> 0X addresses 00001-00008 (read only)
 *   Read with function code 02 (Read Input Status), manual section 7.3.2.
 *   libmodbus addresses are zero-based, so channel N -> start address N.
 */

#include "SC_db_interface_raw.h"
#include "SC_aux_fns.h"
#include "SC_sensor_interface.h"
#include "modbus.h"
#include <string.h>

#define INSTNAME "ADAM6052"

#define MAX_DI_CHANNELS 8
#define DI_BASE_ADDR    0   // 00001 in the manual = zero-based address 0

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
    uint8_t di_val = 0;
    int     max_tries = 0;
    int     ret;

    if (strncmp(s_s->subtype, "di", 2) == 0)
    {
        if (s_s->num < 0 || s_s->num >= MAX_DI_CHANNELS)
        {
            log_err("DI channel %d is invalid. Must be between 0 and %d.\n", s_s->num, MAX_DI_CHANNELS - 1);
            return(1);
        }

        // Read one DI bit with FC 02 (Read Input Status)
        do
        {
            ret = read_input_status(&inst_dev, SLAVE, DI_BASE_ADDR + s_s->num, 1, &di_val);
            if (ret >= 1)
                break;

            msleep(100);
            max_tries++;
            if (max_tries > 10)
            {
                log_err("DI-%d Modbus read failed (ret=%d)\n", s_s->num, ret);
                return(1);
            }
        }
        while (1);

        *val_out = (di_val ? 1.0 : 0.0);
        return(0);
    }

    log_err("Unsupported sensor subtype: %s\n", s_s->subtype);
    return(1);
}

#include "main.h"