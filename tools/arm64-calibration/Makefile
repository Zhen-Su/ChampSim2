CC = $(CROSS_COMPILE)gcc
CFLAGS ?= -O2 -Wall -Wextra

calibrate: calibrate.c loops.S
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 $(LDFLAGS) -o $@ $^ $(LDLIBS)

.PHONY: test clean
test:
	python3 -B -m unittest discover -s . -p 'test_*.py'

clean:
	$(RM) calibrate
