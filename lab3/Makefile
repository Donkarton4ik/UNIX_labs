CC = gcc
CFLAGS = -std=c11 -Wall -Wextra -Wpedantic -O2

monitor_daemon: monitor_daemon.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f monitor_daemon
