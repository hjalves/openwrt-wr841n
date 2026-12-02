#!/bin/sh
# Builds the rtty package on the Raspberry Pi and brings it back here.
#   rtty/rpi/build-on-pi.sh [SSH-HOST]      (default: rpi)
# Copies what rpi/build-deb.sh needs (the saved source, patches, Makefile, configs,
# rpi/) to ~/src/rtty on the Pi, builds there (about 2 minutes on a Pi 1), and
# copies the .deb into rtty/rpi/. Install it on the Pi with:
#   ssh rpi 'sudo apt install ./src/rtty/rtty_*.deb'
set -eu
HOST=${1:-rpi}
cd "$(dirname "$0")/.."
tar czf - Makefile config.h ev-config.h rtty-b0429e7.tar.gz patches rpi/build-deb.sh rpi/ev-config.h \
	rpi/rtty.service rpi/rtty.ini.example rpi/postinst rpi/prerm rpi/postrm |
	ssh "$HOST" 'rm -rf ~/src/rtty && mkdir -p ~/src/rtty && tar xzf - -C ~/src/rtty'
DEB=$(ssh "$HOST" 'cd ~/src/rtty && sh rpi/build-deb.sh' | tail -1)
scp -q "$HOST:$DEB" rpi/
echo "rpi/$(basename "$DEB")"
