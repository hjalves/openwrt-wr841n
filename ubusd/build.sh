#!/bin/sh
# Builds ubusd for the router: ubus at the commit OpenWrt 15.05.1 ships (f361bfa,
# 2015-05-25) plus 0001-ubusd-tx-queue-backport.patch, with the 15.05.1 SDK.
# Also builds the test program, test/ubusdrop.
#   ubusd/build.sh            output: ubusd/ubusd (committed, like the other programs) and ubusd/ubusdrop (git-ignored)
set -e
cd "$(dirname "$0")"
HERE=$PWD
SDK=${SDK:-$HERE/../toolchain/OpenWrt-SDK-15.05.1-ar71xx-generic_gcc-4.8-linaro_uClibc-0.9.33.2.Linux-x86_64}
SRC=$HERE/../toolchain/src/ubus-build
export STAGING_DIR=$SDK/staging_dir
T=$STAGING_DIR/target-mips_34kc_uClibc-0.9.33.2
TC=$STAGING_DIR/toolchain-mips_34kc_gcc-4.8-linaro_uClibc-0.9.33.2/bin
CFLAGS="-Os -pipe -mno-branch-likely -mips32r2 -mtune=24kc -fno-caller-saves -msoft-float -Wall -Werror --std=gnu99"

rm -rf "$SRC"
git clone -q https://github.com/openwrt/ubus.git "$SRC"
git -C "$SRC" checkout -q f361bfa5fcb2daadf3b160583ce665024f8d108e
git -C "$SRC" apply "$HERE/0001-ubusd-tx-queue-backport.patch"

cd "$SRC"
"$TC/mips-openwrt-linux-uclibc-gcc" $CFLAGS -Wmissing-declarations \
	-DUBUS_UNIX_SOCKET='"/var/run/ubus.sock"' -DUBUS_MAX_MSGLEN=1048576 \
	-I"$T/usr/include" -L"$T/usr/lib" -o "$HERE/ubusd" \
	ubusd.c ubusd_id.c ubusd_obj.c ubusd_proto.c ubusd_event.c -lubox
"$TC/mips-openwrt-linux-uclibc-gcc" -Os -Wall -I"$T/usr/include" -L"$T/usr/lib" \
	-o "$HERE/ubusdrop" "$HERE/test/ubusdrop.c" -lubus -lubox
"$TC/mips-openwrt-linux-uclibc-strip" "$HERE/ubusd" "$HERE/ubusdrop"
ls -l "$HERE/ubusd" "$HERE/ubusdrop"
