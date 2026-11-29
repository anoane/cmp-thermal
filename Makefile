# SPDX-License-Identifier: AGPL-3.0-or-later
CC ?= cc
CFLAGS = -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror -Wpedantic
LDLIBS = -lm
# Optional: make GPU_LOCK_PATH=/path/to/gpu.lock (the file GPU jobs flock; default /run/lock/gpu.lock)
ifdef GPU_LOCK_PATH
CFLAGS += -DGPU_LOCK_PATH=\"$(GPU_LOCK_PATH)\"
endif
# Test fixtures go under TMPDIR (default /tmp), passed through sudo.
TMPDIR := $(or $(TMPDIR),/tmp)
all: build/cmp-thermal build/test-control build/test-backend build/test-process build/test-resilience
build:
	mkdir -p build
build/cmp-thermal: src/daemon.c src/runtime.h src/main.h src/control.c src/thermal.h | build
	$(CC) $(CFLAGS) src/daemon.c src/control.c -o $@ $(LDLIBS)
build/test-control: tests/test_control.c src/control.c src/thermal.h | build
	$(CC) $(CFLAGS) tests/test_control.c src/control.c -o $@ $(LDLIBS)
test: all
	./build/test-control
	sudo -n env TMPDIR=$(TMPDIR) ./build/test-backend
	./build/test-process
	sudo -n env TMPDIR=$(TMPDIR) ./build/test-resilience


clean:
	rm -rf build
.PHONY: all test clean
build/test-backend: tests/test_backend.c src/daemon.c src/runtime.h src/main.h src/control.c src/thermal.h | build
	$(CC) $(CFLAGS) -Wno-unused-function tests/test_backend.c src/control.c -o $@ $(LDLIBS)
build/test-process: tests/test_process.c src/daemon.c src/runtime.h src/main.h src/control.c src/thermal.h | build
	$(CC) $(CFLAGS) -Wno-unused-function -Wno-unused-variable tests/test_process.c src/control.c -o $@ $(LDLIBS)
build/test-resilience: tests/test_resilience.c src/daemon.c src/runtime.h src/main.h src/control.c src/thermal.h | build
	$(CC) $(CFLAGS) -Wno-unused-function tests/test_resilience.c src/control.c -o $@ $(LDLIBS)
