# rtty: web terminal into the router (no TLS)

[rtty](https://github.com/zhaojh329/rtty) 9.2.1 on the router connects out to an `rttys` server on the LAN, which serves a web terminal into the router: **http://192.168.0.2:5913/** (asus-arch). The router shows as `wr841n`; opening it gives the router's normal login prompt.

**Installed 2026-12-01** in the router's writable area, as a procd service (`/etc/init.d/rtty`, enabled at boot), and added to the firmware build, so the next flash carries it.

| | |
|---|---|
| `rtty` | 74 KiB stripped (76,148 bytes), SHA-256 `4d500aab…7985aa0c`. Built in: libev 4.33 and inih r58; links only to the router's uClibc, `libutil`, `libm`, `libgcc_s` |
| `login/login` | 7.5 KiB: a minimal `login(1)`, which this OpenWrt lacks (see below) |
| Flash | about 40 KB in the writable area (until it's in the firmware image) |
| Server | `rttys` 5.6.0, the author's Docker image, on asus-arch |

## No TLS: what that means

Everything between the router, `rttys` and your browser crosses the LAN in plain text: the terminal session, the password typed at the login prompt, transferred files. **LAN only.** Because of that:
- a password is always required: rtty starts `login`, never a shell directly (its `-f`/`--shell` options aren't used);
- `rttys` accepts the router only with a device token (`token:` in its config, `rtty.main.token` on the router);
- the web interface itself has no password (like the router's other pages): anyone on the LAN can open it and reach the login prompt, no further.

A TLS build was measured on 2026-11-15: mbedTLS 3.6 made it 214 KiB.

## The parts

**Router: `rtty`** with two changes (`patches/0001-reconnect-backoff-quiet-log.patch`). asus-arch sleeps for hours, and stock rtty retried every 5–14 s with two error lines per try, about 500 lines an hour, which would flood the router's small in-RAM log. Now:
- it waits 5 s, then doubles up to **60 s** between tries, back to 5 s once connected;
- it logs the disconnect and "retrying quietly" once, nothing while retrying, and "connected again" when it's back.

Tested by stopping `rttys` for 90 s: two lines on the drop, none while retrying, and it re-registered 52 s after `rttys` came back.

**Router: `login`.** rtty runs `login` (found with `which`) on each terminal's pseudo-terminal, but this OpenWrt's BusyBox has no `login` or `su`, so the terminal failed ("the program 'login' is not found"; `rttys` shows `/error/full`). `login/login.c` is installed as `/usr/bin/login`:
- it asks for a user name and password, and checks them with `crypt()` against `/etc/shadow` (root's MD5-crypt hash);
- three tries, a 3 s pause after a wrong one, 60 s to finish;
- empty, locked or missing passwords are refused, and `login -f` is never allowed;
- every attempt is logged (`authpriv`: `failed login for 'root'`, `root logged in on /dev/pts/0`);
- on success it starts the user's shell as a login shell.

**Router: config** `/etc/config/rtty` (root-only; holds the token):

| Option | Default | |
|---|---|---|
| `enabled` | `1` | |
| `host`, `port` | `192.168.0.2`, `5912` | the `rttys` server |
| `id`, `description` | `wr841n`, `OpenWrt (TL-WR841N)` | how it shows in `rttys` |
| `token` | – | `rttys`'s device token; set on the router only: `uci set rtty.main.token='…'; uci commit rtty` |
| `heartbeat` | `30` | seconds |

**asus-arch: `rttys`.** The upstream repositories (`zhaojh329/rtty` and `zhaojh329/rttys`) disappeared from GitHub in late 2026. `rttys` runs from the author's Docker Hub image, pinned by digest (version 5.6.0, built 2026-09-30). Its source is in Go's module proxy (`github.com/zhaojh329/rttys/v5@v5.6.0`, in the public checksum database). It accepts rtty protocol 3 and newer, and rtty sends 6.

```sh
# /etc/rttys/rttys.conf on asus-arch: addr-dev :5912, addr-user :5913, token
docker run -d --name rttys --restart unless-stopped -p 5912:5912 -p 5913:5913 \
  -v /etc/rttys/rttys.conf:/etc/rttys/rttys.conf:ro \
  zhaojh329/rttys@sha256:730c592759fcd86622c9de66e18406e54d0b169f31b81cb5a12695a1cf73e50a -c /etc/rttys/rttys.conf
```

While asus-arch sleeps there's no terminal; rtty reconnects within a minute of it waking.

## Build

From the workspace root, with the OpenWrt SDK in `toolchain/` (see the top-level README):

```sh
make -C rtty fetch   # unpack the sources into rtty/src/ (git-ignored), verify them, apply patches/
make -C rtty         # build rtty/rtty and rtty/login/login
```

On the ARM64 VM, prefix both with `QEMU_LD_PREFIX=/opt/x86_64-root`. The build is reproducible: clean rebuilds give the same SHA-256.

**Sources:**

| Source | Version | Where |
|---|---|---|
| rtty | commit `b0429e7` (v9.2.1 + 3 commits, 2026-11-07), with its `buffer` and `log` submodules | `rtty-b0429e7.tar.gz` in this folder (SHA-256 checked), since upstream is gone. No `ssl` submodule, images or Chinese docs |
| libev | 4.33 | downloaded, SHA-256 checked |
| inih | r58 | downloaded, SHA-256 checked |

**How it's built:** the sources are only compiled; libev's `configure` and rtty's CMake are never run. `ev-config.h` and `config.h` replace them:
- **`ev-config.h`:** libev uses epoll, eventfd, signalfd and inotify, which this kernel (3.18) and uClibc support. The Linux AIO and io_uring backends are off.
- **`config.h`:** rtty's version, without `SSL_SUPPORT`.
- **`O_PATH`:** uClibc 0.9.33's headers lack it, so it's defined as `010000000`, the value in this kernel's `asm-generic/fcntl.h`, which MIPS uses.

## Install

```sh
./router-ssh/copy rtty/rtty router:/usr/sbin/rtty
./router-ssh/copy rtty/login/login router:/usr/bin/login
./router-ssh/copy rtty/files/rtty.init router:/etc/init.d/rtty
./router-ssh/copy rtty/files/rtty.config router:/etc/config/rtty
./router-ssh/connect "chmod 755 /usr/sbin/rtty /usr/bin/login /etc/init.d/rtty; chmod 600 /etc/config/rtty; \
  uci set rtty.main.token='…'; uci commit rtty; /etc/init.d/rtty enable; /etc/init.d/rtty start"
```

## Tested (2026-12-01)

- **Registration:** `rttys` logged `device 'wr841n' registered, group '' proto 6, heartbeat 30s`; the web interface lists it with 192.168.0.254 and its description.
- **Terminal,** in headless Chromium at `/rtty/wr841n`: `OpenWrt login:`; a wrong password gave "Login incorrect" after 3 s and a log line; the right one gave `root@OpenWrt:~#` on `/dev/pts/0`; `exit` closed the session (`delete tty`).
- **Reconnect:** see "The parts" above.
