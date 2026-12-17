# Build chuong trinh test (lien ket tinh de chay trong initramfs busybox)
CROSS_COMPILE ?= aarch64-linux-gnu-
CC       = $(CROSS_COMPILE)gcc
CFLAGS  ?= -O2 -Wall -Wextra -pthread
LDFLAGS ?= -static -pthread

sbpipe_test: sbpipe_test.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f sbpipe_test

.PHONY: clean
