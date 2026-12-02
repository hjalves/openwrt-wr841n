#!/bin/sh
# Builds a Debian package of the same rtty as the router's (9.2.1 at b0429e7 with
# ../patches/: quiet reconnects; only the terminal, file transfer and TCP to
# 127.0.0.1:22), natively, on the device that will run it (or one like it).
#   sh rpi/build-deb.sh       (on the Pi, in a copy of rtty/; needs gcc, make, curl, patch, dpkg-deb)
#   rtty/rpi/build-on-pi.sh   (from the workstation: copies, builds on the Pi over SSH, fetches the .deb)
# Output: rtty_9.2.1-<rev>_<arch>.deb in the current directory.
set -eu
REV=2
HERE=$(cd "$(dirname "$0")" && pwd)
TOP=$(cd "$HERE/.." && pwd)
ARCH=$(dpkg --print-architecture)
OUT=$PWD/rtty_9.2.1-${REV}_${ARCH}.deb
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT

# the same sources as the router build (rtty/Makefile "fetch")
LIBEV_SHA256=$(sed -n 's/^LIBEV_SHA256 *= *//p' "$TOP/Makefile")
INIH_SHA256=$(sed -n 's/^INIH_SHA256 *= *//p' "$TOP/Makefile")
RTTY_SHA256=$(sed -n 's/^RTTY_SHA256 *= *//p' "$TOP/Makefile")
echo "$RTTY_SHA256  $TOP/rtty-b0429e7.tar.gz" | sha256sum -c --quiet
mkdir -p "$W/rtty" "$W/libev" "$W/inih"
tar xzf "$TOP/rtty-b0429e7.tar.gz" -C "$W/rtty" --strip-components=1
for p in "$TOP"/patches/*.patch; do patch -s -p1 -d "$W/rtty" < "$p"; done
curl -sSfL -o "$W/libev.tar.gz" "$(sed -n 's/^LIBEV_URL *= *//p' "$TOP/Makefile")"
echo "$LIBEV_SHA256  $W/libev.tar.gz" | sha256sum -c --quiet
curl -sSfL -o "$W/inih.tar.gz" "$(sed -n 's/^INIH_URL *= *//p' "$TOP/Makefile")"
echo "$INIH_SHA256  $W/inih.tar.gz" | sha256sum -c --quiet
tar xzf "$W/libev.tar.gz" -C "$W/libev" --strip-components=1
tar xzf "$W/inih.tar.gz" -C "$W/inih" --strip-components=1

CFLAGS="-Os -std=gnu99 -D_GNU_SOURCE -ffunction-sections -fdata-sections"
cd "$W"
gcc $CFLAGS -w -DEV_CONFIG_H='"ev-config.h"' -I"$HERE" -Ilibev -c libev/ev.c -o ev.o   # rpi/ev-config.h: see its comment
gcc $CFLAGS -w -c inih/ini.c -o ini.o
gcc $CFLAGS -I"$TOP" -Irtty/src -Irtty/src/buffer -Ilibev -Iinih \
	rtty/src/*.c rtty/src/log/*.c rtty/src/buffer/*.c ev.o ini.o \
	-o rtty-bin -Wl,--gc-sections -s -lutil -lm

R=$W/root
install -Dm755 rtty-bin "$R/usr/sbin/rtty"
install -Dm644 "$HERE/rtty.service" "$R/usr/lib/systemd/system/rtty.service"
install -Dm644 "$HERE/rtty.ini.example" "$R/usr/share/rtty/rtty.ini.example"
install -d "$R/DEBIAN"
for s in postinst prerm postrm; do install -m755 "$HERE/$s" "$R/DEBIAN/$s"; done
cat > "$R/DEBIAN/control" <<CONTROL
Package: rtty
Version: 9.2.1-$REV
Architecture: $ARCH
Maintainer: hjalves
Depends: libc6, login, systemd
Section: net
Priority: optional
Installed-Size: $(du -ks "$R/usr" | cut -f1)
Description: rtty client, restricted build, for rtterm
 rtty 9.2.1 connects out to an rtty server (rtterm or rttys) and offers
 the device's terminal through login, file transfer from a logged-in
 terminal, and TCP to the device's own SSH server (127.0.0.1:22) only.
 Remote commands, serial ports and the HTTP proxy are disabled. No TLS.
CONTROL
dpkg-deb --root-owner-group --build "$R" "$OUT" >/dev/null
echo "$OUT"
