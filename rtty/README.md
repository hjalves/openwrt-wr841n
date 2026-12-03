# rtty: web terminal into the router (no TLS)

[rtty](https://github.com/zhaojh329/rtty) 9.2.1 on the router connects out to an `rttys` server on the LAN, which serves a web terminal into the router: **http://192.168.0.2:5913/** (asus-arch). The router shows as `wr841n`; opening it gives the router's normal login prompt.

**Installed 2026-12-01** in the router's writable area, as a procd service (`/etc/init.d/rtty`, enabled at boot), and added to the firmware build, so the next flash carries it.

| | |
|---|---|
| `rtty` | 66 KiB stripped (67,892 bytes), SHA-256 `b141c804…bff6e4f54`. Built in: libev 4.33 and inih r58; links only to the router's uClibc, `libutil`, `libm`, `libgcc_s` |
| `login/login` | 7.6 KiB (7,608 bytes), SHA-256 `5e047bda…9d4da6a1`: a minimal `login(1)`, which this OpenWrt lacks (see below) |
| Flash | about 40 KB in the writable area (until it's in the firmware image) |
| Server | `rttys` 5.6.0, the author's Docker image, on asus-arch |

## No TLS: what that means

Everything between the router, `rttys` and your browser crosses the LAN in plain text: the terminal session, the password typed at the login prompt, transferred files. **LAN only.** Because of that:
- a password is always required: rtty starts `login`, never a shell directly (its `-f`/`--shell` options aren't used);
- **everything else rtty can do for the server is disabled or restricted** (`patches/0002-…`, below): stock rtty would run commands as root, open the serial console and proxy HTTP and TCP without any login on the router. TCP is only allowed to the router's own SSH server, which has its own login;
- `rttys` accepts the router only with a device token (`token:` in its config, `rtty.main.token` on the router);
- the web interface itself has no password (like the router's other pages): anyone on the LAN can open it and reach the login prompt. With the features above disabled, that's as far as it gets.

**What rttys can ask of rtty, and what this build does:**

| Feature | Stock rtty | This build |
|---|---|---|
| Terminal | a pseudo-terminal running `login` | same: needs the router's password |
| File transfer | started from inside a logged-in terminal (`rtty -R`/`-S`) | same |
| Execute command (`/api/cmd`) | runs a command **as any user named, root included, without a password** | refused: "operation not permitted" |
| Serial ports | opens a serial port, e.g. `ttyATH0`, the console, which gives a root shell without a password | refused (dropped) |
| HTTP proxy (`/api/web`) | fetches pages from addresses the router can reach, its own `127.0.0.1` included | refused (dropped) |
| TCP forwarding (rttys shares, `rtterm nc`) | tunnels TCP to any address the router can reach | **only to `127.0.0.1:22`**, the router's SSH server; anything else gets "open failed" |

Each refusal is logged on the router once per type (`refused 'http' from the server (disabled in this build)`).

**History:** the first install, on 2026-12-01 at 22:10, had stock rtty's features. At about 22:23 a test through `rttys` ran `id` as root on the router without a password; rtty was stopped at once (22:23:38) and restarted at 22:33 with this build. Neither stock rtty nor `rttys` logs remote commands or proxy requests, so that window can't be checked for them. The router's log shows only terminal sessions in it: my tests, and others at 22:17 that went through `login`.

A TLS build was measured on 2026-11-15: mbedTLS 3.6 made it 214 KiB.

## The parts

**Router: `rtty`** with two patches.

`patches/0002-restrict-server-features.patch` keeps the terminal and file transfer, allows TCP only to `127.0.0.1:22`, and disables the rest (table above): remote commands get rtty's own "permission denied" reply, and serial and HTTP messages are dropped. The unused code drops out of the binary (76,148 → 67,892 bytes). Until 2026-12-02 it also dropped all TCP (then named `0002-disable-commands-proxies-serial.patch`).

`patches/0001-reconnect-backoff-quiet-log.patch`: asus-arch sleeps for hours, and stock rtty retried every 5–14 s with two error lines per try, about 500 lines an hour, which would flood the router's small in-RAM log. Now:
- it waits 5 s, then doubles up to **60 s** between tries, back to 5 s once connected;
- it logs the disconnect and "retrying quietly" once, nothing while retrying, and "connected again" when it's back.

Tested by stopping `rttys` for 90 s: two lines on the drop, none while retrying, and it re-registered 52 s after `rttys` came back.

**Router: `login`.** rtty runs `login` (found with `which`) on each terminal's pseudo-terminal, but this OpenWrt's BusyBox has no `login` or `su`, so the terminal failed ("the program 'login' is not found"; `rttys` shows `/error/full`). `login/login.c` is installed as `/usr/bin/login`:
- it asks for a user name and password, and checks them with `crypt()` against `/etc/shadow` (root's MD5-crypt hash);
- three tries, a 3 s pause after a wrong one, 60 s to finish;
- empty, locked or missing passwords are refused, and `login -f` is never allowed;
- every attempt is logged (`authpriv`: `failed login for 'root'`, `root logged in on /dev/pts/0`). A failed attempt names the account only if it exists (`failed login for an unknown user name` otherwise), because an unknown "user name" is often a password typed into the wrong field: the first version logged one that way;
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

**SSH through rtty (since 2026-12-02, 09:28):** real SSH to the router through the rtty link, with [rtterm](https://github.com/hjalves/rtterm) 0.2.0's `nc` as `ProxyCommand`. Only SSH's encrypted traffic then crosses the internet, and SSH checks the router's host key, so this replaces the missing TLS:

```
# ~/.ssh/config
Host wr841n
    User root
    ProxyCommand ssh atom rtterm nc wr841n 127.0.0.1:22
    KexAlgorithms diffie-hellman-group14-sha1
    HostKeyAlgorithms ssh-rsa
```

The last two lines are needed for this router's dropbear 2015.67 (as in `router-ssh/`). Then `ssh wr841n`, `scp file wr841n:/tmp/`, `ssh -L 8080:127.0.0.1:80 wr841n` (the web pages at http://localhost:8080/), `ssh -D 1080 wr841n` (a SOCKS proxy into the home LAN). For this, the router's dropbear listens on all addresses, `127.0.0.1` included: its `Interface 'lan'` option was removed (the image's default config has none). With the WAN port bridged into the LAN, that adds only loopback.

Tested from the VM through atom over the internet: `ssh` (login and a command in 5.3 s, most of it SSH's key exchange), `scp` of 1 MB each way (15 s up, 7.6 s down, identical), `ssh -L` to `admin.html` (0.5 s). On the LAN, through a test rtterm: `scp` of 2 MB in 9.3 s up and 4.4 s down (direct SSH: 3.9 s down; the router's CPU is the limit), `ssh -D` to the Huawei's page, and `127.0.0.1:80` and `192.168.0.1:80` refused, with a log line on the router.

**Since 2026-12-02, 09:09: rtterm on atom, over the internet.** The router connects to `home.hjalves.dev` (37.189.51.203, atom's network; port 5912 forwarded to atom), with atom's own token. Terminal: `ssh -t atom rtterm connect wr841n`. atom's rtterm is the Debian package (`rtterm` 0.1.0-1). **The link now crosses the internet without TLS:** the terminal session, including the password typed at the login prompt, can be read on the way. Tested: registration, and a full login and logout through atom. asus-arch's rtterm (below) was removed on 2026-12-02 (package, service, token, user).

**Since 2026-12-01, 23:00: [rtterm](https://github.com/hjalves/rtterm) instead of rttys.** Our own terminal-only server: the device's terminal in your own terminal, `ssh -t asus-arch rtterm connect wr841n` (`~.` disconnects), no web interface. It speaks the same protocol on the same port with the same token, so the router needed no change. Installed on asus-arch as an Arch package (`rtterm` 0.1.0, from its PKGBUILD) running `rtterm.service`; `dk` is in the `rtterm` group. The Docker rttys is stopped with its auto-restart off, kept for rollback (`docker update --restart=unless-stopped rttys && docker start rttys` after `systemctl disable --now rtterm`). The rttys setup below is kept for reference.

## Raspberry Pi: `rpi/`

`rpi/` builds the same rtty (same source and both patches) as a Debian package, natively on the Pi, and keeps the result: `rpi/rtty_9.2.1-2_armhf.deb` (armhf, built on the Pi 1 under Raspbian 13).

- **From the workstation:** `rtty/rpi/build-on-pi.sh [host]` (default host `rpi`) copies what's needed to `~/src/rtty` on the Pi, builds there over SSH (about 2½ minutes on a Pi 1) and brings the `.deb` back into `rpi/`. Rebuilds give the same `rtty` binary; only the package's timestamps change.
- **On the Pi itself:** in a copy of `rtty/`, `sh rpi/build-deb.sh`. It needs `gcc`, `make`, `curl`, `patch` and `dpkg-deb`.
- **Install:** `sudo apt install ./rtty_9.2.1-2_armhf.deb`.

The package installs:
- `/usr/sbin/rtty`;
- `rtty.service`, which runs `rtty --conf /etc/rtty/rtty.ini`;
- an example config. On first install it becomes `/etc/rtty/rtty.ini` (root-only, as it holds the token), and nothing starts until you set `id`, `host` and `token` and run `systemctl enable --now rtty`.

The settings sit in that file rather than on the command line, so the token isn't visible in `ps`. It uses the device's own `login`, and has no TLS. Never set `username` in the file: rtty would then skip the login prompt.

**64-bit time on 32-bit ARM:** Debian 13 builds with a 64-bit `time_t` there. libev, set up for the router by `ev-config.h`, reads the clock with the raw 32-bit `clock_gettime` system call into a 64-bit `timespec`, so every timer fired at once: rtty reported "register timeout" right after connecting, and reconnected in a tight loop. `rpi/ev-config.h` uses the C library's `clock_gettime()` instead (package revision 2).

**Installed on the Raspberry Pi 1** (`rpi`, Raspbian 13, armv6) on 2026-12-02 as `rtty_9.2.1-2_armhf.deb`, connected to rtterm on atom (`home.hjalves.dev`, atom's token) as device `rpi`. On atom, `ssh rpi` goes through it (`~/.ssh/config`: `ProxyCommand rtterm nc rpi 127.0.0.1:22`). Tested through atom: the Pi's login prompt with `rtterm connect rpi`; SSH from the VM with `ProxyCommand ssh atom rtterm nc rpi 127.0.0.1:22`, by key; the host key matched the Pi's; it stayed registered through its heartbeats. Minor: when a terminal opens, the Pi's rtty may log "read from pty failed: Resource temporarily unavailable" (a non-blocking read with nothing to read yet, logged as an error); it's harmless.

## Build

From the workspace root, with the OpenWrt SDK in `toolchain/` (see the top-level README):

```sh
make -C rtty fetch   # unpack the sources into rtty/src/ (git-ignored), verify them, apply patches/ in order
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
- **Disabled features,** through `rttys` with this build: `/api/cmd` (`id` as root) answered "operation not permitted"; `/api/serial-ports` got no answer (rttys gave up after 10 s); `/api/web` to `127.0.0.1:80`, followed from inside the rttys container to its proxy port, timed out with nothing. The router logged each refusal once. The terminal test above was repeated with this build: same result.
