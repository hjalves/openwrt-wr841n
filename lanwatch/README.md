# lanwatch: devices on the network

A small "Fing"-like service for the OpenWrt access point. It lists every device it can see on the LAN, with name, maker, IP, MAC address, and when each was first and last seen; devices first seen in the last 24 hours are highlighted. The page is **http://192.168.0.254/devices.html** (also linked from the landing page), and the data is available on ubus as `lanwatch`.

| | |
|---|---|
| Daemon | `lanwatch`, 44 KiB stripped (45,284 bytes; the Huawei lease reader added about 6.6 KB, presence about 1.8 KB, the Wi-Fi signal history about 6.7 KB, custom names 64 bytes of file size) |
| Links to | only libraries already on the router: `libubus`, `libubox`, `libiwinfo`, `libgcc_s`, uClibc |
| Vendor table | `/usr/share/lanwatch/oui.bin`, 29 KB |
| Page | `/www/devices.html`, about 35 KB, with the presence timeline, the Wi-Fi signal chart and the rename editor |
| Flash used | about 28 KiB in total on install |
| RAM | about 840 KiB RSS, mostly shared libraries. The device table itself is at most 35 KB (256 × 140 bytes); presence takes 36 KB more (2,048 periods and 256 open ones, 16 bytes each), the Wi-Fi signal history up to 129 KB (8,192 buckets of 16 bytes and 32 open ones), touched only as it fills: 880 KiB RSS at the start |
| Installed | 2026-11-15, enabled at boot (`/etc/init.d/lanwatch`) |

## How it finds devices

This router is a bridge on the same network segment as every other device (the Huawei is the gateway). So it receives everyone's **broadcast and multicast** traffic, even from devices on the Huawei's own Wi-Fi. It never logs into the Huawei.

**Passive** (no traffic generated): a raw socket on `br-lan`, with a kernel packet filter so only these protocols reach the daemon:

| Protocol | What it gives |
|---|---|
| ARP | MAC and IP of anything that talks |
| DHCP | the requesting device's **hostname** (option 12) and vendor class (option 60, e.g. `android-dhcp-14`, `MSFT 5.0`); the server's ACK gives the assigned IP |
| mDNS | names a device announces for itself (`MacBook.local`), the `model=` of `_device-info` records, and reverse-lookup answers |
| SSDP / UPnP | the `SERVER:` header of TVs, consoles and media boxes |
| NetBIOS | replies to our name queries (Windows names) |
| Any IPv4 broadcast | that its sender exists, with its MAC and IP. The contents aren't read. Some devices ignore ARP and ping but keep broadcasting announcements; a Fine Offset weather station on this LAN broadcasts to UDP port 59387 every 2 seconds |

