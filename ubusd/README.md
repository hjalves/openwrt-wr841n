# ubusd: message-queue fix for OpenWrt 15.05's ubus

**Status:** **installed 2026-12-01** as part of the firmware image (`/sbin/ubusd`, see the [firmware README](../firmware/README.md), "Third flash"). On the real bus, the test below then answered all 300 calls, and uhttpd survived the parallel load that used to make it fail (204 and 170 requests, all answered).

## The problem

Under load the router's web server (uhttpd) sometimes stopped answering: replies stopped partway, the weather page stayed stuck without data, calls that are allowed got "Access denied", and once uhttpd looped at 100% CPU, ignored SIGTERM and served nothing until it was killed (see the [uhttpd watchdog](../firmware/README.md)).

## Root cause: ubusd drops messages

ubusd is the message bus every daemon and uhttpd's `/ubus` talk through. The router runs ubus `f361bfa` (2015-05-25), as shipped with OpenWrt 15.05.1. There, each client has a fixed queue of **32 messages** for what can't be written to its socket at once. When it's full, `ubus_msg_enqueue()` **silently drops** the message: no error, no disconnect. A client waiting for a dropped reply waits forever. Upstream fixed this in 2021 (`4becbd6`, "convert tx_queue to linked list"), whose description is the same: "a client that is waiting for those messages will block indefinitely".

uhttpd is the client most likely to fall behind (it copies and sends large replies), and every symptom follows from a dropped reply:

| Dropped reply | What uhttpd does | Seen as |
|---|---|---|
| object lookup (`ubus_lookup_id`) | waits with **no timeout**; libubus polls with timeout 0 (a busy loop) and clears the stop flag on every pass | the 100% CPU hang that ignored SIGTERM |
| access check, data part (status still delivered) | treats the call as not allowed | "Access denied" on an allowed call |
| access check, status | waits up to 30 s, and the single-threaded server serves nothing meanwhile | replies stopping partway; pages stuck |

**Proof on the router.** `test/ubusdrop.c` registers a `test` object on a separate ubusd and makes N asynchronous calls, optionally not reading the replies for a while:

| Test | Original ubusd | Patched ubusd |
|---|---|---|
| 300 small calls (~1 KB), client pauses 2 s | 61 answered, **239 never** | 300 |
| 300 small calls, client reads at once | 269 answered, **31 never** | 300 |
| 15 calls of ~50 KB, pause 2 s | 15 | 15 |
| 40 calls of ~50 KB, pause 2 s | 19 answered, **21 never** | 40 |

The same 61-of-300 result came from the router's real ubusd with `weather status` calls.

## The patch

`0001-ubusd-tx-queue-backport.patch`, against `f361bfa`. It backports, by hand (upstream has since split `ubusd.c`), only fixes to the transmit and receive framing:

- **`4becbd6`, `c736e47`, `4fc532c`, `27839f8`, `8bb523a`:** the queue becomes a linked list, limited to 1 MB per client (`UBUS_MAX_MSGLEN`, as upstream), with correct byte accounting.
- **`09d2df4`, `17f7861`:** enqueueing checks for allocation failure; if a message that is already partly on the wire can't be queued, the client is disconnected instead of being sent a broken stream.
- **`588baa3`/`713e9d1`, `b35b2bc`, `b1b783c`:** retry writes on `EINTR`, treat `EACCES` like `EAGAIN`, and keep writing until the socket is full.
- **`c09e4f0`, `d8fec00`:** a queued copy of a shared message keeps its header (it was zeroed, so the client received a corrupt message) and takes over its file descriptor.
- **`ab1bffd`:** when a message header arrives in pieces, the rest was read to a wrong address (`&cl->hdrbuf + offset` counts in whole structs).

Left out on purpose: the 2016 switch of the message header to network byte order (`5dfd3c1`), which would make ubusd incompatible with the 2015 libubus every program on the router uses; ACLs, monitoring and other features.

**Costs:** 224 bytes more code. Memory now follows what is queued instead of being cut at 32 messages: in the 40 × 50 KB test the test ubusd reached 1.6 MB, released afterwards. A client that falls more than 1 MB behind still loses whole messages, as upstream.

## Building and testing

```sh
QEMU_LD_PREFIX=/opt/x86_64-root ubusd/build.sh    # ubusd/ubusd and ubusd/ubusdrop
```

The script clones ubus, checks out `f361bfa`, applies the patch and builds with the 15.05.1 SDK. Its output is reproducible (same MD5 on every build).

To compare ubusd builds without touching the router's bus, run them on a test socket:

```sh
./ubusd -s /tmp/test.sock &
./ubusdrop serve /tmp/test.sock &
./ubusdrop call /tmp/test.sock 300 2 small     # N, seconds without reading, small|big
```

## Installing

ubusd is the router's core message bus: procd starts it first, and netifd, rpcd, uhttpd and our daemons all depend on it, so replacing it means a reboot. It is built into the firmware image: `firmware/build.sh` installs `ubusd/ubusd` as `/sbin/ubusd`, over the ubus package's file. If a build ever failed to start, failsafe mode (reset button during boot) would start without the writable area; flashing the previous image is the way back.

## Other uhttpd problems found (not fixed)

From reading uhttpd `fe01ef3f` (2015-11-08), the router's version:
- **Blocking calls:** every `/ubus` request makes two synchronous ubus calls first (object lookup, access check). The server is single-threaded, so it serves nothing during them, and replies to other requests are processed inside the wait, sharing the global response buffer.
- **No timeout on lookups:** `ubus_lookup_id()` has none, and libubus then busy-polls. With the patched ubusd a lookup reply is no longer lost, but nothing else bounds that wait.
- **Memory per reply:** a reply is held about five times: ubus blob, response blob, JSON string, a `malloc` copy from the printf path, and unlimited 256-byte write buffers. That's 2.5–3 MB for a 500 KB reply. `malloc` failures in the stream buffers aren't checked.
- **Stuck connections:** a connection whose timeout fires with output still pending is never closed (upstream `88ba2fa7`, 2020).

The ~42 KB reply pages in huawei-trafficd and weatherd, the smaller reads in `admin.html` and the watchdog stay in place either way.
