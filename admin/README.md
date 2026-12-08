# admin: router admin page without Lua

A single-page admin interface at **http://192.168.0.254/admin.html**, linked from the landing page as "Settings". It runs entirely in the browser and talks to the router only through uhttpd's `/ubus` JSON-RPC bridge (rpcd), plus `cgi-io` for file uploads. No Lua runs on the router, so it can replace LuCI in a LuCI-free firmware image (step 2 of the plan: Image Builder). LuCI stays installed and linked as a fallback until then.

| | |
|---|---|
| Page | `/www/admin.html`, 57 KB (19 KB gzipped) |
| Helper | `/usr/libexec/admin-apply`, 3.8 KB shell script |
| ACL | `/usr/share/rpcd/acl.d/admin.json` |
| Packages added | `rpcd-mod-file`, `rpcd-mod-iwinfo`, `rpcd-mod-rpcsys`, `cgi-io` (official 15.05.1 packages, C, about 23 KB) |
| Flash used | 48 KB in total on install (overlay 324 → 372 KB used) |
| Installed | 2026-11-16 |

## What it does

| Tab | |
|---|---|
| **Status** | Model, firmware, kernel, router time, uptime, load, memory, flash; LAN/WAN up or down, address, gateway, DNS; Wi-Fi state, channel, power, country, security; the Wi-Fi clients with signal, link rates and idle time, named from [lanwatch](../lanwatch/README.md). Refreshes every 5 s. |
| **Network** | Wi-Fi and LAN on one tab. **Wi-Fi:** on/off, network name, security (WPA2, WPA/WPA2, open), password, hidden, WDS (`wds`: lets another access point connect as a wireless bridge, in 4-address mode); channel, width, transmit power and country. The channel, power and country lists come from the radio itself (`iwinfo`); country names come from the browser. One Save covers both Wi-Fi cards. **LAN:** address, netmask, gateway, DNS servers, with its own Save. Shows whether the DHCP server is on (only if dnsmasq is installed; this firmware leaves it out), and what the LAN is using right now (address, gateway, DNS, bridge ports, MAC). Until 2026-12-08 Wi-Fi had its own tab, with a scan of nearby networks; the scan is gone, and old `#wifi` links open this tab. |
| **System** | Hostname; time zone (the POSIX TZ string the router needs is worked out from it, not shown); root password; services (start, stop, restart, enable or disable at boot; a running service offers Restart and Stop, a stopped one Start, one procd doesn't manage all three); processes; the system log with a filter, shown scrolled to its newest lines; restart. |
| | **Processes**, like LuCI's: PID, user, CPU, memory and full command line, sortable by CPU, memory or PID, with a filter and optional kernel threads. CPU comes from BusyBox `top -b -n 2 -d 1` (the second reading; a single one always shows 0%). Hang up, Terminate and Kill send SIGHUP, SIGTERM or SIGKILL through procd's `system signal`, after a confirmation that warns specially for `procd`, `ubusd`, `rpcd`, `netifd` and `uhttpd`. On a phone, Services and Processes show each row as a small block (name and state, then the buttons; for processes, PID, CPU and memory, then the command cut to two lines, which a tap opens in full). |
| **Alerts** | Push notifications through [alertd](../alertd/README.md). **Status** (every 15 s): whether alertd runs, which sources it reads, sends ok and failed, the last send's result, the queue, and each rule's state with its detail and since when; a **Send test notification** button (`alertd test`). **Delivery:** server, title prefix and check interval; the topic is shown in full in a plain text field and edited in place (a new topic under 16 characters asks for confirmation, since anyone who knows it can read the alerts; an empty one is refused); the access token is shown only as its first 4 characters, and "Set"/"Change" opens an empty password field for a new one. **Rules:** each rule's switch and duration, the signal thresholds (dBm, dB) the weather thresholds in °C, km/h and mm/h, and the flash-space threshold in KB, and **Devices**: lanwatch's devices (watched ones first, with their online dot, IP and MAC) with "Online" and "Offline" checkboxes, saved as the `watch_online` and `watch_offline` lists, plus the extra wait before "offline", the weather ones converted to and from weatherd's 0.1-unit values (km/h is stored as 0.1 m/s and shown rounded to whole km/h). Saving goes through `admin-apply`, so procd restarts alertd, which resets its queue and rule states. |
| **Files** | Read-only file browser (`#files/<path>`, so Back and bookmarks work): clickable path, a path box, and per folder name, size, date, permissions and link targets. Badges mark entries that are **changed** or **added** compared with the firmware image (from `/overlay/upper` and `/rom`). Links are followed when clicked. Text files up to 256 KB are shown inline; every regular file can be downloaded. Nothing is changed. |
| **Backup & firmware** | Download a settings backup; restore one; firmware upgrade (upload with progress, the router's own image check, size and MD5, keep settings or not); factory reset. |

Left out on purpose (still possible over SSH, or in LuCI while it's installed): firewall rules, the DHCP server's settings, static routes, IPv6, PPP and the package manager.

## How changes are applied

**Wi-Fi and network changes have a 60-second safety net.** After saving, the new settings are live, and the page asks **Keep changes** or **Undo now**. If nobody answers within 60 seconds, the router restores the previous settings by itself. So a change that cuts you off undoes itself. Some cases need a reconnect first:
- **Wi-Fi name or password changed:** devices on this router's Wi-Fi reconnect to the new network, then press Keep.
- **LAN address changed:** the dialog links to the new address. The login session goes with the link (in the `#` part of the URL, which isn't sent over the network), and the page there offers Keep. If the new address doesn't work, the old page notices when the old address comes back.

Hostname and time zone are applied without the safety net, since they can't cut you off.

This is done by `admin-apply`, not by rpcd. Two problems with rpcd 2015 on this router ruled it out (both found while testing):
- **rpcd's own `uci apply` with rollback never works:** it always answers "no data". Its check expects `glob()` to list `.` and `..`, which uClibc's doesn't.
- **Staged `uci set` changes leak between login sessions.** Changes staged in one session showed up in another's `uci changes`, and a commit could include them.

`admin-apply apply SECONDS OP ARG...` does the whole change in one call:
1. checks the arguments: only `set`, `delete` and `add_list`, and only existing config files;
2. snapshots the configs involved to `/tmp/admin-apply`;
3. makes the changes with the `uci` command, and commits them;
4. sends procd the same `config.change` event rpcd would, so the affected services reload;
5. starts the timer.

`confirm` keeps the change, `rollback` undoes it now, and `status` reports what's pending. A change that the timer undoes is logged as `admin: settings change not kept`.

Other workarounds in the helper, all found while testing:
- **Timer and background jobs are started with `start-stop-daemon -b`.** rpcd waits for a command's output pipe to close and kills it after 3 seconds. A plain `&` background job sometimes kept the pipe open.
- **Service start, stop and restart, and the reboot, also run detached (`admin-apply bg`).** A network restart can take longer than rpcd's 3-second limit, and rpcd would kill it halfway.
- **Backup and restore run through the helper (`admin-apply backup|restore`).** rpcd starts commands with stdin closed, and `sysupgrade --create-backup` then writes an empty archive. `cgi-io`'s own backup download (`cgi-backup`) is also broken in this version: it never ends its chunked reply, so Chromium rejects it. The page instead has the router create the backup, reads it as base64 with `file read` (in 40 KB slices like any download, see Files below), and deletes it.

## Time zones without a table

LuCI ships a table mapping zone names to POSIX `TZ` strings. This page instead lists the zones the **browser** knows (`Intl`), and works out the POSIX string for the chosen zone from the browser's own time-zone data:
1. it finds this year's two clock changes, to the minute;
2. it writes them as `Mm.w.d/time` rules;
3. it names the zone with its abbreviation, or `<+03>` style when it has none.

Checked against the VM's zoneinfo database: **412 of 418 zones** give the same UTC offset all year, every 15 minutes.
- **4 Canadian zones differ** because the VM's tzdata is newer than the browser's.
- **2 Moroccan zones differ** because their DST follows Ramadan, which no POSIX rule can express.

The router's current `WET0WEST,M3.5.0/1,M10.5.0` (Lisbon) is reproduced exactly. uClibc on the router was checked with the unusual forms: `<+10>-10<+11>`, half-hour and 45-minute offsets, and southern-hemisphere DST.

## Security

- **Login:** rpcd's own login (`session login`) with the root password, the same check LuCI uses. Sessions expire after 30 minutes idle. When that happens, the page asks for the password again, then carries on with what you were doing. The login dialog's **Cancel** button (or Esc) goes back to the router's home page, since the admin page has nothing to show without a session.
- **What a session can do:** the ACL gives the logged-in root session every ubus object, every uci config and uploads. It's granted through the `'*'` read/write lists of the `root` login in `/etc/config/rpcd`. **Anonymous users get nothing new:** the anonymous ACLs of huawei-trafficd and lanwatch are unchanged.
- **Plain HTTP, as with LuCI here:** the password and session ID cross the LAN unencrypted (uhttpd has no TLS module installed).
- **Cross-site requests:** the session ID travels in the request body, not a cookie, so another website can't make requests in your name.
- **Text from the network:** everything that comes from the router or other devices (device names, log lines) is inserted as text, never as HTML.
- **Backups contain `/etc/shadow` and the Wi-Fi password.** Keep the downloaded file private.

## Files tab: how it reads

- **Listing:** one `ls -lAe -- <folder>` through `file.exec` (rpcd's `file.list` gives only names and types). The arguments are passed as a list, never through a shell, so odd file names can't inject anything. For the badges, two more plain listings: `/overlay/upper/<folder>` and `/rom/<folder>`.
- **Reading:** `file.read` with `base64`, because without it binary data stops at the first zero byte. Files up to 40 KB are read in one call; larger ones in 40 KB slices: `dd` copies one slice to `/tmp/.admin-download`, the page reads it and deletes it. Until 2026-12-01 single reads went up to rpcd's own limit (it refuses 256 KiB and more) and slices were 192 KiB; but the router's uhttpd can stall long `/ubus` replies under load and holds each reply several times in RAM, so replies are now kept under about 55 KB (40 KB plus base64). A 120 KB download takes about 0.4 s, the 360 KB C library 1.2 s. cgi-io's own download isn't used: it truncates replies in 15.05 (see the backup download).
- **Not read:** anything that isn't a regular file, and nothing under `/proc`, `/sys` or `/dev`. Those are listed but not opened, since some of them block forever.
- **What a session can see:** everything root can, as before. The logged-in session could already run any command, so the tab adds no access.

## Install

```sh
# packages (from https://archive.openwrt.org/chaos_calmer/15.05.1/ar71xx/generic/packages/{base,packages}/)
./router-ssh/copy rpcd-mod-file_*.ipk rpcd-mod-iwinfo_*.ipk rpcd-mod-rpcsys_*.ipk cgi-io_1_ar71xx.ipk router:/tmp/
./router-ssh/connect 'cd /tmp && opkg install ./rpcd-mod-*.ipk ./cgi-io_*.ipk && rm *.ipk'

./router-ssh/copy admin/www/admin.html admin/files/admin-apply admin/files/admin.acl.json router:/tmp/
./router-ssh/connect 'cd /tmp && cp admin.html /www/ && cp admin-apply /usr/libexec/ && chmod 755 /usr/libexec/admin-apply \
  && cp admin.acl.json /usr/share/rpcd/acl.d/admin.json && rm admin.html admin-apply admin.acl.json && /etc/init.d/rpcd restart'
```

Restarting rpcd logs out open LuCI sessions.

**Uninstall:**

```sh
./router-ssh/connect 'rm /www/admin.html /usr/libexec/admin-apply /usr/share/rpcd/acl.d/admin.json; \
  opkg remove cgi-io rpcd-mod-rpcsys rpcd-mod-iwinfo rpcd-mod-file; /etc/init.d/rpcd restart'
```

## Verification performed (2026-11-16)

Run against the real router, in headless Chromium (desktop, and a phone in dark mode). There were no script errors, and nothing overflowed on the phone.

- **Network tab with Wi-Fi merged in (2026-12-08),** in headless Chromium against the router: `#wifi` opens `#network` with Network highlighted; the cards Wi-Fi network, Radio, LAN and In use now load with real data; both Save buttons report "Nothing changed". The tab bar fits on a desktop and an iPhone 13 (on a phone the tabs are tighter and "Backup & firmware" reads "Backup"); on an iPhone SE it scrolls sideways within itself. No script errors, no page-wide sideways scroll.
- **Alerts tab (2026-12-07),** in headless Chromium against the router:
  - **Status:** all the rules "ok", all three sources up; "Send test notification" was delivered (last send "OK 200"), and the status refreshed with it.
  - **Saving:** frost 2 °C and gusts 60 km/h saved as `frost_below 20` and `gust_above 167`, with nothing left uncommitted; alertd restarted with a new PID; the page reloaded showing 2 and 60. Clearing both deleted the options, and `/etc/config/alertd` ended identical to before.
  - **Refused:** a fractional RSRP ("RSRP: a whole number."); a 5-character topic asks first and isn't saved when declined.
  - **Layout:** desktop, and a phone in dark mode, without sideways scrolling; no script errors.
- **Files tab (2026-11-24),** in headless Chromium against the router:
  - **Browsing:** folders by click, path box and Back.
  - **Badges:** in `/etc/config`, `network`, `wireless`, `tvremote` and `weatherd` show as "added", the rest of the edited configs as "changed".
  - **Viewing:** `/etc/banner` shown as text; `lanwatch` reported as binary.
  - **Downloads:** `/etc/banner` (656 B), and the 359,596-byte C library in two slices in 0.7 s. Both had the router's own `md5sum`.
  - **Links:** `/lib/libc.so.0` opens the library it points to; `/var` opens `/tmp`.
  - **Refused or reported:** nothing in `/proc` is openable; a missing folder shows `ls`'s error; no slice file is left in `/tmp`.
  - **Layout:** desktop, phone and 360 px without the page scrolling sideways; names don't break mid-word; dates wrap on narrow screens.
- **Log scrolled to the end (fixed 2026-11-24):** the page attaches a tab only when all its data is in, and the System tab waits for `top`, which samples for a second. The log used to wait at most about 2 seconds (120 animation frames) to appear before scrolling, so a slower load left it at the top. Now the box is marked and scrolled right after the tab is attached. Checked in headless Chromium with the `top` call delayed by 4 s, so the tab took 5.4 s: the previous page showed the log at the top, the fixed one at the bottom; still at the bottom after filtering and Refresh.
- **WDS toggle (2026-11-24):** shown checked to match the router's `wds=1`. In headless Chromium with saving stubbed out: unchanged → no change; unticked → only `wds=0`; ticked again → no change. The router's settings weren't touched.
- **Login:** a wrong password is refused. Cancel and Esc on the login dialog lead back to the home page (checked 2026-11-19 in headless Chromium, no script errors). An expired session (destroyed on the router mid-use) brings up the login, then the interrupted action finishes.
- **All the tabs load with real data.** The Wi-Fi clients are named from lanwatch.
- **`admin-apply` on the router, through ubus, on a throwaway config:**
  - **Values:** spaces and quotes in values are kept, and list changes work.
  - **Keep:** a kept change stays.
  - **Undo:** both a timed-out change and Undo restore the snapshot.
  - **One at a time:** a second change while one is pending is refused.
  - **Bad input** is rejected without touching anything: unknown option, unknown config, bad operation, missing argument, path tricks.
  - **Speed:** every call returns in 0.1–0.4 s, 21 calls in a row.
- **Save flows,** with the helper faked in the browser so nothing on the router changed:
  - Wi-Fi: only changed options are sent, using the real section names (for example `wireless.cfg033579.ssid`). Keep, Undo, and expiry all work.
  - Network: a gateway outside the subnet is refused. An address change asks first, then gives the hand-off link.
  - The new-address page picks up the session and the pending change.
  - Time zone: choosing America/New_York gives `EST5EDT,M3.2.0,M11.1.0`, saved without the safety net.
  - Password: a mismatched repeat is refused.
- **Real actions on the router:**
  - **Backup:** downloaded and complete. Its `etc/config/network` is identical to the router's.
  - **Firmware:** a random 300 KB "firmware" was uploaded, and the router's check rejected it ("Invalid image type"), so Flash stayed disabled. Cancel deleted the file.
  - **Restore:** a non-backup file was refused and deleted.
  - **Services:** restarting `tinymdns` from the page gave it a new process ID.
  - **Processes:** the list matched `top`, with sorting, the filter and the kernel-thread toggle working. A throwaway `sleep` started on the router was killed from the page and was gone afterwards. Terminate on `rpcd` showed the "this page depends on it" warning, and was cancelled.

**Not run, because they would disrupt the LAN or the router:**
- saving real Wi-Fi or network changes;
- changing the password (it's also the SSH password);
- restart, restore, flashing and factory reset.

The commands behind them are standard (`rpc-sys` from the 15.05.1 packages, `sysupgrade`, `/sbin/reboot`), and the parts around them were tested as above.
