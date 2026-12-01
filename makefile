CC      = gcc
CFLAGS  = -g -Wall -Wextra

all: dlog_test dlog_server

dlog_test: dlog.c dlog.h test.c
	$(CC) $(CFLAGS) -o $@ dlog.c test.c -rdynamic -pthread

dlog_server: dlog.c dlog.h dlog_server.c
	$(CC) $(CFLAGS) -O2 -D DLOG_SERVER -o $@ dlog_server.c dlog.c -pthread

test: dlog_test
	./dlog_test

clean:
	rm -f dlog_test dlog_server

.PHONY: all test clean
