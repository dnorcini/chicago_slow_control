/* This is a library for the sensor structures fns. */
/* James Nikkel */
/* james.nikkel@yale.edu */
/* Copyright 2007, 2010 */
/* James public licence. */

#include "SC_sensor_interface.h"
#include "SC_aux_fns.h"

/* ---- read-failure bookkeeping ----------------------------------------------
 * A sensor that cannot be read is reported once ("could not be read") and
 * once more when it recovers ("can be read again"), instead of on every loop
 * pass.  While it is failing it is retried with fewer retries and a growing
 * pause (update_period, doubling, capped).
 * The state lives here, not in struct sensor_struct, so the struct layout,
 * the .sens cache files and the daemon binaries stay unchanged.
 * One daemon = one process = one table, indexed like s_s_a[i] in sensor_loop().
 */
#define READ_FAIL_REMIND_PERIOD  0     /* s between "still unreadable" lines; 0 = never */
#define READ_FAIL_RETRIES_DOWN   1     /* retries per attempt once a sensor is failing  */
#define READ_FAIL_MAX_BACKOFF    300   /* s, longest pause between attempts             */
#define MAX_TRACKED_SENSORS      256

struct read_fail_state {
  long   fails;        /* consecutive failed attempts (after retries) */
  time_t since;        /* time of the first failure                   */
  time_t last_report;  /* time of the last message written            */
  time_t next_try;     /* do not try again before this time           */
};
static struct read_fail_state rf_state[MAX_TRACKED_SENSORS];

static void log_read_msg(struct sensor_struct *s_s, const char *text)
{
  struct sys_message_struct m;
  sprintf(m.ip_address, " ");
  sprintf(m.subsys, "%s", s_s->type);
  snprintf(m.msgs, sizeof(m.msgs), "%s", text);
  sprintf(m.type, "Error");
  m.is_error = 0;
  insert_mysql_system_message(&m);
}

/* number of retries to use for sensor i */
static int read_retries(int i, int normal_retries)
{
  if (i >= 0 && i < MAX_TRACKED_SENSORS && rf_state[i].fails > 0)
    return(READ_FAIL_RETRIES_DOWN);
  return(normal_retries);
}

/* true while a failing sensor should be skipped this pass */
static int read_backing_off(int i)
{
  return(i >= 0 && i < MAX_TRACKED_SENSORS &&
	 rf_state[i].fails > 0 && time(NULL) < rf_state[i].next_try);
}

/* call when read_sensor() still fails after the retries */
static void read_failed(int i, struct sensor_struct *s_s)
{
  struct read_fail_state *f;
  time_t now = time(NULL);
  char   buf[256], since[32];
  long   wait, period;

  if (i < 0 || i >= MAX_TRACKED_SENSORS)  /* untracked: old behaviour, log every time */
    {
      snprintf(buf, sizeof(buf), "Sensor %s could not be read.", s_s->name);
      log_read_msg(s_s, buf);
      return;
    }
  f = &rf_state[i];

  if (f->fails == 0)
    {
      f->since = now;
      f->last_report = now;
      snprintf(buf, sizeof(buf), "Sensor %s could not be read.", s_s->name);
      log_read_msg(s_s, buf);
    }
  else if (READ_FAIL_REMIND_PERIOD > 0 && now - f->last_report >= READ_FAIL_REMIND_PERIOD)
    {
      strftime(since, sizeof(since), "%Y-%m-%d %H:%M", localtime(&f->since));
      snprintf(buf, sizeof(buf), "Sensor %s still unreadable: %ld failed attempts since %s.",
	       s_s->name, f->fails + 1, since);
      log_read_msg(s_s, buf);
      f->last_report = now;
    }
  f->fails++;

  /* pause: update_period, doubling each failure, capped; never shorter than update_period */
  period = (s_s->update_period > 0) ? s_s->update_period : 10;
  wait = period;
  if (f->fails > 1)
    wait = (f->fails < 16) ? period << (f->fails - 1) : READ_FAIL_MAX_BACKOFF;
  if (wait > READ_FAIL_MAX_BACKOFF)
    wait = READ_FAIL_MAX_BACKOFF;
  if (wait < period)
    wait = period;
  f->next_try = now + wait;
  s_s->next_update_time = f->next_try;   /* the non-scalar branches are gated on this */
}

