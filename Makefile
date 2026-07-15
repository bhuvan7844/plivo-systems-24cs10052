CC     ?= cc
CFLAGS ?= -O2 -Wall

all: sender receiver

sender: sender.c
	$(CC) $(CFLAGS) -o sender sender.c

receiver: receiver.c
	$(CC) $(CFLAGS) -o receiver receiver.c -lpthread

clean:
	rm -f sender receiver
