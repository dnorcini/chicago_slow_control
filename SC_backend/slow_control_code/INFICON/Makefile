SHELL   = /bin/sh
CC      = gcc
CFLAGS += -O3 \
          -I../include \
          -I/usr/local/include \
          $(shell mariadb_config --cflags)
LDFLAGS = -L/usr/local/lib -Wl,-rpath=/usr/local/lib \
          -lethercat -lpthread -lm -lrt \
          -L../lib -lslow_control

PROGS = INFICON

all: $(PROGS)

$(PROGS): $(PROGS).o
	$(CC) -o $@ $@.o $(LDFLAGS)
	rm -f $@.o

clean:
	rm -f *.o $(PROGS)