/* call after a successful read */
static void read_ok(int i, struct sensor_struct *s_s)
{
  struct read_fail_state *f;
  char   buf[256], since[32];

  if (i < 0 || i >= MAX_TRACKED_SENSORS)
    return;
  f = &rf_state[i];
  if (f->fails > 0)
    {
      strftime(since, sizeof(since), "%Y-%m-%d %H:%M", localtime(&f->since));
      snprintf(buf, sizeof(buf), "Sensor %s can be read again (unreadable since %s, %ld failed attempts).",
	       s_s->name, since, f->fails);
      log_read_msg(s_s, buf);
    }
  memset(f, 0, sizeof(*f));
}


int inc_index(int idx)
{
    ////////    increment indices using fixed rollover value
    idx++;
    if (idx == NUM_SAVED_VALS)
	idx = 0; 
    return(idx);
}

int dec_index(int idx)
{
    ////////    decrement indices using fixed rollover value
    if (idx == 0)
	idx = NUM_SAVED_VALS; 
    idx--;
    return(idx);
}


void init_sensor_struct(struct sensor_struct *s_s)
{
    int i;
    
    s_s->last_update_time = time(NULL) + 5;
    s_s->next_update_time = time(NULL) + s_s->update_period + 5;
    s_s->last_set_time = time(NULL);

    for (i=0; i<NUM_SAVED_VALS; i++)
    {
	s_s->times[i] = 0;
	s_s->vals[i]  = 0;
    }
    s_s->index = -1;
    s_s->rate = 0;
    s_s->avg = 0;
    s_s->min_val = DBL_MAX;
    s_s->max_val = DBL_MIN;

    // Zeroed so that a settable sensor whose sc_sens_<name> history table has no rows yet
    // (e.g. brand new sensor, never set through the web interface) can't hand set_sensor()
    // an uninitialized/garbage value if a future caller ever skips the read_mysql_sensor_data() check.
    s_s->new_set_time = 0;
    s_s->new_set_val = 0;

    s_s->data_type = SCALAR_DATA;  // by default set data type to scalar for insertion into db.

    s_s->inst_dev = 0;

    // make sure that the directory the temporary data is stored in
    // exists
    mkdir(TEMP_DATA_DIR, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH);
}


void add_val_sensor_struct(struct sensor_struct *s_s, time_t time, double val)
{
    //  add new time and value pair to the sensor structure

    s_s->index = inc_index(s_s->index);     // index refers to last data writen to the structure
    s_s->times[s_s->index] = time;
    s_s->vals[s_s->index]  = val;
    
    s_s->min_val = min_double(s_s->vals, NUM_SAVED_VALS);
    s_s->max_val = max_double(s_s->vals, NUM_SAVED_VALS);
}


void avg_n_vals_sensor_struct(struct sensor_struct *s_s, int last_n, int disc_high_n, int disc_low_n)
{
    // Process the sensor structure to calculate the average and rate for the
    // last 'last_n' elements.  Set last_n to <= 0 to avgerage all values.
    
    int i;
    int val_index;       // running index of the average calculation
    int real_n = 0;      // actual number of averages
    double avg_val = 0;
    
    if ((last_n > NUM_SAVED_VALS) || (last_n <= 0))
	last_n = NUM_SAVED_VALS;
    
    val_index = s_s->index;
    for (i=0; i < last_n; i++)
    {
	if (s_s->times[val_index] > 0)
	{
	    if ((s_s->vals[val_index] == s_s->max_val) && (disc_high_n > 0))  // discard high value (only once!)
	    {
		val_index = dec_index(val_index);
		disc_high_n--;
	    }
	    else if ((s_s->vals[val_index] == s_s->min_val) && (disc_low_n > 0)) // discard low value (only once!)
	    {
		val_index = dec_index(val_index);
		disc_low_n--;
	    }
	    else
	    {
		avg_val += s_s->vals[val_index];
		real_n++;
		val_index = dec_index(val_index);
	    }
	}
	else
	    break;
    }
    if (real_n > 0)
    {
	avg_val/=real_n;
	s_s->avg = avg_val;
    }
    else
    {
	s_s->avg = s_s->vals[s_s->index];	
    }
}

