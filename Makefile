# Virtual Boy core for Retro-Go SD (Game & Watch)
#
#   make            — build + pack vb.bin  (SD: /cores/)
#   make host       — host/vb_host: the same machine on a PC (host/Makefile)
#
# Games: /roms/vb/, .vb files. The machine is Beetle VB (Mednafen, GPL v2, see
# COPYING) in src/mednafen, behind src/vb_machine.cpp; the console's side
# is src/main_vb.c. The SDK in sdk/ comes from megacd-retro-go-sd (see
# SDK_VERSION).

PROJECT_KIND ?= core

CORE_NAME  := vb
CORE_ENTRY := app_main_vb
ROM_DIRNAME := vb

M := src/mednafen

CORE_C_SOURCES := \
src/main_vb.c \
$(M)/vb/vip.c \
$(M)/vb/vsu.c \
$(M)/vb/timer.c \
$(M)/vb/input.c \
$(M)/sound/Blip_Buffer.c \
$(M)/state.c \
$(M)/hw_cpu/v810/fpu-new/softfloat.c

CORE_CXX_SOURCES := \
src/vb_machine.cpp \
$(M)/hw_cpu/v810/v810_cpu.cpp \
$(M)/hw_cpu/v810/v810_rec.cpp

CORE_C_INCLUDES := -Isrc -I$(M) -I$(M)/include -Isrc/compat

GNW_CORE_SDK ?= sdk
BUILD_DIR ?= build/$(PROJECT_KIND)
OPT := -O2

CORE_C_DEFS := \
-DPROJECT_KIND_CORE=1 \
-DVB_GW \
-DWANT_32BPP \
-DMEDNAFEN_VERSION_NUMERIC=931 \
-DINLINE=inline \
-DSTDC_HEADERS \
-D__STDC_LIMIT_MACROS

CORE_LDLIBS := -lm

PACKED_BIN  := $(CORE_NAME).bin
PAD_LOGO    := src/assets/pad.png
HEADER_LOGO := src/assets/header.png

include $(GNW_CORE_SDK)/Makefile

# vb-retro-go-sd: the VIP draws 8-pixel rows at any x; with the SDK's
# -mno-unaligned-access each 4-byte memcpy was a call (8 per row)
$(BUILD_DIR)/vip.o: CFLAGS += -munaligned-access

PACK_CORE := $(GNW_CORE_SDK)/tools/pack_core.py
CORE_VERSION ?= $(shell git describe --tags --dirty 2>/dev/null || echo v0.1.0)

.PHONY: pack host
pack: $(TARGET_BIN) $(PAD_LOGO) $(HEADER_LOGO)
	$(V)$(ECHO) [ PACK CORE ] $(PACKED_BIN) version=$(CORE_VERSION)
	$(V)python3 $(PACK_CORE) \
		--elf $(TARGET_ELF) --bin $(TARGET_BIN) \
		--system-name "Nintendo Virtual Boy" --dirname $(ROM_DIRNAME) \
		--extensions "vb vboy" \
		--core-name "Virtual Boy" \
		--version "$(CORE_VERSION)" \
		--pad-logo $(PAD_LOGO) \
		--header-logo $(HEADER_LOGO) \
		--logo-invert \
		--nm $(if $(GCC_PATH),$(GCC_PATH)/)arm-none-eabi-nm \
		--objcopy $(if $(GCC_PATH),$(GCC_PATH)/)arm-none-eabi-objcopy \
		--out $(PACKED_BIN)

all: pack

host:
	$(MAKE) -C host

clean::
	$(V)rm -f $(PACKED_BIN)
