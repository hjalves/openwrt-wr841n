# firmware: LuCI-free image for the TL-WR841N/ND v9

A custom OpenWrt 15.05.1 image for this router, built with the official **Image Builder** (official packages, same kernel), without LuCI and the parts an access point doesn't use. Everything we added is built in, rather than sitting in the small writable part of the flash.

**Status:** **flashed on 2026-12-01 at 21:47**, with settings kept, and checked afterwards (see "Third flash" at the end). The image, built from commit `93836dc`, is `sha256 eb5d48e5…310596ef`. Earlier images were flashed on 2026-11-16 and at 21:05 the same day.

## What changes

| | Official 15.05.1 (installed now) | This image |
|---|---|---|
| Image file (sysupgrade) | 3,407,876 bytes | 2,883,588 bytes |
| Kernel | | byte-identical to the official one |
| Root filesystem (read-only) | 2,196,018 bytes, 1101 entries | 1,660,662 bytes, 721 entries |
| **Writable flash (overlay)** | **576 KiB**, of which 204 KiB free today | **1088 KiB**, nearly all free |

**Removed** (30 packages):
- **LuCI and Lua:** `luci`, `luci-base`, `luci-mod-admin-full`, `luci-app-firewall`, `luci-theme-bootstrap`, `luci-lib-ip`, `luci-lib-nixio`, `luci-proto-ipv6`, `luci-proto-ppp`, `lua`, `liblua`, `libiwinfo-lua`, `libubus-lua`, `libuci-lua`.
- **IPv6:** `kmod-ipv6`, `ip6tables`, `kmod-ip6tables`, `kmod-nf-ipt6`, `kmod-nf-conntrack6`, `odhcpd`, `odhcp6c`.
- **PPP:** `ppp`, `ppp-mod-pppoe`, `kmod-ppp`, `kmod-pppoe`, `kmod-pppox`, `kmod-slhc`, `kmod-lib-crc-ccitt`.
- **`dnsmasq`:** this router's DHCP server is off (the Huawei does DHCP). Without dnsmasq, the router sends its own DNS lookups straight to the LAN's DNS servers (1.1.1.1, 1.0.0.1): at boot, `/tmp/resolv.conf` points to the list netifd writes.
- **Firewall (since the 2026-12-01 flash; built 2026-11-24):** `firewall`, `iptables`, `libxtables`, `libip4tc`, `libip6tc`, `kmod-nf-conntrack`, `kmod-nf-nat`, `kmod-nf-nathelper`, `kmod-ipt-core`, `kmod-nf-ipt`, `kmod-ipt-conntrack`, `kmod-ipt-nat`.
  - **Why:** since the WAN port joined the LAN (2026-11-19), the only zone, `lan`, accepted everything, with no rules, while the firewall still loaded about 30 kernel modules and tracked the router's own connections. The Huawei does the routing, NAT and filtering. Bridged traffic between LAN devices was never filtered here.
  - **Result:** the image shrinks by one 64 KiB flash block (2,883,588 → 2,818,052 bytes), so the writable area grows from 1088 to 1152 KiB. It also saves the modules' RAM.
  - **Related changes:** the image carries its own `/etc/sysctl.conf`, OpenWrt's without the netfilter, bridge-netfilter and IPv6 keys, which would otherwise be reported as unknown at every boot (the IPv6 ones already were). The first-boot script only touches the firewall config where one exists. After a "keep settings" upgrade from the current firmware, the old `/etc/config/firewall` stays behind unused; it can be deleted.
  - **Left as is:** `lib/netifd/dhcp.script` still calls `fw3`, but only for IPv6-in-IPv4 (6rd) tunnels, which this router never sets up. The admin page lists `firewall` among the services it warns about stopping; with no such service it just never appears.
- **`uboot-envtools` (since the 2026-12-01 flash):** this TP-Link bootloader keeps no usable environment, and nothing used it.