void avg_vals_sensor_struct(struct sensor_struct *s_s, int disc_high_n, int disc_low_n)
{
    // Process the sensor structure to calculate the average and rate for the
    // last set of elements since 'last_ut'. 
    
    int i;
    int val_index = s_s->index;       // running index of the average calculation
    int real_n = 0;                   // actual number of averages
    double avg_val = 0;
    
    for (i=0; i < NUM_SAVED_VALS; i++)
    {
	if (s_s->times[val_index] > s_s->last_update_time)
	{
	    if ((s_s->vals[val_index] == s_s->max_val) && (disc_high_n > 0))  // discard high value (only once!)
	    {
		val_index = dec_index(val_index);
		disc_high_n--;
	    }
	    else if ((s_s->vals[val_index] == s_s->min_val) && (disc_low_n > 0)) // discard low value (only once!)
	    {
		val_index = dec_index(val_index);
		disc_low_n--;
	    }
	    else
	    {
		avg_val += s_s->vals[val_index];
		val_index = dec_index(val_index);
		real_n++;
	    }
	}
	else
	    break;
    }
    if (real_n > 0)
    {
	avg_val/=real_n;
	s_s->avg = avg_val;
    }
    else
	s_s->avg = s_s->vals[s_s->index];	
}

void diff_vals_sensor_struct(struct sensor_struct *s_s, int disc_high_n, int disc_low_n)
{
    // Process the sensor structure to calculate the average and rate for the
    // last set of elements since 'last_ut'. 
    
    int i;
    int val_index = s_s->index;   // running index of the slope calculation
    int real_n    = 0;            // actual number of averages
    double sumx     = 0.0;
    double sumy     = 0.0;
    double sumx2    = 0.0;
    double sumy2    = 0.0;
    double sumxy    = 0.0;
    double sxx;
    double sxy;
    double slope;
    time_t cur_time = time(NULL);  // need to subtract this off to keep from rounding to oblivion.
    double x;
    double y;

    for (i=0; i < NUM_SAVED_VALS; i++)
    {
	if (s_s->times[val_index] > s_s->last_update_time)
	{
	    if ((s_s->vals[val_index] == s_s->max_val) && (disc_high_n > 0))  // discard high value (only disc_high_n times!)
	    {
		val_index = dec_index(val_index);
		disc_high_n--;
	    }
	    else if ((s_s->vals[val_index] == s_s->min_val) && (disc_low_n > 0)) // discard low value (only disc_low_n times!)
	    {
		val_index = dec_index(val_index);
		disc_low_n--;
	    }
	    else
	    {
		x = (double)(s_s->times[val_index]-cur_time);
		y = s_s->vals[val_index];
		
		sumx += x;
		sumy += y;
		sumx2 += x * x;
		sumy2 += y * y;
		sumxy += x * y;

		real_n++;
		val_index = dec_index(val_index);
	    }
	}
	else
	    break;
    }
    if (real_n > 1)
    {
	sxx = sumx2 - (sumx * sumx / real_n);
	sxy = sumxy - (sumx * sumy / real_n);
	    
	if (sxx != 0)
	    slope = sxy / sxx;
	else
	    slope = 0;
	s_s->rate = slope;
    }
    else                               /// if all else fails, take last 2 points for slope
    {
	val_index = s_s->index;
	sumx        = 0.0;
	sumy        = 0.0;
	sumx2       = 0.0;
	sumy2       = 0.0;
	sumxy       = 0.0;
	real_n    = 0;
	for (i=0; i < 2; i++)
	{      
	    x = (double)(s_s->times[val_index]-cur_time);
	    y = s_s->vals[val_index];
	    
	    sumx += x;
	    sumy += y;
	    sumx2 += x * x;
	    sumy2 += y * y;
	    sumxy += x * y;
	    
	    real_n++;
	    val_index = dec_index(val_index);
	}
	sxx = sumx2 - (sumx * sumx / real_n);
	sxy = sumxy - (sumx * sumy / real_n);
	
	if (sxx != 0)
	    slope = sxy / sxx;
	else
	    slope = 0;
	s_s->rate = slope;
    }
}

void write_temporary_sensor_data(struct sensor_struct *s_s)
{
    FILE *file_des;
    char file_name[256];
    int  val_index = s_s->index;  // running index
    int  i;
    
    sprintf(file_name, "%s/%s", TEMP_DATA_DIR, s_s->name);
    if ((file_des = fopen(file_name, "w")) == NULL)
    {
	log_err("Unable to open temp file: %s \n", file_name);
	return;
    }
    fprintf(file_des, "# %s:%s (%s) || Rate: %e (%s/sec) \n",  
	    s_s->name, s_s->description, s_s->units, s_s->rate, s_s->units);
    
    for (i=0; i < NUM_TEMP_VALS; i++)
    {
	val_index = dec_index(val_index);
    }
    for (i=0; i < NUM_TEMP_VALS; i++)
    {
      fprintf(file_des, "%lu, %e \n",  (unsigned long)s_s->times[val_index], s_s->vals[val_index]);
	val_index = inc_index(val_index);
    }
    fclose(file_des);
}

