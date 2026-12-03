//
// UFM-01 over UART (/dev/ttyUSB0) — reads Instant Flow (l/h) and Temperature
// (°C) Fits SC_* framework: set_up_inst / clean_up_inst / read_sensor UART:
// 2400 baud, 8 data bits, EVEN parity, 1 stop bit (datasheet Sec 8). Frames:
// start 0x3C 0x32 (active), 0x3C 0x96 (passive+ID), 0x3C 0x64 (passive no ID).
// Flow block: flag 0x0B, 4 BCD value bytes (LSB-first digits), then sign byte
// (0x80=>negative), LSB=0.01 l/h. Temp block: flag 0x0D, bytes 0x34 0x56 0x00
// example => 56.34 °C; interpret first two as BCD digits.
/**********************/
/* Cinyu Zhu, Hopkins, */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <termios.h>
#include <unistd.h>

#include "SC_aux_fns.h"
#include "SC_db_interface.h"
#include "SC_sensor_interface.h"

#define INSTNAME "ScioSense"
#define SERIAL_DEV "/dev/ttyUSB0"

// ---- low-level UART ----
static int serial_fd = -1;

static int set_interface_attribs(int fd) {
  struct termios tty;
  if (tcgetattr(fd, &tty) != 0)
    return -1;

  // 2400-E-8-1, raw
  cfsetispeed(&tty, B2400);
  cfsetospeed(&tty, B2400);

  tty.c_cflag &= ~(CSIZE | CSTOPB | CRTSCTS);
  tty.c_cflag |= CS8;            // 8 data bits
  tty.c_cflag |= PARENB;         // enable parity
  tty.c_cflag &= ~PARODD;        // even parity
  tty.c_cflag |= CLOCAL | CREAD; // no modem ctrl, enable read

  tty.c_iflag = IGNPAR; // ignore parity errors
  tty.c_oflag = 0;
  tty.c_lflag = 0; // raw

  tty.c_cc[VMIN] = 0;   // non-blocking read
  tty.c_cc[VTIME] = 20; // read timeout = 2.0s (deciseconds)

  if (tcsetattr(fd, TCSANOW, &tty) != 0)
    return -1;
  tcflush(fd, TCIOFLUSH);
  return 0;
}

