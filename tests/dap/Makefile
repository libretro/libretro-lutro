# Debugger integration test. Build the core first with: make WANT_DAP=1
#   make -C tests/dap test

CC ?= cc
UNAME := $(shell uname -s)
ifeq ($(UNAME),Darwin)
    CORE ?= ../../lutro_libretro.dylib
else
    CORE ?= ../../lutro_libretro.so
    LDLIBS += -ldl
endif

headless: headless.c
	$(CC) -std=gnu99 -Wall -I../../libretro-common/include -o $@ $< $(LDLIBS)

test: headless
	python3 test_dap.py --core $(CORE) --headless ./headless

clean:
	rm -f headless

.PHONY: test clean