void sensor_loop(struct inst_struct *i_s, struct sensor_struct *s_s_a)
{
  // This goes in the while loop for each interface.
  // simply loops over the  sensors, reads them out and fills up
  // the structure, then reports values to the database when the time is up.
  // requires that the function:
  //    int read_sensor(struct inst_struct *i_s, struct sensor_struct *s_s, double *val_out);
  // and
  //    int set_sensor(struct inst_struct *i_s, struct sensor_struct *s_s);
  // be defined to read out and control the instrument.
  
  struct sensor_struct *this_sensor_struc;
  struct sys_message_struct this_sys_message_struc;
  int i, j;
  double sensor_value = 0;
  double rate_place_holder;
  int max_retries = 5;
  int sens_errors = 0;
  int n_tried = 0;         // sensors that were not skipped because of read back-off
  int n_backing_off = 0;   // sensors skipped because they are failing and not due yet
  
  for(i=0; i < i_s->num_active_sensors; i++)
    {
      this_sensor_struc = &s_s_a[i];
      if (!(is_null(this_sensor_struc->name)))  
	{
	  ///////////////////////////////////////////////////////////////////////// change setpoint
	  if (this_sensor_struc->settable)
	    {
	      // If the sensor's sc_sens_<name> history table has no rows yet (e.g. a brand new
	      // sensor that has never been set through the web interface), read_mysql_sensor_data()
	      // fails and leaves new_set_time/new_set_val untouched. Skip the setpoint check
	      // entirely in that case instead of acting on a stale/uninitialized value.
	      if (read_mysql_sensor_data(this_sensor_struc->name, &this_sensor_struc->new_set_time,
					 &this_sensor_struc->new_set_val, &rate_place_holder) == 0 &&
		  this_sensor_struc->new_set_time > this_sensor_struc->last_set_time)
		{
		  this_sensor_struc->last_set_time = this_sensor_struc->new_set_time;

		  j = 0;
		  while ( (sens_errors = set_sensor(i_s, this_sensor_struc)) != 0 )
		    {
		      j++;
		      if (j > max_retries)
			{
			  sprintf(this_sys_message_struc.ip_address, " ");
			  sprintf(this_sys_message_struc.subsys, "%s", this_sensor_struc->type);
			  sprintf(this_sys_message_struc.msgs, "New setpoint: %s = %e could not be set.",
				  this_sensor_struc->name , this_sensor_struc->new_set_val);
			  sprintf(this_sys_message_struc.type, "Setpoint");
			  this_sys_message_struc.is_error = 1;
			  insert_mysql_system_message(&this_sys_message_struc);
			  break;
			}
		      msleep(2000);
		    }
		  if (sens_errors == 0)
		    {
		      sprintf(this_sys_message_struc.ip_address, " ");
		      sprintf(this_sys_message_struc.subsys, "%s", this_sensor_struc->type);
		      sprintf(this_sys_message_struc.msgs, "New setpoint: %s = %e.",
			      this_sensor_struc->name , this_sensor_struc->new_set_val);
		      sprintf(this_sys_message_struc.type, "Setpoint");
		      this_sys_message_struc.is_error = 0;
		      insert_mysql_system_message(&this_sys_message_struc);
		    }
		}
	    }
	  ////////////////////////////////////////////////////////////// read data and insert into db
	  else if (this_sensor_struc->data_type == SCALAR_DATA)            
	    {
	      if (read_backing_off(i))   // failing and not due yet: skip this pass
		{
		  n_backing_off++;
		  msleep(100);
		  continue;
		}
	      j = 0;
	      while ( (sens_errors = read_sensor(i_s, this_sensor_struc, &sensor_value)) != 0 )
		{
		  j++;
		  if (j > read_retries(i, max_retries))
		    {
		      read_failed(i, this_sensor_struc);
		      break;
		    }
		  msleep(2000);
		}
	      if (sens_errors == 0)
		{
		  read_ok(i, this_sensor_struc);
		  add_val_sensor_struct(this_sensor_struc, time(NULL), sensor_value);
		  write_temporary_sensor_data(this_sensor_struc);
		  if (this_sensor_struc->next_update_time <= time(NULL))
		    {
		      avg_vals_sensor_struct(this_sensor_struc, NUM_DISC_HIGH, NUM_DISC_LOW);
		      diff_vals_sensor_struct(this_sensor_struc, NUM_DISC_HIGH, NUM_DISC_LOW);
		      insert_mysql_sensor_data(this_sensor_struc->name, time(NULL), 
					       this_sensor_struc->avg, this_sensor_struc->rate);
		      read_mysql_sensor_refresh_time(this_sensor_struc);
		      this_sensor_struc->last_update_time = time(NULL);
		      this_sensor_struc->next_update_time = time(NULL) + this_sensor_struc->update_period;
		    }
		}
	    }
	  //////////////////////////////////////////////////////////////  read and insert data only once every update time; don't do the averaging
	  else if (this_sensor_struc->data_type == DONT_AVERAGE_DATA)            
	    {
	      if (this_sensor_struc->next_update_time <= time(NULL))
		{
		  j = 0;
		  while ( (sens_errors = read_sensor(i_s, this_sensor_struc, &sensor_value)) != 0 )
		    {
		      j++;
		      if (j > read_retries(i, max_retries))
			{
			  read_failed(i, this_sensor_struc);
			  break;
			}
		      msleep(1000);
		    }
		  if (sens_errors == 0)
		    {
		      read_ok(i, this_sensor_struc);
		      add_val_sensor_struct(this_sensor_struc, time(NULL), sensor_value);
		      write_temporary_sensor_data(this_sensor_struc);
		      diff_vals_sensor_struct(this_sensor_struc, 0, 0);
		      insert_mysql_sensor_data(this_sensor_struc->name, time(NULL), 
					       sensor_value, this_sensor_struc->rate);
		      read_mysql_sensor_refresh_time(this_sensor_struc);
		      this_sensor_struc->last_update_time = time(NULL);
		      this_sensor_struc->next_update_time = time(NULL) + this_sensor_struc->update_period;
		    }
		}
	    }
	  //////////////////////////////////////////////////////////////// read data and let read_sensor() insert data
	  else if (this_sensor_struc->data_type == ARRAY_DATA)           
	    {
	      if (this_sensor_struc->next_update_time <= time(NULL))
		{
		  j = 0;
		  while ((sens_errors = read_sensor(i_s, this_sensor_struc, &sensor_value)) != 0)
		    {
		      j++;
		      if (j > read_retries(i, max_retries))
			{
			  read_failed(i, this_sensor_struc);
			  break;
			}
		      msleep(500);
		    }
		  if (sens_errors == 0)
		    {
		      read_ok(i, this_sensor_struc);
		      add_val_sensor_struct(this_sensor_struc, time(NULL), sensor_value);
		      write_temporary_sensor_data(this_sensor_struc);
		      avg_vals_sensor_struct(this_sensor_struc, NUM_DISC_HIGH, NUM_DISC_LOW);
		      diff_vals_sensor_struct(this_sensor_struc, NUM_DISC_HIGH, NUM_DISC_LOW);
		      read_mysql_sensor_refresh_time(this_sensor_struc);
		      this_sensor_struc->last_update_time = time(NULL);
		      this_sensor_struc->next_update_time = time(NULL) + this_sensor_struc->update_period;
		    }
		}
	      msleep(500);
	    }
	  //////////////////////////////////////////////////////////////// let read_sensor() take care of inserting and calculating slope
	  else if (this_sensor_struc->data_type == DONT_AVERAGE_DATA_OR_INSERT)           
	    {
	      if (this_sensor_struc->next_update_time <= time(NULL))
		{
		  j = 0;
		  while ((sens_errors = read_sensor(i_s, this_sensor_struc, &sensor_value)) != 0)
		    {
		      j++;
		      if (j > read_retries(i, max_retries))
			{
			  read_failed(i, this_sensor_struc);
			  break;
			}
		      msleep(500);
		    }
		  if (sens_errors == 0)
		    {
		      read_ok(i, this_sensor_struc);
		      //add_val_sensor_struct(this_sensor_struc, time(NULL), sensor_value);
		      //write_temporary_sensor_data(this_sensor_struc);
		      //avg_vals_sensor_struct(this_sensor_struc, NUM_DISC_HIGH, NUM_DISC_LOW);
		      //diff_vals_sensor_struct(this_sensor_struc, NUM_DISC_HIGH, NUM_DISC_LOW);
		      read_mysql_sensor_refresh_time(this_sensor_struc);
		      this_sensor_struc->last_update_time = time(NULL);
		      this_sensor_struc->next_update_time = time(NULL) + this_sensor_struc->update_period;
		    }
		}
	      msleep(500);
	    }
	  
	  n_tried++;
	}
      msleep(100);
    }
  // every sensor is failing and waiting for its back-off: don't spin the main loop
  if (n_backing_off > 0 && n_tried == 0)
    msleep(1000);
}

