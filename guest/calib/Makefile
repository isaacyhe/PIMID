# pimid-calib: one static binary for the native machine and the Linux guest (no shared libraries needed in the image).
CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra
build/pimid-calib: src/pimid_calib.c
	mkdir -p build
	$(CC) $(CFLAGS) -static -pthread -o $@ $<
	$(CC) --version | head -1 > build/pimid-calib.compiler
clean:
	rm -rf build
.PHONY: clean
