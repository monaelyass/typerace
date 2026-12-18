CC = gcc
CFLAGS = -Wall -Wextra -Werror -std=gnu99 -g

all: server client

server: server.o netutil.o
	$(CC) $(CFLAGS) -o $@ $^

client: client.o netutil.o
	$(CC) $(CFLAGS) -o $@ $^

%.o: %.c protocol.h netutil.h
	$(CC) $(CFLAGS) -c $<

clean:
	rm -f *.o server client

.PHONY: all clean
