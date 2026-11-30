SHELL = /bin/sh
CC = gcc -O3

CFLAGS = `mysql_config --cflags` -I../include

LDFLAGS =  -L../lib -lslow_control `mysql_config --libs`

PROGS = alarm_trip_sys

all: $(PROGS)

$(all): $(PROGS).o
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $@.o $(LIBS)
	rm -f $@.o

clean:
	rm -f *.o $(PROGS)	