**Added:**
- **Packages:** `rpcd-mod-file`, `rpcd-mod-iwinfo`, `rpcd-mod-rpcsys` and `cgi-io`, for the [admin page](../admin/README.md).
- **Our programs**, with their configs, ACLs and pages:
  - [huawei-trafficd](../huawei-trafficd/README.md), [lanwatch](../lanwatch/README.md) and [tinymdns](../tinymdns/README.md), enabled at boot through `/etc/rc.d` links in the image;
  - [weatherd](../weatherd/README.md) and its page, and [tvremote](../tvremote/README.md) and its page (built in since the 2026-12-01 flash; before that they ran from the writable area);
  - [gemgate](../gemgate/README.md) (`/cgi-bin/gemini`) and its page (also since 2026-12-01);
  - the [landing page](../www/README.md), `routerinfo`, the icons;
  - the admin page and `admin-apply`.
- **`/etc/uci-defaults/99-openwrt-wr841n`:** runs once at first boot. There's no IPv6 any more, so it:
  - sets the firewall's `disable_ipv6`;
  - removes uhttpd's `[::]` listeners.

  Since 2026-11-24 it skips the firewall settings where there's no firewall config (images without the firewall).

  Since 2026-11-19 it also makes the **WAN port a fifth LAN port**, as the router has been set up by hand since that day: the powerline to the Huawei is plugged into it. If the config still has a `wan` interface, the script:
  - adds its port (`eth1`) to the `lan` bridge;
  - deletes `wan`, `wan6` and routes over them;
  - deletes everything in the firewall about `wan`: the zone, forwarding, rules and port forwards.

  Without this, a factory reset or a flash without kept settings would cut the powerline (and so the Huawei and the internet) off from the router's LAN side. Where there's no `wan` interface it changes nothing.

  It also **restores the router's address** after a factory reset. If `lan` still has OpenWrt's default `192.168.1.1`, it sets `192.168.0.254/24`, gateway `192.168.0.1` (the Huawei) and DNS `1.1.1.1 1.0.0.1`. That default address is unreachable here, and this image has no DHCP server. Any other address, such as one kept from earlier settings, is left alone. Not restored: the Wi-Fi (OpenWrt's default is off) and the root password, which are secrets and don't belong in the image.

  It works whether the settings were kept from the old firmware or are fresh defaults.
- **[alertd](../alertd/README.md), in the image since the fourth flash (added to the build 2026-12-07; before that the router ran it from the writable area):** `/usr/sbin/alertd`, its init script (enabled) and a default `/etc/config/alertd` with an empty topic, so it only starts once a topic is set on the router; the router's own config, with the owner's topic, is kept by a settings-keeping flash. The image didn't grow (2,883,588 bytes): the compressed binary fits in the last flash block's spare room. `uhttpd-watchdog` reports uhttpd restarts through it (`ubus call alertd send`).
- **[rtty](../rtty/README.md), in the image since the fourth flash (added to the build 2026-12-01; before that the router ran it from the writable area):** `/usr/sbin/rtty`, the `login(1)` it needs (`/usr/bin/login`), its init script (enabled) and config. The token in `/etc/config/rtty` is set on the router and kept with the settings. It makes the image one 64 KiB block larger (2,883,588 bytes), so the writable area would be 1088 KiB instead of 1152.
- **A patched `/sbin/ubusd` (since the third flash, 2026-12-01 21:47):** the ubus package's ubusd with the [tx queue fix](../ubusd/README.md), replacing the package's file. The original silently drops messages to a client that falls 32 behind, which was behind uhttpd's stalls and its 100% CPU hang. The build was checked: the image's `/sbin/ubusd` has the same MD5 as `ubusd/ubusd`, and the image size didn't change. opkg still lists the stock `ubus` packages.
- **`/usr/sbin/uhttpd-watchdog`** and **`/etc/crontabs/root`** (since the 2026-12-01 flash). The 2015 uhttpd can hang under load: on 2026-12-01 it looped at 100% CPU with its listen queue full and ignored SIGTERM, so no page on the router answered. Every minute, cron runs the watchdog. It asks `http://127.0.0.1/favicon.svg` for up to 10 s, measuring uhttpd's CPU use meanwhile. If there's no answer, and uhttpd was busy at least 90% of that time or the previous check failed too, it kills uhttpd (`SIGKILL`) and restarts it, with a line in the system log. One slow check alone isn't enough, since a few stalled clients can hold all 3 request slots for up to 30 s. A healthy check takes about a second. The crontab also gets `crond` running, which was idle for lack of one. The first-boot script sets `cronloglevel` to 9, so cron doesn't log every run. Tested by freezing uhttpd with `SIGSTOP`: the first check logged the failure, the second restarted it.
- **`/lib/upgrade/keep.d/openwrt-wr841n`:** future firmware upgrades with "keep settings" also keep `/srv/huawei-trafficd/`, `/srv/lanwatch/`, `/srv/weatherd/` and `/srv/gemgate/` (traffic history and public-IP log, device list, weather history, Gemini certificates and identities).

Because our programs live in the read-only part, a factory reset no longer removes them. The admin page's texts were updated to say so. The landing page's LuCI link now only appears where LuCI exists.

## Build

```sh
# Image Builder (verify against the published sha256sums), into toolchain/ which git ignores:
curl -LO https://archive.openwrt.org/chaos_calmer/15.05.1/ar71xx/generic/OpenWrt-ImageBuilder-15.05.1-ar71xx-generic.Linux-x86_64.tar.bz2
tar xjf OpenWrt-ImageBuilder-15.05.1-*.tar.bz2 -C toolchain

firmware/native-squashfs.sh      # only on non-x86 hosts (see below)
firmware/build.sh                # images in firmware/bin/ (git-ignored)
```

`build.sh` puts the files into `firmware/.stage/`, points the Image Builder at the archive.openwrt.org package indexes (the old `downloads.openwrt.org` URLs no longer serve 15.05.1), and builds the `TLWR841` profile. The image for this router is `openwrt-15.05.1-ar71xx-generic-tl-wr841n-v9-squashfs-sysupgrade.bin`.

The daemons are taken from the committed binaries. They are byte-identical to the ones running on the router (checked by MD5).

**On an ARM64 host:** the Image Builder's tools are x86-64 programs with their own bundled libraries, and run under `qemu-user` binfmt as they are. The exception is `mksquashfs4`, which crashes under emulation every time. `native-squashfs.sh` builds the same tool natively: OpenWrt 15.05's squashfs-tools 4.2, MD5-checked, with OpenWrt's 8 patches from the 15.05 tree. It then swaps it into the Image Builder, keeping the original as `mksquashfs4.x86`.

## Checks performed (2026-11-16)

- **Layout:** the official image, measured the same way, gives the router's current 576 KiB writable area exactly (its `rootfs_data` partition is `0x90000`), so the method is right. The new image gives 1088 KiB.
- **Kernel and TP-Link header:** identical to the official image, including hardware ID `0x08410009` and revision `r48532`.
- **File system format:** squashfs 4.0, xz, 256 KiB blocks, with exactly the same xz dictionary and filter options as the official image. The Image Builder's original x86 `unsquashfs` unpacks it into the same files as the native one.
- **Contents:** compared with the official image, package by package and file by file. The only differences are the ones listed above. No `lua`, LuCI, `dnsmasq`, `pppd`, or IPv6/PPP kernel modules remain.
- **First-boot script:** run on the router itself, with its own `uci`, on copies of the configs in `/tmp`. It was checked both with the router's current configs (as a "keep settings" upgrade leaves them) and with the image's defaults (as after a factory reset). Both ended with no `[::]` listeners and `disable_ipv6 '1'`, and the real configs were untouched.

- **First-boot script, WAN-port part (2026-11-19):** run the same way on copies of three configs:
  - the router's current ones (already bridged by hand): nothing changed;
  - the ones from before the manual change: `lan` became `eth0 eth1`, with no `wan` left in the network or firewall config;
  - the image's factory firewall with that network config: the same result.

  A second run changed nothing further, and the real configs were untouched. With the address step added, a factory-like config (`192.168.1.1`, no gateway or DNS) came out as `192.168.0.254` with gateway and DNS, and a kept custom address (`192.168.0.250`) was left alone.

- **Without the firewall (2026-11-24):**
  - **Package list:** the built image's list differs from the running router's by exactly the 13 removed packages, with none added.
  - **Leftover references:** none in the image, apart from the `dhcp.script` 6rd call and the admin page's service list noted above.
  - **First-boot script:** with no firewall config and a factory-like network, it ran without errors and gave `eth0 eth1` at `192.168.0.254`. The current config was again left unchanged.

**Not checked, because it needs the real hardware:** booting the image. In particular:
- whether the firewall (fw3) starts cleanly without IPv6 (it is told not to use it);
- whether DNS works without dnsmasq.

Both are standard OpenWrt configurations.

## Before flashing (step 3)

**Done 2026-11-16:**
- **`/srv` added to the router's `/etc/sysupgrade.conf`.** The old firmware decides what a flash keeps, and didn't know about `/srv`. `sysupgrade -l` now lists 40 files to keep: the settings, passwords, SSH host keys, `/srv/huawei-trafficd/2026-11.log` and `/srv/lanwatch/devices.dat`.
- **Backups in `firmware/backup/2026-11-16/`.** This folder is git-ignored and readable only by the owner, because it contains the password hash and Wi-Fi key.
  - `settings.tar.gz`: the settings backup, `sysupgrade -b`.
  - `overlay.tar.gz`: the whole writable area.
  - `mtd0.bin`…`mtd5.bin`: raw copies of every flash partition, including the bootloader and `art` (this unit's Wi-Fi calibration, which can't be downloaded anywhere). The bootloader and `art` copies match the router's own MD5s.
  - The router runs exactly the official 15.05.1 image: its root file system is byte-identical, and so is its kernel, apart from the TP-Link header's MD5 field.
- **Recovery images** in `firmware/backup/recovery/`, already named `wr841nv9_tp_recovery.bin`:
  - `official-15.05.1/`: the official factory image, matching OpenWrt's published SHA-256;
  - `openwrt-wr841n/`: the factory image from this build.

  Both carry the hardware ID the bootloader checks, and contain no bootloader of their own.

**Recovery options, if the new firmware misbehaves:**
1. **Settings-level problem, router reachable:** fix it over SSH, or flash back with "keep settings".
2. **Router boots but is unreachable:** OpenWrt failsafe mode. Press the reset button while the LED blinks during boot; the router then answers at 192.168.1.1 with no password.
3. **Router doesn't boot: TFTP recovery in the bootloader.** This router's U-Boot (1.1.4, built 2014-10-13) has TP-Link's recovery code: the decompressed bootloader contains `setenv ipaddr 192.168.0.86`, `setenv serverip 192.168.0.66`, `_tp_recovery.bin` and "product id verify".
   - Connect a **wired** computer to a LAN port, with the router unplugged from the rest of the network.
   - Set the computer to 192.168.0.66/24 and run a TFTP server serving one of the recovery images.
   - Hold the reset button while powering on, until the rightmost LED lights.
   - The router fetches and writes the image, which takes a few minutes. This follows TP-Link's own guide, which uses this model (`wr841nv9_tp_recovery.bin`) as its example.
   - This VM can't serve it: its network is bridged over Wi-Fi.
4. **Last resort:** the serial console on the board.

## Flash and result (2026-11-16)

**How it was flashed:**
- The image was copied to `/tmp/firmware.bin` and its MD5 checked on the router.
- `sysupgrade -T` passed.
- It was then started detached from the SSH session, so the disconnect couldn't interrupt it: `start-stop-daemon -S -b -p /var/run/sysupgrade.nopid -x /bin/sh -- -c "sysupgrade -v /tmp/firmware.bin >/tmp/sysupgrade.log 2>&1"`.
- sysupgrade saved the 40 kept files, `/srv` included.
- **The router was offline for about 35 seconds:** it stopped answering ping 31 s after the start and answered again at 65 s.

**Checked afterwards:**
- **Firmware:** 59 packages; no Lua, LuCI, dnsmasq, or loaded IPv6 modules.
- **First-boot script:** ran once and deleted itself. `firewall.@defaults[0].disable_ipv6=1`, and uhttpd listens on `0.0.0.0:80` and `:443` only.
- **Writable flash:** 1088 KB, **856 KB free** (was 576 KB, 204 KB free). Free RAM is about 15 MB (was about 11.5 MB). Our kept files take 38 KB; the rest of the "used" figure is JFFS2's reserved blocks.
- **Services running:** huawei-trafficd, lanwatch, tinymdns, uhttpd, rpcd, dropbear, netifd, sysntpd and logd.
- **Firewall** started with no errors (78 iptables rules).
- **DNS without dnsmasq:** `/tmp/resolv.conf` lists 1.1.1.1 and 1.0.0.1, and lookups work. NTP set the clock.
- **Kept data:**
  - `/srv/huawei-trafficd/2026-11.log`, `/srv/lanwatch/devices.dat`, the settings, the password and the SSH host keys all came through;
  - huawei-trafficd records again (signal, latency);
  - lanwatch knows 15 devices;
  - `openwrt.local` resolves.
- **Wi-Fi:** the `wifi2` network is up and its clients reconnected. Its config is identical to the pre-flash backup.
- **Web pages,** in headless Chromium, with no errors: the landing page (LuCI link hidden), `traffic.html`, `devices.html`, and every tab of the admin page (DHCP shown as "Not installed").

Old config files whose packages are gone (`luci`, `ucitrack`, `dhcp`, `upnpd`) came along with the kept settings. They're unused and harmless.

**Note on SSH:** this Dropbear refuses command lines over 1024 characters ("exec request failed"). Send longer scripts on standard input instead: `./router-ssh/connect 'sh -s' < script.sh`.

## Second flash (2026-12-01)

The image without the firewall (and with everything since 2026-11-16 built in) was flashed with settings kept.

**Before:**
- **Build:** from `main` at `4843871`. All 30 of our files in the image (programs, pages, init scripts, ACLs, watchdog, crontab) were byte-identical to the ones the router was running. The package list was the router's 59 minus the 13 planned removals, with nothing added. The first-boot script, run on copies of the router's configs, changed nothing; on the image's default configs only the cron log level and uhttpd's IPv6 listeners; a second run changed nothing.
- **`/srv/gemgate/` added to `/etc/sysupgrade.conf`.** The running firmware's `keep.d` predated gemgate, so its `known_hosts` and two client identities would otherwise have been lost.
- **Backups** in `firmware/backup/2026-12-01/` (git-ignored, owner-only): `settings.tar.gz` (what the flash keeps, 45 entries) and `overlay.tar.gz` (the whole writable area).
- **RAM history:** huawei-trafficd, weatherd and lanwatch were stopped, so their flash files were current. sysupgrade saves the kept files before it stops anything. The fine and coarse history in `/tmp` (3 days of per-minute traffic and every weather upload) was copied to the backup folder (`ram/`).
- **Image:** copied to `/tmp`, MD5 checked, `sysupgrade -T` passed; then started detached, as on 2026-11-16.

**The flash:** sysupgrade kept 45 files. The router stopped answering 33 s after the start and answered again, web server included, at 66 s. Right after boot, huawei-trafficd and weatherd were stopped, the `/tmp` history files put back (MD5 checked) and the daemons started: each loaded all 4,320 fine samples. Only the ~2 minutes of the flash are missing.

**Checked afterwards:**
- **Firmware:** 46 packages; no firewall, iptables or netfilter modules loaded. The writable area holds no program or page copies any more: **904 KB free** (was 596 KB). About 9 MB of RAM free.
- **Services:** huawei-trafficd, lanwatch, tinymdns, weatherd, tvremote, uhttpd, rpcd, dropbear, crond (log level 9), netifd, ntpd, hostapd.
- **Kept data:** traffic, weather and public-IP logs; lanwatch's 30 devices; gemgate's `known_hosts` and identities. The `identities` folder came back as 755 (sysupgrade stores files, not folders) and was set back to 700.
- **Working:** huawei-trafficd sampling (signal, latency, powerline rate, public IP); lanwatch logged into the Huawei with its kept password and read 10 leases; weatherd receiving uploads; tvremote answering. DNS and internet work; the LAN bridge is `eth0 eth1`; Wi-Fi clients reconnected; no errors in the log.
- **Pages,** in headless Chromium with no script errors: landing page, traffic (with the public IP), devices, weather, remote, gemini (a gemgate fetch) and all six admin tabs.

**Cleaned up afterwards:** `/etc/config/firewall`, `/etc/config/ubootenv` and `/etc/firewall.user` (kept from the old firmware, now unused) were deleted, and the kept `/etc/sysctl.conf` was replaced with the image's trimmed one. The admin page's factory-reset and "flash without keeping settings" warnings now say the device comes back at 192.168.0.254 with Wi-Fi off and no password, and that the data on flash is erased too. That `admin.html` runs from the writable area until the next build.

## Third flash (2026-12-01, 21:47): patched ubusd

The same image as the second flash, plus the [patched ubusd](../ubusd/README.md). Before building, the image's 31 files were compared with the router's: only `/sbin/ubusd` differed. The same steps as the second flash: backups in `firmware/backup/2026-12-01-ubusd/` (settings, overlay, RAM history), `sysupgrade -T`, daemons stopped, flash detached, RAM history put back. The router was offline from 36 s to 68 s after the start.

**Checked afterwards:** the running ubusd (started at boot, PID 432) is the patched one (MD5 matches `ubusd/ubusd`); 46 packages; all services up; kept data intact (`identities` set back to 700); lanwatch read the Huawei's leases; uploads and samples arriving; every page and admin tab loads in headless Chromium with no errors. 908 KB free in the writable area.

**The fix, on the real bus:**
- `test/ubusdrop` with a temporary `test` object: 300 calls with the client not reading for 2 s, all 300 answered (61 before); 300 read at once, all 300 (269 before); 40 replies of 50 KB, all 40. ubusd stayed at 600 KB.
- **uhttpd under parallel load**, the tests that earlier gave "Access denied", stalled replies and the 100% CPU hang: 12 rounds of 5 weather queries and 12 small calls at once, 204 requests, all answered, the slowest in 0.36 s; then 10 rounds with five **164 KB** replies each (an admin `file.read`), 170 requests, every large reply complete, the slowest in 0.6 s. Afterwards uhttpd was idle (no CPU over 5 s) and the watchdog had never acted.

## Fourth flash (2026-12-07, 21:11): alertd, rtty and the newer programs in ROM

**Before:**
- **Build:** from `main` at `55a9eb6`, 2,883,588 bytes (sha256 `ea3b0600…`). Every program and page the router ran from its writable area (alertd, rtty, `login`, huawei-trafficd with the powerline retry, `admin.html` with the Alerts tab) had the same MD5 as the image's; only `uhttpd-watchdog` was new (it reports restarts to alertd).
- **Kept:** `sysupgrade -l` listed all of `/etc/config` (with the alertd topic and the rtty token), passwords, host keys, the crontab and the 12 files under `/srv`.
- **Backups** in `firmware/backup/2026-12-07/`: `settings.tar.gz` (44 files), `overlay.tar.gz` (the whole writable area) and `ram/` (the four RAM history files, written by stopping huawei-trafficd and weatherd; they only write them when stopping).
- `sysupgrade -T` passed; daemons stopped; flash started detached.

**The flash:** offline from 40 s to 72 s after the start. The RAM history was put back (MD5 checked) and the daemons restarted: 4,320 fine samples each, 508 and 471 coarse ones. `identities` set back to 700.

**Checked afterwards:**
- **Writable area:** 1088 KB (one block smaller, for rtty), **836 KB free** (was 720 KB), with no program or page copies in it.
- **ROM:** the MD5s of alertd, rtty, `login`, huawei-trafficd, `admin.html`, `uhttpd-watchdog` and ubusd match the repo; 46 packages.
- **Services:** huawei-trafficd, lanwatch, weatherd, tinymdns, tvremote, uhttpd, rpcd, dropbear, cron, rtty and alertd running; hostapd, netifd, ntpd. LAN bridge `eth0 eth1`, internet working.
- **rtty** registered with rtterm on atom at boot. **alertd** sent "Router restarted" (delivered, 200). Its time read 21:07 rather than 21:11: at boot the clock comes from the last saved time, until NTP corrects it.
- **Pages,** in headless Chromium with no script errors: landing page, traffic, devices, weather, remote, gemini, and all seven admin tabs.

**Found:** alertd lost huawei-trafficd and weatherd after they were restarted (a stale ubus object ID, see [alertd](../alertd/README.md)). Fixed the same evening; the fixed binary runs from the writable area until the next image.

## Fifth flash (2026-12-07, 22:26): presence, watched devices and the alertd fix in ROM

**Before:**
- **Build:** from `main` at `0efd01e`, 2,949,124 bytes (sha256 `49c7239e…`). The seven files the router ran from its writable area (alertd and its init script; lanwatch, its init script and ACL; `admin.html`; `devices.html`) had the same MD5 as the image's.
- **One block larger:** the image contents were 12,270 bytes over 44 flash blocks, so the writable area became **1024 KB** (was 1088). Stripping the pages' indentation would have saved about 1 KB (xz already compresses it), and dropping opkg wasn't worth it; the owner chose to accept the smaller area.
- **Backups** in `firmware/backup/2026-12-07-fifth/`: settings (44 files), the whole writable area, and `ram/` with the four history files plus **lanwatch's presence file** (`/tmp/lanwatch-presence.dat`, written when lanwatch stops), which is now part of the recipe.
- `sysupgrade -T` passed; huawei-trafficd, weatherd and lanwatch stopped; flash started detached.

**The flash:** offline from 40 s to 72 s. The five `/tmp` files were put back (MD5 checked) before the three daemons were started again: 4,320 fine samples each, and lanwatch's 10 open presence periods. `identities` set back to 700.

**Checked afterwards:**
- **Writable area:** 1024 KB, **772 KB free**, no program or page copies in it.
- **ROM:** MD5s of alertd, lanwatch, both init scripts, lanwatch's ACL, `admin.html`, `devices.html`, rtty, huawei-trafficd and ubusd match the repo; 46 packages; all services running; bridge and internet working.
- **New ACL without an rpcd restart:** `presence` answers anonymously, since rpcd read the ACL at boot.
- **alertd** lost its three sources when the daemons were restarted for the history, and found them again at its next poll (22:29:41): the stale-ID fix, on the real router.
- **Pages,** in headless Chromium with no script errors: all six pages and seven admin tabs.
- **Watched devices:** after lanwatch's sweeps, alertd took its baseline: the TV offline, the ESP board online.

## Sixth flash (2026-12-08, 06:01): Wi-Fi signal history, custom names and the merged Network tab in ROM

**Before:**
- **Build:** from `main` at `c50e736`, 2,949,124 bytes (sha256 `fa32b708…`), the same size as the fifth image, so the writable area stays **1024 KB**. The squashfs ends 55,170 bytes before the end of its last 64 KB block: that much can still be added before the writable area shrinks again. The four files the router ran from its writable area (lanwatch, its ACL, `devices.html`, `admin.html`) had the same MD5 as the image's.
- **Backups** in `firmware/backup/2026-12-08-sixth/`: settings (44 files, with `devices.dat` and its custom names), the whole writable area, and `ram/` with the five `/tmp` files. The presence file now also holds the Wi-Fi signal history, so the recipe didn't change.
- `sysupgrade -T` passed; huawei-trafficd, weatherd and lanwatch stopped; flash started detached.

**The flash:** offline from 35 s to 69 s. The five `/tmp` files were put back (MD5 checked) before the three daemons were started again: 4,320 fine samples each, lanwatch's presence periods and its 24 Wi-Fi signal buckets. `identities` set back to 700.

**Checked afterwards:**
- **Writable area:** **772 KB free** (was 672 before the flash), no program or page copies in it.
- **ROM:** MD5s of lanwatch, its ACL, `devices.html`, `admin.html`, alertd, huawei-trafficd and ubusd match the repo; 46 packages; all services running; internet working.
- **lanwatch:** the custom name set on the owner's Switch survived; anonymous `presence` and `signal` answer, anonymous `rename` gets "Access denied".
- **alertd** lost its sources when the daemons were restarted and found them again at its next poll, 60 s later.
- **Pages,** in headless Chromium with no script errors: all six pages and six admin tabs.
