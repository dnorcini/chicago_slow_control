SHELL = /bin/sh
CC = gcc -O3

CFLAGS = `mysql_config --cflags` -I../include

LDFLAGS =  -L../lib -lslow_control `mysql_config --libs`

PROGS = SC_Watchdog
SRCS = SC_Watchdog.c wd_helpers.c

all: $(PROGS)

$(PROGS): $(SRCS) wd_helpers.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ $(SRCS) $(LDFLAGS)

clean:
	rm -f *.o $(PROGS)