static int open_serial(const char *path) {
  int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (fd < 0)
    return -1;
  if (set_interface_attribs(fd) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

// ---- helpers ----
static uint8_t calc_checksum(uint8_t cmd, uint8_t data) {
  // CS = (Command Byte + param bytes) & 0xFF
  return (uint8_t)((cmd + data) & 0xFF);
}

static int write_cmd(uint8_t cmd, uint8_t data) {
  // Host protocol: FE FE 11 CMD DATA CS 16
  uint8_t frame[7];
  frame[0] = 0xFE;
  frame[1] = 0xFE;
  frame[2] = 0x11;
  frame[3] = cmd;
  frame[4] = data;
  frame[5] = calc_checksum(cmd, data);
  frame[6] = 0x16;

  ssize_t n = write(serial_fd, frame, sizeof(frame));
  return (n == (ssize_t)sizeof(frame)) ? 0 : -1;
}

static int read_bytes(uint8_t *buf, size_t cap, unsigned ms_timeout) {
  // read with a coarse timeout
  size_t got = 0;
  struct timeval start, now;
  gettimeofday(&start, NULL);
  while (got < cap) {
    ssize_t n = read(serial_fd, buf + got, cap - got);
    if (n > 0) {
      got += (size_t)n;
      continue;
    }
    usleep(1000); // 1ms backoff
    gettimeofday(&now, NULL);
    unsigned elapsed_ms = (unsigned)((now.tv_sec - start.tv_sec) * 1000 +
                                     (now.tv_usec - start.tv_usec) / 1000);
    if (elapsed_ms > ms_timeout)
      break;
  }
  return (int)got;
}

static int find_start(const uint8_t *buf, int len, int *idx_out,
                      uint8_t *which) {
  for (int i = 0; i < len - 1; ++i) {
    if (buf[i] == 0x3C &&
        (buf[i + 1] == 0x32 || buf[i + 1] == 0x96 || buf[i + 1] == 0x64)) {
      *idx_out = i;
      *which = buf[i + 1];
      return 0;
    }
  }
  return -1;
}
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Mimic Python's convert_to_float() formatting
static double convert_to_float(uint32_t reading, int digits_before_point,
                               int digits_after_point, int bitshift,
                               int negative_sign) {
  uint32_t int_part = (reading >> bitshift);
  uint32_t frac_part = (reading & ((1u << bitshift) - 1));

  char buf[64];
  snprintf(buf, sizeof(buf), "%s%0*X.%0*X", negative_sign ? "-" : "",
           digits_before_point, int_part, digits_after_point, frac_part);

  return atof(buf);
}

// Parse flow (flag 0x0B block) using Python-style conversion
static double parse_flow_from_frame(const uint8_t *fr, int len) {
  for (int i = 0; i < len - 6; ++i) {
    if (fr[i] == 0x0B) {
      uint32_t instFlow = (uint32_t)fr[i + 1] | ((uint32_t)fr[i + 2] << 8) |
                          ((uint32_t)fr[i + 3] << 16) |
                          ((uint32_t)fr[i + 4] << 24);
      uint8_t flowSign = fr[i + 5];
      return convert_to_float(instFlow, 6, 2, 8, (flowSign == 0x80))/60.0;
    }
  }
  return NAN;
}

// Parse temperature (flag 0x0D block) using Python-style conversion
static double parse_temp_from_frame(const uint8_t *fr, int len) {
  for (int i = 0; i < len - 3; ++i) {
    if (fr[i] == 0x0D) {
      uint16_t waterTemp = (uint16_t)fr[i + 1] | ((uint16_t)fr[i + 2] << 8);
      return convert_to_float(waterTemp, 2, 2, 8, 0);
    }
  }
  return NAN;
}

// Try to read one reply frame after sending "Read data (no ID)" once.
// Returns 0 on success and fills *flow_lph / *temp_c if found; NAN if field
// missing.
static int ufm01_read_once(double *flow_lph, double *temp_c) {
  // issue passive-read command (safe even if device is in active mode)
  (void)write_cmd(0x5B, 0x0F); // Read data without ID

  uint8_t buf[512];
  int n = read_bytes(buf, sizeof(buf), 1200 /*ms*/);
  if (n <= 0)
    return -1;

  // locate a start marker and take a slice (~40 bytes is enough per table)
  int si = -1;
  uint8_t which = 0;
  if (find_start(buf, n, &si, &which) != 0)
    return -2;

  const int max_take = (n - si > 64) ? 64 : (n - si);
  const uint8_t *fr = &buf[si];
  const int flen = max_take;

  // parse
  *flow_lph = parse_flow_from_frame(fr, flen);
  *temp_c = parse_temp_from_frame(fr, flen);
  return 0;
}

// ---------------------- SC_* glue ----------------------

#define _def_set_up_inst
int set_up_inst(struct inst_struct *i_s, struct sensor_struct *s_s_a) {

  serial_fd = open_serial(SERIAL_DEV);
  if (serial_fd < 0) {
    fprintf(stderr, "UFM01: failed to open %s: %s\n", SERIAL_DEV,
            strerror(errno));
    return 1;
  }
  return 0;
}

#define _def_clean_up_inst
void clean_up_inst(struct inst_struct *i_s, struct sensor_struct *s_s_a) {
  (void)i_s;
  (void)s_s_a;
  if (serial_fd >= 0) {
    close(serial_fd);
    serial_fd = -1;
  }
}

#define _def_read_sensor
int read_sensor(struct inst_struct *i_s, struct sensor_struct *s_s,
                double *val_out) {
  (void)i_s;
  if (serial_fd < 0)
    return 1;

  double flow, temp;
  int rc = ufm01_read_once(&flow, &temp);
  if (rc != 0) {
    // try one more time after flushing
    tcflush(serial_fd, TCIOFLUSH);
    rc = ufm01_read_once(&flow, &temp);
    if (rc != 0)
      return 1;
  }

  if (strncmp(s_s->subtype, "flow_rate", 9) == 0) {
    *val_out = flow; // l/h
    return isnan(flow) ? 1 : 0;
  } else if (strncmp(s_s->subtype, "water_temp", 10) == 0) {
    *val_out = temp; // °C
    return isnan(temp) ? 1 : 0;
  } else {
    fprintf(stderr,
            "UFM01: unknown subtype '%s' (use 'flow_rate' or 'water_temp')\n",
            s_s->subtype);
    return 1;
  }
}

#include "main.h"
