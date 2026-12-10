CC ?= cc
LIBDLB := /home/pgpatel/ECE592_Finalproject/reordering/dlb/libdlb
CPPFLAGS += -I$(LIBDLB)
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Wpedantic -pthread
LDFLAGS += -L$(LIBDLB) -Wl,-rpath,$(LIBDLB)
LDLIBS += -ldlb -lpthread

.PHONY: all run clean
all: dlb_ordered_bench

dlb_ordered_bench: dlb_ordered_bench.c $(LIBDLB)/dlb.h $(LIBDLB)/dlb_common.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LDFLAGS) $(LDLIBS) -o $@

run: dlb_ordered_bench
	./dlb_ordered_bench -w 4

clean:
	$(RM) dlb_ordered_bench