int update_sensor_units(struct sensor_struct *s_s)
{
   char   query_strng[1024];  

   sprintf(query_strng, "UPDATE `sc_sensors` SET `units`=\"%s\", `discrete_vals`=\"%s\" WHERE `name`=\"%s\" " ,
	   s_s->units, s_s->discrete_vals, s_s->name);
   return(write_to_mysql(query_strng));
}

int update_mysql_sensor_refresh_time(struct sensor_struct *s_s)
{
  char   query_strng[1024];  
  
   sprintf(query_strng, "UPDATE `sc_sensors` SET `update_period`=\"%d\" WHERE `name`=\"%s\" " ,
	   s_s->update_period, s_s->name);
   return(write_to_mysql(query_strng));
}

int read_sens_struct_file(struct inst_struct *i_s, struct sensor_struct **s_s_a, char *sens_file_name)
{
    // If the DB is not available, generate_sensor_structs will
    // not work, use read_sens_struct_file to read the structure from
    // a pre-filled file
    
    FILE *f;
    struct sensor_struct *sensors_array;
    int  num_active_sensors;
    
    num_active_sensors = i_s->num_active_sensors;

    sensors_array = malloc(num_active_sensors * sizeof(struct sensor_struct));
    if (sensors_array == NULL)		
    {
	log_err("Malloc failed\n");
	return(1);
    }

    if ((f=fopen(sens_file_name, "r")) == NULL)
        return(1);
    
    if (fread(sensors_array, sizeof(struct sensor_struct), num_active_sensors, f) != num_active_sensors)
    {
	fclose(f);
	return(1);
    }
    
    fclose(f);

    *s_s_a = &sensors_array[0];

    mkdir(TEMP_DATA_DIR, S_IRWXU | S_IRWXG | S_IROTH | S_IXOTH);

    return(0);
}

