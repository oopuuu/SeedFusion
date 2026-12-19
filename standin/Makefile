# SPDX-License-Identifier: GPL-2.0-only
# The stand-in module (build/subsdk). Source: Olmectron/kaihen fork, branch
# nx2-usb-romfs-autoloader-20261208.1, standin/ (GPL-2.0-only), with SeedFusion's
# STANDIN_LANGUAGE slot added in source/standin.c. The data segment is stored
# uncompressed (nso_plain.py) so the installing tool can write into its slots.
ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment")
endif

BUILD := build
BUILD_L := build-lang
PYTHON ?= python
PREFIX := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
include $(DEVKITPRO)/libounce/switch2_cpu.mk
ARCH := $(SWITCH2_CPU) -mtp=soft -fPIC
# kaihen.h is the API this module talks to (KaihenCodeWrite etc.). The fork's
# headers are vendored in include/; override KAIHEN_INC to build against another.
KAIHEN_INC ?= include
CFLAGS := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -Werror -fvisibility=hidden \
    -ffunction-sections -fno-stack-protector -ffreestanding \
    -D__SWITCH__ -D__SWITCH2__ -I$(KAIHEN_INC) -I$(DEVKITPRO)/libounce/include
LINK := $(PREFIX)gcc $(ARCH) -nostartfiles -shared -Wl,-T,standin.ld -Wl,--gc-sections \
    -Wl,-z,text -Wl,--build-id=sha1 -Wl,--hash-style=sysv -Wl,-init=standinInit \
    -Wl,-Bsymbolic -Wl,--exclude-libs=ALL

all: standin.nso

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: source/%.c | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@

$(BUILD)/%.o: source/%.s | $(BUILD)
	$(PREFIX)gcc $(ARCH) -c $< -o $@

$(BUILD)/standin.elf: $(BUILD)/crt0.o $(BUILD)/hooks.o $(BUILD)/standin.o standin.ld
	$(LINK) $(BUILD)/crt0.o $(BUILD)/hooks.o $(BUILD)/standin.o \
	    -L$(DEVKITPRO)/libounce/lib -lounce_core -lc -lgcc -o $@

standin.nso: $(BUILD)/standin.elf
	$(DEVKITPRO)/tools/bin/elf2nso $< $(BUILD)/standin.lz4.nso
	$(PYTHON) nso_plain.py $(BUILD)/standin.lz4.nso $@

$(BUILD_L):
	mkdir -p $@

$(BUILD_L)/%.o: source/%.c | $(BUILD_L)
	$(PREFIX)gcc $(CFLAGS) -DSTANDIN_LANGUAGE -c $< -o $@

$(BUILD_L)/%.o: source/%.s | $(BUILD_L)
	$(PREFIX)gcc $(ARCH) -DSTANDIN_LANGUAGE -c $< -o $@

$(BUILD_L)/standin.elf: $(BUILD_L)/crt0.o $(BUILD_L)/hooks.o $(BUILD_L)/standin.o standin.ld
	$(LINK) $(BUILD_L)/crt0.o $(BUILD_L)/hooks.o $(BUILD_L)/standin.o \
	    -L$(DEVKITPRO)/libounce/lib -lounce_core -lc -lgcc -o $@

standin-lang.nso: $(BUILD_L)/standin.elf
	$(DEVKITPRO)/tools/bin/elf2nso $< $(BUILD_L)/standin.lz4.nso
	$(PYTHON) nso_plain.py $(BUILD_L)/standin.lz4.nso $@

lang: standin-lang.nso

clean:
	rm -rf $(BUILD) $(BUILD_L) standin.nso standin-lang.nso

.PHONY: all lang clean
