CC = gcc
CFLAGS = -std=c17 -Wall -Wextra -Wpedantic -Wconversion -Wshadow -O2 -pthread

all: server

server: server.c
	$(CC) $(CFLAGS) server.c -o server -lssl -lcrypto

clean:
	rm -f server