int write_sens_struct_file(struct inst_struct *i_s, struct sensor_struct *s_s_a, char *sens_file_name)
{
    
    // If the DB is not available, generate_sensor_structs will
    // not work, use read_sens_struct_file to read the structure from
    // a pre-filled file made with write_sens_struct_file.
    
    FILE *f;
    int  num_active_sensors;
    
    num_active_sensors = i_s->num_active_sensors;

    if ((f=fopen(sens_file_name, "w")) == NULL)
        return(1);
    
    
    if (fwrite(s_s_a, sizeof(struct sensor_struct), num_active_sensors, f) != num_active_sensors)
    {
	fclose(f);
	return(1);
    }
    
    fclose(f);
    return(0); 
}



int generate_sensor_structs(struct inst_struct *i_s, struct sensor_struct **s_s_a)
{
    char   query_strng[1024];  
    char   res_strng[1024];
    char   sensor_name[18];
    struct sensor_struct *sensors_array;
    int    num_rows = 0;
    int    num_cols = 0;
    int    my_errors = 0;
    int    i; 

    sprintf(query_strng, 
	    "SELECT `name` FROM `sc_sensors` WHERE `instrument` = \"%s\" AND `hide_sensor` = 0 ORDER BY `num` ASC", 
	    i_s->name);
    my_errors += process_statement(query_strng, res_strng, &num_rows, &num_cols);
    
    sensors_array = malloc(num_rows * sizeof(struct sensor_struct));
    if (sensors_array == NULL)		
    {
	log_err("Malloc failed\n");
	return(1);
    }

    i_s->num_active_sensors = num_rows;
    
    for (i=0; i < num_rows; i++)
    {
	get_element(sensor_name, res_strng, num_rows, num_cols, i, 0);
	my_errors += read_mysql_sensor_struct(&sensors_array[i], sensor_name);
	init_sensor_struct(&sensors_array[i]);

	// Discrete sensors (0/1, enumerated states) must not be averaged, or a state change
	// inside one update period gets stored as a fraction (e.g. 0.94).  Sensors with
	// units = "discrete" (see add_instrument.md) are read once per update period and
	// the raw value inserted instead.
	if (strcasecmp(sensors_array[i].units, "discrete") == 0)
	    sensors_array[i].data_type = DONT_AVERAGE_DATA;
    }
    *s_s_a = &sensors_array[0];
    
    return(my_errors);
}

