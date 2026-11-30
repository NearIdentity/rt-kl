CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -pthread
.PHONY: all clean
all: periodic
periodic: src/periodic.c
	$(CC) $(CFLAGS) -o $@ $<
clean:
	rm -f periodic