The socket asks the kernel for **all-multicast** reception (`PACKET_MR_ALLMULTI`). Without it, multicast for groups nobody on the router has joined (SSDP's 239.255.255.250, for example) is dropped before the socket sees it.

**Active, and gentle:**
- **ARP sweep:** every `sweep` seconds (default 300), one ARP request per address in the subnet, 20 ms apart. That's about 5 seconds for a /24, and it catches quiet devices. Larger subnets are limited to the /24 around the router.
- **Name queries:** after each sweep, for devices that answered but still have no name, it sends a NetBIOS node-status query and an mDNS reverse lookup sent straight to the device. Each device is asked at most once an hour.
- **Google Cast:** one multicast question for `_googlecast._tcp` per sweep. Cast devices use random host names but give their real name (`fn=`) and model (`md=`) in that service's TXT record.
- **UPnP:** one SSDP `M-SEARCH` for `upnp:rootdevice` per sweep. Many TVs, media boxes, consoles, printers, NAS boxes and routers only advertise when asked, and their answers carry no name. The name is in the standard UPnP **device description** at the answer's `LOCATION` URL. lanwatch fetches that description (an HTTP GET) and reads `<friendlyName>` (as the name) and `<modelName>` (as the details), for example `[TV] Samsung` / `UE32K5500`.
  - **Who gets fetched:** a `LOCATION` is used only if it points back to the device that sent it, at a LAN address. That's what stops a device directing the router to some other host.
  - **Limits:** one request at a time, a 3-second timeout, at most 16 KB read, and each device at most once a day.
  - **How replies are read:** they come from random source ports, so they're read on lanwatch's own UDP socket and matched to the device by IP. Unsolicited SSDP `NOTIFY` announcements are seen on the raw socket as before.

**The Huawei's DHCP leases (optional):** if a Huawei address and its admin password are configured, lanwatch reads the Huawei's DHCP client list once an hour (`huawei_every`), with the host name each client sent. See "Names from the Huawei" below.

**This access point's own Wi-Fi clients** come from `libiwinfo` (the associated-station list), including their signal strength.

**Names** come from the best source available, in this order:
1. the router's own hostname (for itself);
2. DHCP, as seen here;
3. the Huawei's DHCP lease names;
4. Google Cast name;
5. UPnP `friendlyName`;
6. mDNS name;
7. mDNS reverse lookup;
8. NetBIOS;
9. random-identifier mDNS names such as `c9a655a3-…`, used only when nothing else exists.

**Placeholder DHCP hostnames are ignored:** `localhost`, `localhost.localdomain`, `(none)`, `none`, `unknown` and `null` are treated as if no hostname was sent. Samsung's Tizen TVs, for example, send `localhost`, which used to outrank the TV's real UPnP name (`[TV] Samsung`); once the TV got a static address it stopped asking for DHCP, so the placeholder could never be replaced. Placeholders already in the saved device list are dropped when it's loaded (since 2026-12-01).

A name is replaced only by a source of the same or higher rank, so a device renamed through its usual source (for example its next DHCP request) shows the new name, but a name from a source that has gone silent stays until a source of the same rank or better says otherwise. Such a stale name can be reset or replaced by hand (see Custom names below).

**Details** come from: an mDNS model or Cast model, then the UPnP `modelName`, then the SSDP server header, then the DHCP vendor class, then "default gateway" for the router's default route.

**Vendor:** looked up in a built-in table of **10,551 MAC prefixes from 74 consumer and networking brands**, generated by `tools/mkoui.py` from nmap's IEEE-derived `nmap-mac-prefixes`. A device using a **private (randomised) MAC**, as current phones do per Wi-Fi network, has no maker in its address, so it's shown as "Private address".

**Online** means seen within the last two sweeps (plus a minute).

## Names from the Huawei

The Huawei B310s-22 lists its DHCP clients only to an admin session, so this needs its password. Once every `huawei_every` seconds (default 3600; the first read is a minute after start), lanwatch:
1. gets a session cookie and token from `/api/webserver/SesTokInfo`;
2. logs in at `/api/user/login` with `password_type` 4: the password is sent as `base64(sha256hex(user + base64(sha256hex(password)) + token))`, never in clear;
3. reads `/api/dhcp/dhcp-host-info`: `ClientName`, `ClientHw` (MAC), `ClientIp` and lease time for each client;
4. logs out.

**How names are used:**
- **Only devices lanwatch already knows** get names: a lease alone doesn't make a device appear, or count as seen.
- **Ranking:** these names rank just below DHCP names seen by lanwatch itself, so the two don't take turns when they disagree. For example, the Mac hosting a VM: the VM's DHCP requests travel with the Mac's address.
- **Placeholders** such as `localhost` are ignored, as for DHCP.

**Safety:**
- **A refused login** (Huawei errors `1080xx`) stops it until lanwatch restarts, because the Huawei locks out repeated failures. `status` says so.
- **Other failures** wait for the next hour.
- **Concurrent sessions:** a second admin session doesn't end the first, as tested on 2026-12-01, so this doesn't log you out of the Huawei's web page.

**Password:** set it on the router only: `uci set lanwatch.main.huawei_password='…'; uci commit lanwatch; /etc/init.d/lanwatch restart`. The init script passes it in the environment (`LANWATCH_HUAWEI_PASSWORD`), not on the command line where `ps` would show it; lanwatch copies it and wipes the original. `/etc/config/lanwatch` is then readable by root only (`chmod 600`).

**`status`** has a `huawei` section: host, enabled, interval, last try and last success, leases read, names set, and the last error.

**Firmware notes:** `lan/HostInfo`, the endpoint most HiLink tools use, answers "not supported" on this firmware. The Python library `huawei-lte-api` 3.0.0 can't log in to it (its new SCRAM login is reported as a wrong password); 2.0.1 can. The responses may leave the connection open, so lanwatch reads exactly `Content-Length` bytes.

## Storage

The device list (first and last seen, names, details) is kept in RAM and saved to `state_file` (default `/srv/lanwatch/devices.dat` on flash):
- when a **new** device appears, at most once every 10 minutes;
- once a day if anything changed;
- on stop.

It's a few KB (140 bytes per device), rewritten whole and atomically, so flash wear is negligible. Keeping it on flash means a reboot doesn't make every device look new. Set `state_file` to `''` to keep it in RAM only.

**Forgetting old devices (since 2026-12-01):** at every sweep, devices not seen for `expire_days` (default **30**) are dropped from the list. Devices with a **private (random) MAC address** go after `expire_private_days` (default **7**): phones and computers pick a new random address per network or from time to time, so an old one rarely comes back, and its entry would just linger as a duplicate. 0 turns either off. The router's own entry is never dropped. Nothing is dropped while the clock looks unset (before 2020), or for a device "seen" later than the current time, which can happen just after a reboot, before NTP. Each one is logged (`forgetting <MAC> (<name>), not seen for N days`), `status` reports `forgotten` since start, and the shorter list is saved at the next sweep. The first run on the router forgot six private-MAC entries 7–14 days old: two named "iPhone" and "Mac", an old "claude-sandbox", "Galaxy-S21-5G", and two without names.

The table holds up to **256 devices**. When full, the device seen longest ago is replaced, never the router's own entry. A flood of fake MAC addresses from a hostile machine on the LAN can push real devices out; they come back at the next sweep.

## Presence (since 2026-12-07)

When each device was online, for the timeline on the Devices page:
- **Periods:** a device's current period starts at its first sighting after a gap. When it's next seen after a gap longer than the "online" window (two sweeps plus a minute, 11 minutes), the period from its start to the last sighting is closed. So the timeline and the online dot always agree, and the resolution is about the sweep interval (5 minutes). A phone that sleeps through more than 11 minutes shows a gap.
- **Storage:** closed periods go into one ring shared by all devices, 2,048 entries, oldest overwritten first: more than a week for the ~30 devices here. RAM only. With `-P` (the init script uses `/tmp/lanwatch-presence.dat`) the ring and the open periods are written when lanwatch stops and read back when it starts, so a restart keeps them; a reboot loses them, like the other RAM histories. A forgotten device's open period is dropped. Nothing is recorded while the clock looks unset.
- **`presence {since?, mac?}`:** per device (only devices still in the list), its periods as `[start, end]` pairs, oldest first, from `since` (default: the last 24 hours). The last pair is the current period: `end` is the last sighting, and the device is online if that is within `gap` seconds of `now`. Replies stop at about 36 KB (`"truncated": true`), for the 2015 uhttpd.

The page draws one row per device with a bar per period, for 24 hours or 7 days; hovering or focusing a bar shows its length and times.

## Custom names (since 2026-12-08)

The ✎ button next to each name on the Devices page opens a small editor:
- **Save** sets a **custom name**. It outranks every automatic source, so nothing replaces it; the device shows "custom name". Any text up to 47 bytes (UTF-8, so accents and emoji work), without control characters.
- **Reset to automatic** (or saving an empty name) clears the name and lets the device be asked again: name queries go out at once if it has an IP, and the next name heard from any source wins, even a lower-ranked one. DHCP names come back when the device next asks for an address; the Huawei's names within the hour.
- **Login:** renaming is the only change this page can make, so it asks for the router password the first time, then uses that session for the rest of the browser tab (the same session key as the admin page, so a tab already logged into the admin page doesn't ask). The anonymous ACL doesn't include `rename`; a logged-in root session can call it through the admin page's ACL.
- **Storage:** custom names are kept in the device list (`devices.dat`), which is saved at once after every change. A device with a custom name is never forgotten by `expire_days`.
- **Limit:** the name belongs to the MAC address, so a phone that picks a new private address shows up as a new, unnamed device.

```sh
ubus call lanwatch rename '{"mac":"aa:bb:cc:dd:ee:ff","name":"Living-room TV"}'
ubus call lanwatch rename '{"mac":"aa:bb:cc:dd:ee:ff"}'     # reset to automatic
```

## Wi-Fi signal (since 2026-12-08)

The signal of this access point's own Wi-Fi clients over time, to find weak spots and devices that struggle:
- **Readings:** every minute lanwatch reads the client list from the radio (`iwinfo` assoclist: signal of the last frame, and the transmit rate). This used to happen once per sweep; seeing Wi-Fi clients every minute also makes their presence more exact.
- **Buckets:** the readings go into a five-minute bucket per client: lowest, highest and average signal, and the average rate in Mbit/s. A finished bucket moves into one ring shared by all clients, **8,192 buckets**, oldest overwritten first: 7 days for 4 clients connected all the time, more in practice, since phones come and go. Nothing is recorded while the clock looks unset.
- **Storage:** RAM only, written to and read from the `-P` presence file with the presence periods (file version 2; a version 1 file still loads, without signal history). So a restart or flash (with the file copied back) keeps it; a reboot loses it.
- **`signal {mac?, since?, step?}`:** without `mac`, a summary per client since `since` (default: the last 24 hours): `buckets`, `avg`, `min`, and the latest bucket's time and average (`last`, `last_avg`). With `mac`, `points` as `[start, avg, min, max, rate]`, oldest first, grouped into `step`-second points (a multiple of 300, default 300). The newest 480 points at most (`"truncated": true` if more), about 33 KB, for the 2015 uhttpd: the page asks for 5-minute points for a day and 30-minute points for a week.

The page shows one device at a time, picked from a list; it starts on the weakest of the clients connected now, and the "Wi-Fi −54 dBm" link in the device list opens that device. The line is the average and the band the lowest to highest reading, with dashed lines at −67 dBm (good above) and −80 dBm (weak below). A gap means the device wasn't connected. Pointing, or the arrow keys, show the time, the signal and the rate.

## ubus

| Method | Returns |
|---|---|
| `devices` | `{"devices": [...]}`, as listed below |
| `status` | interface, address, device / online / new counts, sweep interval and count, last sweep, frames seen, signal buckets, state file and last save |
| `presence` | when each device was online (see Presence above); arguments `since` (Unix time) and `mac`, both optional |
| `signal` | Wi-Fi signal history (see Wi-Fi signal above); arguments `mac`, `since` and `step`, all optional |
| `rename` | sets (`name`) or resets (no or empty `name`) a device's name (see Custom names above); argument `mac`; logged-in sessions only. Returns `mac`, `name`, `name_source` |

Each device in `devices` has:
- **Always:** `mac`, `private_mac`, `first_seen`, `last_seen`, `online`, `new`, `seen_via`.
- **When known:** `ip`, `name` and `name_source` (`custom` for a name set by hand), `vendor`, `info` and `info_source`, `wifi_signal`.

An rpcd ACL allows **anonymous** read of the four read methods, like the traffic data, so anyone on the LAN can see the list (which any LAN scanner app could find anyway). Nothing can be changed through it: `rename` needs a login.

```sh
ubus call lanwatch devices
curl -s http://192.168.0.254/ubus -H 'Content-Type: application/json' \
  --data '{"jsonrpc":"2.0","id":1,"method":"call","params":["00000000000000000000000000000000","lanwatch","devices",{}]}'
```

## Configuration

`/etc/config/lanwatch`:

| Option | Default | |
|---|---|---|
| `enabled` | `1` | |
| `interface` | `lan` | logical network; its bridge device is looked up from netifd |
| `wifi` | `wlan0` | this AP's Wi-Fi interface, for client signal (`''` = none) |
| `sweep` | `300` | seconds between ARP sweeps (60 or more) |
| `state_file` | `/srv/lanwatch/devices.dat` | `''` = RAM only |
| `expire_days` | `30` | forget devices not seen for this many days (`0` = never) |
| `expire_private_days` | `7` | the same for private (random) MAC addresses |

## Limitations

- **Sleeping phones:** they answer ARP only now and then, so they may show without an IP or as offline until they wake.
- **Private MAC addresses:** a phone that resets its private address appears as a new device. Fing has the same problem. The old entry is forgotten after `expire_private_days`.
- **Unnamed devices:** a device that never says its name (many IoT devices) stays "Unknown". Names from the Huawei's DHCP list help, but only when the device sent one.
- **Shared MACs:** devices that share a MAC address are merged into one entry; the IP shows whichever was seen last. This VM is an example: Wi-Fi bridging gives it its host Mac's MAC.
- **Silent devices:** a device that never sends anything (no ARP, no broadcast, no DHCP) can't be seen at all.
- **IPv4 only.** No port scanning.

## Build and install

```sh
make -C lanwatch                                                     # OpenWrt SDK in ../toolchain
python3 lanwatch/tools/mkoui.py /usr/share/nmap/nmap-mac-prefixes lanwatch/files/oui.bin   # regenerate the vendor table
```

Copy to the router with `router-ssh/copy`, then on the router:

```sh
cp lanwatch /usr/sbin/ && chmod 755 /usr/sbin/lanwatch
mkdir -p /usr/share/lanwatch && cp oui.bin /usr/share/lanwatch/
cp lanwatch.init /etc/init.d/lanwatch && chmod 755 /etc/init.d/lanwatch
cp lanwatch.config /etc/config/lanwatch
cp lanwatch.acl.json /usr/share/rpcd/acl.d/lanwatch.json
cp devices.html /www/
/etc/init.d/lanwatch enable && /etc/init.d/lanwatch start
/etc/init.d/rpcd restart        # loads the ACL; logs out open LuCI sessions
```

**Uninstall:**

```sh
/etc/init.d/lanwatch stop; /etc/init.d/lanwatch disable
rm -r /usr/sbin/lanwatch /usr/share/lanwatch /etc/init.d/lanwatch /etc/config/lanwatch \
      /usr/share/rpcd/acl.d/lanwatch.json /www/devices.html /srv/lanwatch
/etc/init.d/rpcd restart
```

## Verification performed (2026-11-15)

- **Custom names (2026-12-08),** on the router, on a leftover unnamed test entry (`00:00:aa:bb:cc:dd`), left unnamed again afterwards: `"  Sala – câmara  "` saved trimmed, as `custom`, with `devices.dat` rewritten at once, and still there after a restart; refused with invalid argument: 48 bytes, a control character, a missing `mac`; an unknown MAC gives not found; the anonymous session gets "Access denied". In headless Chromium, desktop and a phone in dark mode: Save without a password asks for it, a wrong one says so, the right one saves and the row shows "custom name"; the next edit doesn't ask again; Reset brings back "Unknown"; a dead session asks for the password again. No script errors, no sideways scrolling.
- **Wi-Fi signal (2026-12-08),** on the router: 5 clients got a bucket at the first reading; `step` 299 and a malformed `mac` are refused (invalid argument); a restart wrote the version 2 file (636 bytes) and loaded the buckets back; a version 1 file from the previous build loaded its presence periods. 880 KiB RSS. The anonymous call answers after an rpcd restart. The page, with a day and a week of synthetic readings put into the `signal` replies (everything else real), on desktop and a phone in dark mode: the device list, the line and band, a gap for the hours away, the hover and arrow-key tooltips, the 7-day view, and the device-list link selecting its device; no script errors and no sideways scrolling.
- **Presence (2026-12-07):** built natively and run on the VM's LAN interface with a 60-second sweep (a 3-minute gap): a device that answered at 22:10:09, then not until 22:14:09, got the period 22:10:09–22:10:09 closed and a new one opened, which grew to 22:17:09. Stopping wrote the file and starting read it back; a malformed `mac` is refused (invalid argument). On the router: 860 KiB RSS, the anonymous call answers once rpcd has been restarted (a reload didn't apply the new ACL), and the page, with a day and a week of sample periods injected into the reply, drew 9 rows and 44 bars on desktop and on a phone in dark mode, with tooltips and no sideways scrolling.

- **Test bed:** two isolated network namespaces on the VM, with the daemon built with AddressSanitizer and UBSan, and a Python simulated LAN sending raw frames from 7 fake devices. All checks passed, three runs in a row:
  - iPhone via DHCP hostname (beating its mDNS name);
  - ESP32 via mDNS reverse lookup;
  - Windows via NetBIOS;
  - LG TV via SSDP;
  - Pixel with a private MAC via DHCP and the server's ACK;
  - MacBook via mDNS with `model=`;
  - Google Cast via `fn=` / `md=`;
  - vendors, the router itself, and the namespace host found by the ARP sweep.
- **Bugs found and fixed while testing:**
  - multicast for unjoined groups was dropped, fixed with all-multicast;
  - the parsers rejected every sender for the first 2 seconds, until the interface address was read, fixed by reading it at startup;
  - a stray `?` from a carriage return in SSDP headers;
  - the router's own entry could be evicted from a full table.
- **Restart:** all 8 test devices came back with identical first-seen times, names, details, vendors and IPs.
- **Fuzzing:** 20,000 mutated ARP, DHCP, mDNS, SSDP and NetBIOS frames, a third of them from random source MACs. No crash and no sanitizer report; the table stopped at 256 and kept the router's entry.
- **UPnP addition** (same test bed, with two fake UPnP devices on their own `macvlan` interfaces):
  - **Name and model:** `[TV] Living &amp; Room` was decoded to `[TV] Living & Room`, with model `UE32K5500`.
  - **Cross-host trick:** a device answering with a `LOCATION` on another host was never fetched (0 requests).
  - **Hostile servers:** a 64 KB description, a server that never answers (3 s timeout) and broken XML were all handled without harm.
  - **Regression:** the earlier discovery and fuzz tests still pass with no sanitizer reports.
  - **Bugs fixed:**
    - the first version missed every search reply, because they come from random ports, as a capture of the real Samsung TV confirmed. They're now read on the UDP socket;
    - a 16 KB buffer was being stored in the binary, which grew to 44 KiB; it's now reserved at startup instead.
  - **On the LAN:** the Samsung TV became `[TV] Samsung` / `UE32K5500`, and the Huawei `Huawei router`.
- **Broadcast sightings** (same test bed):
  - a device that ignores ARP but broadcasts was listed with its IP;
  - a broadcaster from another subnet got no IP recorded;
  - multicast to unrelated groups was ignored;
  - discovery and fuzz tests still pass with no sanitizer reports.

  On the LAN, this found the weather station at `192.168.0.200` (`98:cd:ac:22:63:32`, Espressif). It answers neither ARP nor ping, so neither lanwatch's sweep nor `nmap` had found it. Its announcement also carries its name (`EasyWeather-WIFI6332`), but decoding that format would be specific to one maker's stations, so lanwatch doesn't.
- **On the LAN:** results compared with an `nmap -sn -PR -T3` ARP scan from the VM.
  - Every device `nmap` found was also found by lanwatch.
  - lanwatch also found a Wi-Fi client that never answered ARP, through this AP's station list.
  - Names came through mDNS reverse lookups (`Owen`, `claude-sandbox`, `asus-arch`) and Google Cast (`Chromecast`).
