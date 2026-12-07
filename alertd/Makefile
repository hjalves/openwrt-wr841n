SDK ?= $(abspath ../toolchain/OpenWrt-SDK-15.05.1-ar71xx-generic_gcc-4.8-linaro_uClibc-0.9.33.2.Linux-x86_64)
STAGING_DIR := $(SDK)/staging_dir
TARGET := $(STAGING_DIR)/target-mips_34kc_uClibc-0.9.33.2
TOOLCHAIN := $(STAGING_DIR)/toolchain-mips_34kc_gcc-4.8-linaro_uClibc-0.9.33.2
export STAGING_DIR

CC = $(TOOLCHAIN)/bin/mips-openwrt-linux-uclibc-gcc
# BearSSL: gemgate's copy (../gemgate/fetch-bearssl.sh, pinned commit), built for MIPS by gemgate's Makefile
BEARSSL = ../gemgate/bearssl
ARCH_CFLAGS = -Os -mips32r2 -mtune=24kc -msoft-float -ffunction-sections -fdata-sections
CFLAGS = -std=gnu99 -Wall -Wextra $(ARCH_CFLAGS)
CPPFLAGS = -isystem "$(TARGET)/usr/include" -I$(BEARSSL)/inc
LDFLAGS = -L"$(TARGET)/usr/lib" -Wl,-rpath-link,"$(TARGET)/usr/lib" -s -Wl,--gc-sections -Wl,-z,noexecstack
LDLIBS = $(BEARSSL)/build-mips/libbearssl.a -lubus -lubox

# Native build for tests on the build host: libubox/ubus built into $(NATIVE) and
# BearSSL's native build ($(BEARSSL)/build/libbearssl.a, from "make -C ../gemgate/bearssl lib").
NATIVE ?= $(HOME)/workspace/scratch/alertd-native/prefix

.PHONY: all clean native

all: alertd

$(BEARSSL)/build-mips/libbearssl.a:
	$(MAKE) -C ../gemgate $(abspath $@)

alertd: alertd.c ta.h $(BEARSSL)/build-mips/libbearssl.a Makefile
	"$(CC)" $(CPPFLAGS) $(CFLAGS) $< -o $@ $(LDFLAGS) $(LDLIBS)

native: alertd-native
alertd-native: alertd.c ta.h Makefile
	cc -std=gnu99 -O2 -g -Wall -Wextra -isystem $(NATIVE)/include -I$(BEARSSL)/inc $< -o $@ \
		-L$(NATIVE)/lib -Wl,-rpath,$(NATIVE)/lib $(BEARSSL)/build/libbearssl.a -lubus -lubox

clean:
	rm -f alertd alertd-native