int read_mysql_sensor_refresh_time(struct sensor_struct *s_s)
{
    /*   Reads the database to get the sensor refresh time. */
    /*   Returns 0 is all is well, 1 if there is an error.  */
    char   query_strng[1024];  
    
    sprintf(query_strng, "SELECT update_period FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", s_s->name);
    return(read_mysql_int(query_strng, &s_s->update_period));
}

int read_mysql_sensor_struct(struct sensor_struct *s_s, char *sensor_name)
{
    /*
      Opens the db, and reads in the values of the sensor, 'sensor_name' into 
      the structure 's_s'.  This is the structure is defined in "SC_db_interface.h".
     */
    char   query_strng[1024];  
    int    my_errors = 0;
    
    sprintf(query_strng, "SELECT name FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->name, sizeof(s_s->name));
    
    sprintf(query_strng, "SELECT description FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->description, sizeof(s_s->description));

    sprintf(query_strng, "SELECT type FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->type, sizeof(s_s->type));
    
    sprintf(query_strng, "SELECT subtype FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->subtype, sizeof(s_s->subtype));

    sprintf(query_strng, "SELECT num FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->num);

    sprintf(query_strng, "SELECT instrument FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->instrument, sizeof(s_s->instrument));

    sprintf(query_strng, "SELECT units FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->units, sizeof(s_s->instrument));
    
    sprintf(query_strng, "SELECT discrete_vals FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->discrete_vals, sizeof(s_s->discrete_vals));
    
    sprintf(query_strng, "SELECT al_set_val_low FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_double(query_strng, &s_s->al_set_val_low);
    sprintf(query_strng, "SELECT al_set_val_high FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_double(query_strng, &s_s->al_set_val_high);
    sprintf(query_strng, "SELECT al_set_rate_low FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_double(query_strng, &s_s->al_set_rate_low);
    sprintf(query_strng, "SELECT al_set_rate_high FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_double(query_strng, &s_s->al_set_rate_high);
    
    sprintf(query_strng, "SELECT al_arm_val_low FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->al_arm_val_low);
    sprintf(query_strng, "SELECT al_arm_val_high FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->al_arm_val_high);
    sprintf(query_strng, "SELECT al_arm_rate_low FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->al_arm_rate_low);
    sprintf(query_strng, "SELECT al_arm_rate_high FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->al_arm_rate_high);
    
    sprintf(query_strng, "SELECT alarm_tripped FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->alarm_tripped);
    sprintf(query_strng, "SELECT grace FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->grace);
    sprintf(query_strng, "SELECT last_trip FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->last_trip);

    sprintf(query_strng, "SELECT settable FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->settable);    
    
    sprintf(query_strng, "SELECT show_rate FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->show_rate);    

    sprintf(query_strng, "SELECT hide_sensor FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->hide_sensor);    

    sprintf(query_strng, "SELECT update_period FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_int(query_strng, &s_s->update_period);

    sprintf(query_strng, "SELECT user1 FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->user1, sizeof(s_s->user1));
    sprintf(query_strng, "SELECT user2 FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->user2, sizeof(s_s->user2));
    sprintf(query_strng, "SELECT user3 FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->user3, sizeof(s_s->user3));
    sprintf(query_strng, "SELECT user4 FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_string(query_strng, s_s->user4, sizeof(s_s->user4));

    sprintf(query_strng, "SELECT parm1 FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_double(query_strng, &s_s->parm1);
    sprintf(query_strng, "SELECT parm2 FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_double(query_strng, &s_s->parm2);
    sprintf(query_strng, "SELECT parm3 FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_double(query_strng, &s_s->parm3);
    sprintf(query_strng, "SELECT parm4 FROM `sc_sensors` WHERE `name` = \"%s\" LIMIT 1", sensor_name);
    my_errors += read_mysql_double(query_strng, &s_s->parm4);

    return(my_errors);    
}
