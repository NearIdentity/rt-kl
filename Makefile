CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -pthread
# -z now: resolve all symbols at startup so no lazy-binding stall in the loop.
LDFLAGS += -Wl,-z,now
.PHONY: all clean
all: periodic scan inversion
periodic: src/periodic.c src/rt_common.c src/rt_common.h src/ring.h
	$(CC) $(CFLAGS) -o $@ src/periodic.c src/rt_common.c $(LDFLAGS)
scan: src/scan.c src/rt_common.c src/rt_common.h src/ring.h
	$(CC) $(CFLAGS) -o $@ src/scan.c src/rt_common.c $(LDFLAGS) -lm
inversion: src/inversion.c src/rt_common.c src/rt_common.h
	$(CC) $(CFLAGS) -o $@ src/inversion.c src/rt_common.c $(LDFLAGS)
clean:
	rm -f periodic scan inversion
