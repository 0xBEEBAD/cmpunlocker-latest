CC       ?= gcc
PYTHON   ?= python3
KDIR     ?= /lib/modules/$(shell uname -r)/build
UNAME_S  := $(shell uname -s)

CFLAGS := -std=gnu11 -O2 -Wall -Wextra -Werror -fno-strict-aliasing -Iinclude

.PHONY: all fetch verify kmod clean

all: nvperm_run

fetch:
	./fetch-core.sh

verify: vendor/nvpermissive-core.o
	$(PYTHON) verify_core.py vendor/nvpermissive-core.o

nvperm_run: src/nvperm_run.c src/elf_loader.c include/core_abi.h include/elf_loader.h include/elf64_min.h include/nvperm_ioctl.h
	$(CC) $(CFLAGS) -o $@ src/nvperm_run.c src/elf_loader.c

kmod:
ifeq ($(UNAME_S),Linux)
	$(MAKE) -C $(KDIR) M=$(CURDIR)/kmod modules
else
	@echo "kmod can only be built on the Linux GPU host"
	@exit 1
endif

clean:
	rm -f nvperm_run
	@if [ -d kmod ]; then $(MAKE) -C $(KDIR) M=$(CURDIR)/kmod clean >/dev/null 2>&1 || true; fi
	rm -f kmod/*.o kmod/*.ko kmod/*.mod kmod/*.mod.c kmod/modules.order kmod/Module.symvers
