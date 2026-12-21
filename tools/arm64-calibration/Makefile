CC = $(CROSS_COMPILE)gcc
CFLAGS ?= -O2 -Wall -Wextra

calibrate: calibrate.c loops.S
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 $(LDFLAGS) -o $@ $^ $(LDLIBS)

.PHONY: clean
clean:
	$(RM) calibrate
