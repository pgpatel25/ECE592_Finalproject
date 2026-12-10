CC      := gcc
LIBDLB  := /home/pgpatel/ECE592_Finalproject/reordering/dlb/libdlb
CFLAGS  := -O3 -Wall -Wextra -std=gnu11 -I$(LIBDLB)
LDFLAGS := -L$(LIBDLB) -Wl,-rpath,$(LIBDLB) -ldlb -lpthread -lm

TARGETS := dlb_attacker dlb_victim

.PHONY: all clean

all: $(TARGETS)

dlb_attacker: dlb_attacker.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

dlb_victim: dlb_victim.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f $(TARGETS)