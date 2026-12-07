# alertd: push alerts from the router

alertd watches what the router's daemons already collect and sends push notifications to a phone through [ntfy](https://ntfy.sh): when the internet goes down (reported when it's back, with the times), when it's degraded or drops to 3G, when the public IP changes, when a new device joins the LAN, when the weather station goes silent, and so on.

**Status:** **installed on the router on 2026-12-07** (writable area: `/usr/sbin/alertd`, `/etc/init.d/alertd` enabled, `/etc/config/alertd` root-only with the owner's topic), and tested there with a simulated outage. Not yet in the firmware build.

| | |
|---|---|
| Binary | `alertd`, 132 KiB stripped (135,140 bytes), mostly BearSSL (linked statically). Links only to the router's `libubus`, `libubox`, uClibc and `libgcc_s` |
| RAM on the router | about 800 KB resident; available memory dropped by about 260 KB when it started. Each send forks a child for a few seconds |
| A send | 2.6 s from the router to ntfy.sh (DNS, TLS 1.2, request and answer) |
| Flash | the binary, an init script and `/etc/config/alertd`; nothing written at run time (state lives in RAM) |

```text
huawei.traffic ─┐
lanwatch ───────┼─ ubus (every 60 s) ─▶ alertd: rules ─▶ queue (RAM) ─▶ forked child ─HTTPS─▶ ntfy ─▶ phone
weather ────────┤
/proc/meminfo ──┘
```

## How it works

1. **Polling:** every `interval` (60 s), asynchronous ubus calls to `huawei.traffic` (`latest`, `status`), `lanwatch` (`status`, and `devices` when its counts change or every 5 minutes) and `weather` (`latest`, `status`), each aborted after 2 s, plus `/proc/meminfo` and the free space on `/overlay` (`statvfs`). A daemon that doesn't answer only turns its rules off, with one log line ("… isn't answering"), and one when it's back. The object IDs are looked up once and cached.
2. **Rules:** each is a small state machine: ok → pending (the condition holds, waiting out its duration) → firing (problem message queued) → resolved (resolution message queued, back to ok), with a 30-minute cooldown after resolving (not for the internet rule). Every message carries the time of the event, since it may arrive later.
3. **Queue:** up to 16 messages in RAM. When it's full the oldest is dropped, and the next message delivered says "(N earlier alerts dropped)". If a rule's problem message is still unsent when it resolves, both become one message, e.g. "Internet back. Down 20:07–20:08 (1 min): no internet (pings failed)".
4. **Sending:** one message at a time, by a forked child (DNS, TCP, TLS and the request can't block the event loop or ubus), within 30 s. It reports back through a pipe. A 2xx answer means delivered; a 4xx other than 429 means the server rejects it, so the message is dropped (and logged); anything else is retried after 30 s, doubling to 10 minutes, and at once when the internet rule resolves.
5. **Clock:** nothing is sent before the clock is set (2020 or later), since certificate dates can't be checked; messages wait in the queue.

## Rules

Defaults in brackets; each can be turned off in `/etc/config/alertd`.

| Rule | Condition | Messages |
|---|---|---|
| `internet` [on, 3 min] | huawei-trafficd's `failures` ≥ 3 ("Huawei router not answering (the powerline or the Huawei is down)"), or the latest sample (less than 3 intervals old) has `conn_status` ≠ 901 ("LTE disconnected"), or pings were sent and none answered ("no internet (pings failed)") | "Internet down since 14:02: …" (usually only deliverable after recovery), then "Internet back. Down 14:02–14:19 (17 min): …" |
| `degraded` [on] | over the last 10 fresh samples (at least 5): loss > 20% or average RTT > 500 ms; clears below 5% and 300 ms. Samples where every ping failed belong to the `internet` rule and are left out | "Internet degraded: 34% loss, 820 ms" / "Internet normal again" |
| `network_type` [on, 10 min] | not LTE (network type 19 or 101) | "Dropped to 3G since 14:02" / "Back on LTE" |
| `signal` [off] | 30-minute average below `rsrp_below` (dBm) or `sinr_below` (dB); clears 2 above | "Weak LTE signal: RSRP −118 dBm, SINR −2 dB (30 min average)" |
| `public_ip` [on] | huawei-trafficd's public IP changes (not the first value after start) | "Public IP changed: a.b.c.d → e.f.g.h" (low priority) |
| `new_device` [on] | lanwatch reports a device first seen after alertd started (or after the newest one already handled). Private (random) MACs only with `new_device_private 1`. At most 5 messages per check, then "N more new devices" | "New device on the LAN at 14:02: name (vendor), 192.168.0.150, aa:bb:cc:dd:ee:ff" |
| `weather_silent` [on, 30 min] | the station's last upload is older than that | "Weather station silent since 14:02" / "Weather station back" |
| `frost`, `gust`, `rain` [off] | `temp ≤ frost_below`, `gust ≥ gust_above`, `rain_rate ≥ rain_above`, in weatherd's units (0.1 °C, 0.1 m/s, 0.1 mm/h); clears one unit beyond; 1 h cooldown; no "over" message | "Frost warning: 1.5 °C outside", "Strong wind: gusts of 72 km/h", "Heavy rain: 12.0 mm/h" |
| `low_memory` [on, 5 min] | `MemAvailable` below `low_memory_kb` (3072) | "Router low on memory: 2.1 MB available" / "Router memory back to normal" |
| `low_flash` [on, 2 min] | free space on the writable flash (`/overlay`) below `low_flash_kb` (200); clears at 50% above it. The overlay fills in jumps (installs, copied files), not slowly, so the hold is a fixed 2 minutes. When it's full, `uci commit` fails, so settings no longer save | "Router flash nearly full: 180 KB free of 1.1 MB. Settings may fail to save." / "Router flash space back to normal (688 KB free of 1.1 MB)" |
| `watch_online`, `watch_offline` [empty] | lists of MACs. lanwatch calls a device online when it was seen in its last two sweeps (about 11 minutes); going offline also waits `offline_minutes` (5) more, so a dozing phone doesn't flap. Nothing fires until lanwatch has swept twice since it started (after a restart every device starts as "not seen"); the state then is the baseline. While any device is watched, lanwatch's device list is read every check. At most 16 devices | "phone (Apple) is online at 21:38: 192.168.0.150, aa:bb:…" / "macbook (Apple) went offline: last seen 21:26, 192.168.0.105, 14:7f:…" |
| `boot` [on] | at start, the router has been up less than 10 minutes | "Router restarted at 14:02 (up 2 min)" |

Device names come from the LAN and are untrusted: they're cleaned to valid UTF-8 without control characters, and JSON-escaped.

## ntfy

Messages are published as JSON to the server's root, as ntfy documents ("To publish as JSON, you must PUT/POST to the ntfy root URL"):

```
POST / HTTP/1.1
Host: ntfy.sh
Content-Type: application/json
Authorization: Bearer <token>        (only with a token)
Connection: close

{"topic":"…","title":"Router: Internet back","message":"…","priority":3,"tags":["white_check_mark"]}
```

The JSON body carries non-ASCII text, which HTTP headers handle badly. A self-hosted server works too (`server 'http://raspberrypi:8080'`, plain HTTP on the LAN, or HTTPS with `ca_file`).

**TLS:** BearSSL, TLS 1.2 only (ntfy.sh accepts it: ECDHE-ECDSA-AES128-GCM), with real certificate validation (`br_x509_minimal`, unlike gemgate's trust on first use) and SNI. The built-in trust anchors (`ta.h`) are **ISRG Root X1 and X2**: ntfy.sh's chain on 2026-12-07 was its certificate → Let's Encrypt `YE2` → `Root YE` → ISRG Root X2, cross-signed by X1. They also cover most self-hosted servers with Let's Encrypt certificates. `ca_file` (PEM) adds more, read by the sending child. `mkta.sh` regenerates `ta.h` from `roots/` with BearSSL's `brssl`; the PEMs came from the build host's CA store, and their SHA-256 fingerprints match Let's Encrypt's published ones (X1 `96:BC:EC:06:…`, X2 `69:72:9B:8E:…`).

## ubus object `alertd`

| Method | Arguments | |
|---|---|---|
| `status` | none | rules (state, since, detail), whether each source answers, the queue (key, time, title), sends ok/failed, the last send's time and result, the retry delay, the server, the topic's first 4 characters, and each watched device (`mac`, `online_alert`, `offline_alert`, `state`: unknown, online or offline, `since`, `away_since` while waiting out `offline_minutes`) |
| `send` | `message`, `title` (optional), `priority` (1–5, optional) | queues a message, for scripts: `ubus call alertd send '{"title":"Backup","message":"done"}'` |
| `test` | none | queues a test notification |

There's **no rpcd ACL** for it: only root on the router and logged-in admin sessions (whose ACL allows everything) can call it, so nobody on the LAN can send through it.

## Configuration

`/etc/config/alertd` (see `files/alertd.config` for every option and its default). Set at least `topic`: long and random, since anyone who knows it can read the messages (`head -c 18 /dev/urandom | base64 | tr '+/' '-_'`), and subscribe to it in the ntfy app. Then `chmod 600 /etc/config/alertd`.

**Secrets:** the init script passes `topic` and `token` in the environment (`ALERTD_TOPIC`, `ALERTD_TOKEN`), not on the command line where `ps` would show them; alertd copies and wipes them, and logs neither. procd still shows a service's environment in `ubus call service list`, which only root and admin sessions can call, as for lanwatch's Huawei password; they can read `/etc/config` anyway.

## Build

```sh
gemgate/fetch-bearssl.sh                         # BearSSL, shared with gemgate (pinned commit)
QEMU_LD_PREFIX=/opt/x86_64-root make -C alertd   # alertd/alertd for the router
```

The Makefile reuses `gemgate/bearssl` and gemgate's MIPS build of it. `make native` builds `alertd-native` for tests on the build host, against libubox and ubus built natively at the router's versions (`NATIVE=` their install prefix) and BearSSL's native build.

## Install

```sh
./router-ssh/copy alertd/alertd router:/usr/sbin/alertd
./router-ssh/copy alertd/files/alertd.init router:/etc/init.d/alertd
./router-ssh/copy alertd/files/alertd.config router:/etc/config/alertd
./router-ssh/connect 'chmod 755 /usr/sbin/alertd /etc/init.d/alertd; chmod 600 /etc/config/alertd'
# set the topic: uci set alertd.main.topic='…'; uci commit alertd
./router-ssh/connect '/etc/init.d/alertd enable; /etc/init.d/alertd start'
```

## Tested (2026-12-07)

**Natively on the VM**, against a mock `huawei.traffic`, `lanwatch` and `weather` (replies from JSON files, refreshed every 2 s, with a "hang" mode) on a private `ubusd`, and a stand-in ntfy server (HTTP, and HTTPS with a throwaway CA) that logs each request and answers with a chosen status, checks every 10 s:

- **Request:** `POST /`, `Content-Type: application/json`, `Authorization: Bearer …`, and the JSON fields as above. The topic and token were gone from `/proc/<pid>/environ` and absent from the command line and the log.
- **Internet outage**, with the server failing too (500): the rule fired after its duration, the send failed and was set to retry in 30 s; on recovery the unsent problem became one message, "Internet back. Down 20:07–20:08 (1 min): no internet (pings failed)", sent at once. Also with "Huawei router not answering" (start time = the last successful sample). The first run also reported "Internet degraded: 80% loss" right after the outage; samples where every ping failed are now left out of `degraded`.
- **Degraded, 3G, public IP:** "Internet degraded: 22% loss, 87 ms"; "Dropped to 3G since 20:09", then "Back on LTE"; "Public IP changed: … → …" at priority 2.
- **New devices:** a name with a quote, a backslash and a newline arrived escaped and readable; a private MAC was ignored; a device with no name or IP read "unknown, no IP"; 7 at once gave 5 messages and "2 more new devices". Two bugs found and fixed: the device list was refreshed only every 5 minutes (counts compared against themselves), and IPs and MACs were cut 3 characters short by the text cleaner.
- **Weather station silent** 90 s (limit 1 min) and back; **frost** and **low memory** fired once and stayed firing while their conditions held.
- **A hung daemon** (`huawei.traffic latest` never answering): polling went on, lanwatch still reported a new device, `status` answered in 3–5 ms, one log line.
- **Watched devices** (2026-12-07; the mock lanwatch given `online`, `last_seen` and `sweeps`): with lanwatch at 1 sweep, both devices stayed "unknown" and nothing fired; at 5 sweeps the baseline (one online, one offline) sent nothing. A device configured as `AA-BB-CC-00-00-01` matched lanwatch's lowercase MAC. Coming online alerted at once; offline for 25 s with `offline_minutes 1` sent nothing; offline for good alerted after the minute, with lanwatch's last-seen time; back online alerted again; a device only on `watch_online` going offline sent nothing. A malformed MAC stops alertd with "bad option". On the router, through the admin page: ticking the Chromecast gave both lists and a watched device "online"; unticking removed the lists.
- **A restarted daemon** (found after the 2026-12-07 flash, fixed then): a restarted daemon registers its ubus object under a new ID. A call to the old ID fails at once with "not found", and alertd kept the stale ID, so that source stayed off until alertd itself restarted (only a timeout cleared the ID). Now any failed call clears it. On the router, huawei-trafficd and weatherd were restarted while alertd ran: one poll later both were "isn't answering", the next one "answers again".
- **Queue:** 20 messages while the server answered 500: 16 kept, 4 dropped, retries after 30 s and then 60 s; once it answered 200, the first message was "message 5 (4 earlier alerts dropped)" and all 16 arrived.
- **HTTPS:** without `ca_file`, the test server's certificate was refused (BearSSL error 62, not trusted) and the message kept for retry; with `ca_file`, delivered. A 400 answer dropped the message.

**ntfy.sh:** one test message each from the VM and from the router; reading the topic back (`/json?poll=1&since=all`) returned the title, message, priority and tags as sent.

**On the router,** from `/tmp`: 792 KB resident at start (`MemAvailable` 13,460 → 13,200 KB), 804 KB later; all three sources answering; a send to ntfy.sh in 2.6 s; the sending child peaked at about 800 KB.

**Installed on the router** with the init script: alertd runs with neither the topic on its command line nor in its environment, all three sources answer, and the test notification reached the owner's phone.

**Simulated outage on the router** (the powerline adapter also powers the router, so unplugging it wasn't an option): reject routes for the ping targets (1.1.1.1, 8.8.8.8) and ntfy.sh's three addresses, for about 6 minutes. That affects only the router's own traffic; the LAN's devices use the Huawei directly.

| Time | |
|---|---|
| 20:28:04 | routes added |
| ~20:30 | first sample with no ping answered; rule pending |
| 20:32:41 | after 3 minutes: "Internet down since 20:29: no internet (pings failed)" queued; sending failed ("Network is unreachable"), retried after 30 s, 60 s, 120 s |
| 20:34:12 | routes removed |
| 20:34:41 | the next sample answered; rule resolved; the unsent problem and its resolution became one message |
| 20:34:42 | delivered at once, despite the 2-minute backoff: "Internet back. Down 20:29–20:34 (5 min): no internet (pings failed)" |

No "degraded" alert followed. Not reproduced on the router: the Huawei itself disappearing ("Huawei router not answering"), tested natively.

**Low flash on the router:** with `low_flash_kb 300`, a 450 KB random file written to the overlay (free space 684 → 272 KB): pending at the next check, firing 2 minutes later, delivered (200). The file deleted: resolved at the next check (688 KB free), delivered. A first try with 400 KB left exactly 300 KB free, which isn't below the threshold, so nothing fired, as intended.
