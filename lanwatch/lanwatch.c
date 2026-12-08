/*
 * lanwatch: list the devices on the LAN, like a tiny "Fing", for a small
 * OpenWrt access point. Exposed on ubus as "lanwatch".
 *
 * Discovery:
 *  - passive: a raw socket on the LAN bridge with a BPF filter for ARP,
 *    DHCP (hostname, vendor class), mDNS (names, reverse answers, device
 *    model), SSDP (SERVER header) and NetBIOS replies;
 *  - active: a slow ARP sweep of the subnet every few minutes, then name
 *    queries (NetBIOS node status, unicast mDNS reverse lookup) for devices
 *    without a name, at most once an hour each;
 *  - this access point's own Wi-Fi clients (signal) via libiwinfo.
 *
 * Every received frame is untrusted: all parsing is bounds-checked and
 * names are reduced to printable ASCII.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <linux/filter.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#ifndef NO_IWINFO
#include <iwinfo.h>
#endif
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <libubox/usock.h>
#include <libubox/utils.h>

#define MAX_DEV        256
#define NAME_LEN       48
#define INFO_LEN       64
#define SWEEP_GAP_MS   20       /* between ARP requests in a sweep */
#define NAME_RETRY     3600     /* seconds between name queries per device */
#define NEW_SECONDS    86400    /* "new" = first seen within a day */
#define SAVE_MIN_GAP   600      /* at most one save per 10 min for new devices */
#define STATE_MAGIC    0x4c574456u /* "LWDV" */
#define STATE_VERSION  2u  /* v2: renumbered name/info sources */

/* How a device was seen (bit flags). */
enum { V_ARP = 1, V_DHCP = 2, V_MDNS = 4, V_SSDP = 8, V_NBNS = 16, V_WIFI = 32, V_SELF = 64, V_BCAST = 128 };
static const char *const via_names[] = { "arp", "dhcp", "mdns", "ssdp", "netbios", "wifi", "self", "broadcast" };

/* Name sources, in increasing priority. */
/* Values are stored in the state file, so new sources are appended; their
 * ranking is in name_prio[] / info_prio[]. */
enum { N_NONE, N_MDNS_ID, N_NBNS, N_MDNS_REV, N_MDNS, N_CAST, N_DHCP, N_SELF, N_UPNP, N_HUAWEI, N_USER };
static const char *const name_src_names[] = { "", "mdns-id", "netbios", "mdns-reverse", "mdns", "cast", "dhcp", "self", "upnp", "huawei-dhcp", "custom" };
/* Ranks: custom (set with "rename") > self > DHCP seen here > the Huawei's DHCP leases > Cast > UPnP > mDNS > ... */
static const uint8_t name_prio[] = { 0, 1, 2, 3, 4, 6, 8, 9, 5, 7, 10 };

/* Info sources, in increasing priority. */
enum { I_NONE, I_GATEWAY, I_DHCP, I_SSDP, I_MODEL, I_SELF, I_UPNP };
static const char *const info_src_names[] = { "", "route", "dhcp-vendor", "ssdp", "mdns-model", "self", "upnp-model" };
static const uint8_t info_prio[] = { 0, 1, 2, 3, 5, 6, 4 };  /* UPnP model: above SSDP, below mDNS model */

static uint8_t nprio(uint8_t src) { return src < sizeof(name_prio) ? name_prio[src] : 0; }
static uint8_t iprio(uint8_t src) { return src < sizeof(info_prio) ? info_prio[src] : 0; }

struct dev {
	uint8_t mac[6];
	uint8_t name_src, info_src;
	uint32_t ip;              /* network order, 0 = unknown */
	uint32_t first_seen, last_seen;
	uint32_t name_tried;      /* last name query sent */
	uint8_t via;
	int8_t signal;            /* dBm on our Wi-Fi, 0 = not associated here */
	uint8_t vendor;           /* vendor table index + 1; 0 = none or not known */
	uint8_t pad;
	char name[NAME_LEN];
	char info[INFO_LEN];
};

/* ---- configuration ---- */
static const char *cfg_if = "br-lan";
static const char *cfg_wifi = "wlan0";
static const char *cfg_state;               /* NULL = no persistence */
static const char *cfg_oui = "/usr/share/lanwatch/oui.bin";
static unsigned cfg_sweep = 300;            /* seconds */
static unsigned cfg_expire = 30;            /* days unseen before a device is forgotten; 0 = never */
static unsigned cfg_expire_private = 7;     /* ... for private (random) MACs, which rarely return */
static unsigned forgotten;                  /* devices forgotten since start */
static const char *cfg_socket;

/* ---- state ---- */
static struct dev devs[MAX_DEV];
static unsigned ndev;
static int ifindex;
static uint8_t my_mac[6];
static uint32_t my_ip, my_mask;             /* network order */
static uint32_t last_save, unsaved_new;
static bool dirty;
static uint32_t sweeps, sweep_last;
static unsigned frames_seen;

static uint32_t now_s(void)
{
	return (uint32_t)time(NULL);
}

/* ---- presence: when each device was online ----
 * A device's current period is open from its first sighting after a gap; when it is next
 * seen after a gap longer than the "online" window (two sweeps plus a minute), the period
 * [start, last_seen] is closed into a ring shared by all devices, oldest overwritten first.
 * RAM only; with -P the ring and the open periods are written to a file (in /tmp) when
 * lanwatch stops and read back at start. */
#define SPAN_MAX       2048
#define PRES_MAGIC     0x4c575052u /* "LWPR" */
#define PRES_VERSION   2u  /* v2: Wi-Fi signal buckets after the presence data */
#define MIN_VALID_TIME 1577836800u /* 2020: before that the clock isn't set */

struct span { uint8_t mac[6], pad[2]; uint32_t start, end; };
static struct span spans[SPAN_MAX];   /* closed periods, a ring */
static unsigned nspans, span_head;    /* span_head: the next slot to write */
static struct span opens[MAX_DEV];    /* the current period per device (end unused) */
static unsigned nopen;
static const char *cfg_presence;

static struct span *open_find(const uint8_t *mac)
{
	unsigned i;

	for (i = 0; i < nopen; i++)
		if (!memcmp(opens[i].mac, mac, 6))
			return &opens[i];
	return NULL;
}

static void span_close(const uint8_t *mac, uint32_t start, uint32_t end)
{
	struct span *s = &spans[span_head];

	memcpy(s->mac, mac, 6);
	s->pad[0] = s->pad[1] = 0;
	s->start = start;
	s->end = end;
	span_head = (span_head + 1) % SPAN_MAX;
	if (nspans < SPAN_MAX)
		nspans++;
}

/* The device is being forgotten: drop its open period (its closed ones age out) */
static void presence_forget(const uint8_t *mac)
{
	struct span *o = open_find(mac);

	if (o)
		*o = opens[--nopen];
}

/* d is seen now; call before d->last_seen is updated */
static void presence_seen(const uint8_t *mac, uint32_t last_seen, uint32_t now)
{
	struct span *o = open_find(mac);

	if (now < MIN_VALID_TIME)
		return;
	if (!o) {
		if (nopen == MAX_DEV)
			return;
		o = &opens[nopen++];
		memcpy(o->mac, mac, 6);
		o->start = now;
		return;
	}
	/* last_seen > now: the clock went back (e.g. at boot, before NTP); leave it */
	if (last_seen <= now && now - last_seen > cfg_sweep * 2 + 60) {
		if (last_seen >= o->start && last_seen >= MIN_VALID_TIME)
			span_close(mac, o->start, last_seen);
		o->start = now;
	}
}

/* ---- Wi-Fi signal history ----
 * This access point's own Wi-Fi clients are read every WIFI_EVERY seconds. The readings go
 * into a five-minute bucket per client (lowest, highest and average signal, average transmit
 * rate); a finished bucket moves into a ring shared by all clients, oldest overwritten first.
 * RAM only; saved and loaded with the presence file. */
#define WIFI_EVERY     60
#define SIG_STEP       300
#define SIG_MAX        8192
#define SIG_OPEN_MAX   32
#define SIG_POINTS     480     /* per reply: about 33 KB */

struct sigb { uint8_t mac[6]; int8_t avg, min, max; uint8_t rate, pad[2]; uint32_t start; };  /* 16 bytes */
struct sigo { uint8_t mac[6]; int8_t min, max; uint32_t start; int16_t sum; uint16_t rate_sum; uint8_t n, pad[3]; };
static struct sigb sigs[SIG_MAX];     /* finished buckets, a ring */
static unsigned nsigs, sig_head;
static struct sigo sigopen[SIG_OPEN_MAX];   /* the current bucket per client */
static unsigned nsigopen;

static int div_round(int sum, int n)   /* nearest, for either sign */
{
	return sum >= 0 ? (2 * sum + n) / (2 * n) : (2 * sum - n) / (2 * n);
}

static void sig_finish(const struct sigo *o, struct sigb *b)
{
	int r = div_round(o->rate_sum, o->n);

	memcpy(b->mac, o->mac, 6);
	b->avg = (int8_t)div_round(o->sum, o->n);
	b->min = o->min;
	b->max = o->max;
	b->rate = (uint8_t)(r > 255 ? 255 : r);
	b->pad[0] = b->pad[1] = 0;
	b->start = o->start;
}

/* A new reading round at now: close the buckets of an earlier period. */
static void sig_round(uint32_t now)
{
	uint32_t cur = now - now % SIG_STEP;
	unsigned i;

	for (i = 0; i < nsigopen; i++) {
		if (sigopen[i].start == cur)
			continue;
		if (sigopen[i].n) {
			sig_finish(&sigopen[i], &sigs[sig_head]);
			sig_head = (sig_head + 1) % SIG_MAX;
			if (nsigs < SIG_MAX)
				nsigs++;
		}
		sigopen[i--] = sigopen[--nsigopen];
	}
}

/* signal in dBm (< 0), rate in Mbit/s */
static void sig_add(uint32_t now, const uint8_t *mac, int signal, unsigned rate)
{
	struct sigo *o = NULL;
	unsigned i;

	if (now < MIN_VALID_TIME || signal >= 0 || signal < -127)
		return;
	for (i = 0; i < nsigopen && !o; i++)
		if (!memcmp(sigopen[i].mac, mac, 6))
			o = &sigopen[i];
	if (!o) {
		if (nsigopen == SIG_OPEN_MAX)
			return;
		o = &sigopen[nsigopen++];
		memset(o, 0, sizeof(*o));
		memcpy(o->mac, mac, 6);
		o->start = now - now % SIG_STEP;
		o->min = o->max = (int8_t)signal;
	}
	if (o->n == 255)
		return;
	if (signal < o->min)
		o->min = (int8_t)signal;
	if (signal > o->max)
		o->max = (int8_t)signal;
	o->sum = (int16_t)(o->sum + signal);
	o->rate_sum = (uint16_t)(o->rate_sum + (rate > 1000 ? 1000 : rate));
	o->n++;
}

/* The k-th bucket, oldest first; the current (unfinished) ones come last. */
static const struct sigb *sig_at(unsigned k, struct sigb *tmp)
{
	if (k < nsigs)
		return &sigs[(sig_head + SIG_MAX - nsigs + k) % SIG_MAX];
	sig_finish(&sigopen[k - nsigs], tmp);
	return tmp;
}

/* ------------------------------------------------------------------ */
/* Text helpers                                                       */
/* ------------------------------------------------------------------ */

/* Copy at most n bytes of untrusted text, keeping printable ASCII only. */
static void clean_copy(char *dst, size_t size, const uint8_t *src, size_t n)
{
	size_t i, o = 0;

	for (i = 0; i < n && o + 1 < size; i++) {
		uint8_t c = src[i];

		if (c == 0)
			break;
		dst[o++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
	}
	while (o && dst[o - 1] == ' ')
		o--;
	dst[o] = '\0';
}

static bool mac_valid(const uint8_t *m)
{
	static const uint8_t zero[6];

	return !(m[0] & 1) && memcmp(m, zero, 6) && memcmp(m, my_mac, 6);
}

static bool ip_in_lan(uint32_t ip)
{
	return ip && my_mask && (ip & my_mask) == (my_ip & my_mask) && ip != my_ip &&
	       ip != ((my_ip & my_mask) | ~my_mask) && ip != (my_ip & my_mask);
}

/* ------------------------------------------------------------------ */
/* Vendor table (see tools/mkoui.py)                                  */
/* ------------------------------------------------------------------ */

static uint8_t *oui_buf;
static size_t oui_len, oui_entries_off;
static uint32_t oui_count;
static uint16_t oui_name_off[256];
static unsigned oui_nv;

/* Load and validate the table once; on any problem vendors stay unknown. */
static void oui_load(void)
{
	FILE *f = fopen(cfg_oui, "rb");
	size_t off;
	unsigned v;

	if (!f)
		return;
	oui_buf = malloc(64 * 1024);
	if (oui_buf)
		oui_len = fread(oui_buf, 1, 64 * 1024, f);
	fclose(f);
	if (!oui_buf || oui_len < 12 || memcmp(oui_buf, "LWOUI1", 6))
		goto bad;
	oui_nv = oui_buf[6] | oui_buf[7] << 8;
	if (oui_nv > 255)
		goto bad;
	for (off = 8, v = 0; v < oui_nv; v++) {
		if (off >= oui_len || off + 1 + oui_buf[off] > oui_len)
			goto bad;
		oui_name_off[v] = (uint16_t)off;
		off += 1 + oui_buf[off];
	}
	if (off + 4 > oui_len)
		goto bad;
	oui_count = (uint32_t)oui_buf[off] | (uint32_t)oui_buf[off + 1] << 8 |
	            (uint32_t)oui_buf[off + 2] << 16 | (uint32_t)oui_buf[off + 3] << 24;
	oui_entries_off = off + 4;
	return;
bad:
	syslog(LOG_WARNING, "vendor table %s unusable; vendors unknown", cfg_oui);
	free(oui_buf);
	oui_buf = NULL;
	oui_nv = 0;
}

/* Vendor index + 1 for this MAC, or 0. */
static uint8_t oui_lookup(const uint8_t *mac)
{
	uint32_t want = (uint32_t)mac[0] << 16 | mac[1] << 8 | mac[2], cur = 0, i;
	size_t off = oui_entries_off;

	if (!oui_buf || (mac[0] & 2))
		return 0;  /* no table, or a locally administered (random) MAC */
	for (i = 0; i < oui_count && off < oui_len; i++) {
		uint32_t d = 0;
		int sh = 0;
		uint8_t v;

		while (off < oui_len && sh < 32) {
			uint8_t b = oui_buf[off++];

			d |= (uint32_t)(b & 0x7f) << sh;
			sh += 7;
			if (!(b & 0x80))
				break;
		}
		if (off >= oui_len)
			return 0;
		cur += d;
		v = oui_buf[off++];
		if (cur > want)
			return 0;  /* sorted: passed it */
		if (cur == want)
			return v < oui_nv ? (uint8_t)(v + 1) : 0;
	}
	return 0;
}

static void oui_name(uint8_t idx, char *out, size_t size)
{
	size_t p;

	out[0] = '\0';
	if (!idx || idx > oui_nv)
		return;
	p = oui_name_off[idx - 1];
	clean_copy(out, size, oui_buf + p + 1, oui_buf[p]);
}

/* ------------------------------------------------------------------ */
/* Device table                                                       */
/* ------------------------------------------------------------------ */

static struct dev *dev_find(const uint8_t *mac)
{
	unsigned i;

	for (i = 0; i < ndev; i++)
		if (!memcmp(devs[i].mac, mac, 6))
			return &devs[i];
	return NULL;
}

static struct dev *dev_by_ip(uint32_t ip)
{
	unsigned i;
	struct dev *best = NULL;

	for (i = 0; i < ndev; i++)
		if (devs[i].ip == ip && (!best || devs[i].last_seen > best->last_seen))
			best = &devs[i];
	return best;
}

/* A free slot, or (table full) the device seen longest ago, never the router itself. */
static struct dev *dev_alloc(void)
{
	unsigned i, oldest = MAX_DEV;
	struct dev *d;

	if (ndev < MAX_DEV) {
		d = &devs[ndev++];
	} else {
		for (i = 0; i < ndev; i++)
			if (!(devs[i].via & V_SELF) && (oldest == MAX_DEV || devs[i].last_seen < devs[oldest].last_seen))
				oldest = i;
		d = &devs[oldest];
		presence_forget(d->mac);
	}
	memset(d, 0, sizeof(*d));
	return d;
}

/* Find or add the device with this MAC; marks it seen now. */
static struct dev *dev_seen(const uint8_t *mac, uint8_t via)
{
	struct dev *d = dev_find(mac);
	uint32_t now = now_s();

	if (!d) {
		d = dev_alloc();
		memcpy(d->mac, mac, 6);
		d->first_seen = now;
		d->vendor = oui_lookup(mac);
		syslog(LOG_INFO, "new device %02x:%02x:%02x:%02x:%02x:%02x",
		       mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
		unsaved_new++;
	}
	if (!(d->via & V_SELF))
		presence_seen(d->mac, d->last_seen, now);
	d->last_seen = now;
	d->via |= via;
	dirty = true;
	return d;
}

static void dev_set_ip(struct dev *d, uint32_t ip)
{
	if (ip_in_lan(ip))
		d->ip = ip;
}

/* "c9a655a3-8cf0-b0f7-d50c-9b7e9cf7d00d": a random identifier, not a name. */
static bool looks_like_uuid(const char *s)
{
	int i;

	for (i = 0; i < 36; i++) {
		bool dash = i == 8 || i == 13 || i == 18 || i == 23;

		if (dash ? s[i] != '-' : !isxdigit((unsigned char)s[i]))
			return false;
	}
	return s[36] == '\0' || s[36] == '.';
}

/* DHCP hostnames that name nothing: firmware placeholders such as the
 * "localhost" of Samsung's Tizen TVs. Treated as if no hostname was sent, so
 * any real name (UPnP, Cast, mDNS...) can take the device's name. */
static bool placeholder_name(const char *s)
{
	static const char *const junk[] = { "localhost", "localhost.localdomain", "(none)", "none", "unknown", "null" };
	unsigned i;

	for (i = 0; i < sizeof(junk) / sizeof(junk[0]); i++)
		if (!strcasecmp(s, junk[i]))
			return true;
	return false;
}

static void dev_set_name(struct dev *d, const char *name, uint8_t src)
{
	char clean[NAME_LEN];
	size_t l;

	clean_copy(clean, sizeof(clean), (const uint8_t *)name, strlen(name));
	l = strlen(clean);
	if (l > 6 && !strcasecmp(clean + l - 6, ".local"))
		clean[l - 6] = '\0';
	if (src == N_MDNS && looks_like_uuid(clean))
		src = N_MDNS_ID;
	if ((src == N_DHCP || src == N_HUAWEI) && placeholder_name(clean))
		return;
	if (!clean[0] || nprio(src) < nprio(d->name_src))
		return;
	if (strcmp(d->name, clean) || d->name_src != src) {
		snprintf(d->name, sizeof(d->name), "%s", clean);
		d->name_src = src;
		dirty = true;
	}
}

static void dev_set_info(struct dev *d, const char *info, uint8_t src)
{
	char clean[INFO_LEN];

	clean_copy(clean, sizeof(clean), (const uint8_t *)info, strlen(info));
	if (!clean[0] || iprio(src) < iprio(d->info_src))
		return;
	snprintf(d->info, sizeof(d->info), "%s", clean);
	d->info_src = src;
}

/* ------------------------------------------------------------------ */
/* Persistence: whole table, written atomically, rarely              */
/* ------------------------------------------------------------------ */

typedef char dev_size_check[sizeof(struct dev) == 140 ? 1 : -1];

static void state_save(void)
{
	char tmp[PATH_MAX];
	uint32_t hdr[3] = { STATE_MAGIC, STATE_VERSION, ndev };
	FILE *f;

	if (!cfg_state || snprintf(tmp, sizeof(tmp), "%s.tmp", cfg_state) >= (int)sizeof(tmp))
		return;
	if (!(f = fopen(tmp, "wb"))) {
		syslog(LOG_WARNING, "cannot write %s: %s", tmp, strerror(errno));
		return;
	}
	if (fwrite(hdr, sizeof(hdr), 1, f) != 1 || fwrite(devs, sizeof(devs[0]), ndev, f) != ndev ||
	    fflush(f) != 0 || fsync(fileno(f)) != 0) {
		fclose(f);
		unlink(tmp);
		syslog(LOG_WARNING, "write to %s failed", tmp);
		return;
	}
	fclose(f);
	if (rename(tmp, cfg_state) != 0) {
		unlink(tmp);
		return;
	}
	last_save = now_s();
	unsaved_new = 0;
	dirty = false;
}

static void state_load(void)
{
	uint32_t hdr[3];
	FILE *f;
	unsigned i;

	if (!cfg_state || !(f = fopen(cfg_state, "rb")))
		return;
	if (fread(hdr, sizeof(hdr), 1, f) == 1 && hdr[0] == STATE_MAGIC && hdr[1] == STATE_VERSION) {
		ndev = (unsigned)fread(devs, sizeof(devs[0]), hdr[2] < MAX_DEV ? hdr[2] : MAX_DEV, f);
		for (i = 0; i < ndev; i++) {  /* never trust stored text blindly */
			devs[i].name[NAME_LEN - 1] = devs[i].info[INFO_LEN - 1] = '\0';
			devs[i].signal = 0;
			devs[i].via &= (uint8_t)~(V_WIFI | V_SELF);
			devs[i].vendor = oui_lookup(devs[i].mac);  /* table may have changed */
			if ((devs[i].name_src == N_DHCP || devs[i].name_src == N_HUAWEI) && placeholder_name(devs[i].name)) {
				devs[i].name[0] = '\0';   /* stored before placeholders were ignored */
				devs[i].name_src = N_NONE;
			}
		}
		syslog(LOG_INFO, "loaded %u devices from %s", ndev, cfg_state);
	}
	fclose(f);
	last_save = now_s();
}

static void presence_save(void)
{
	char tmp[PATH_MAX];
	uint32_t hdr[4] = { PRES_MAGIC, PRES_VERSION, nspans, nopen }, shdr[2];
	unsigned first = (span_head + SPAN_MAX - nspans) % SPAN_MAX, n1 = nspans;
	bool ok;
	FILE *f;

	if (!cfg_presence || snprintf(tmp, sizeof(tmp), "%s.tmp", cfg_presence) >= (int)sizeof(tmp) ||
	    !(f = fopen(tmp, "wb")))
		return;
	if (first + n1 > SPAN_MAX)   /* the ring wraps: oldest part first */
		n1 = SPAN_MAX - first;
	ok = fwrite(hdr, sizeof(hdr), 1, f) == 1 &&
	     fwrite(&spans[first], sizeof(spans[0]), n1, f) == n1 &&
	     fwrite(spans, sizeof(spans[0]), nspans - n1, f) == nspans - n1 &&
	     fwrite(opens, sizeof(opens[0]), nopen, f) == nopen;
	first = (sig_head + SIG_MAX - nsigs) % SIG_MAX;
	n1 = first + nsigs > SIG_MAX ? SIG_MAX - first : nsigs;
	shdr[0] = nsigs;
	shdr[1] = nsigopen;
	ok = ok && fwrite(shdr, sizeof(shdr), 1, f) == 1 &&
	     fwrite(&sigs[first], sizeof(sigs[0]), n1, f) == n1 &&
	     fwrite(sigs, sizeof(sigs[0]), nsigs - n1, f) == nsigs - n1 &&
	     fwrite(sigopen, sizeof(sigopen[0]), nsigopen, f) == nsigopen;
	if (fclose(f) != 0 || !ok || rename(tmp, cfg_presence) != 0)
		unlink(tmp);
}

static void presence_load(void)
{
	uint32_t hdr[4], shdr[2];
	unsigned i;
	bool all = false;
	FILE *f;

	if (!cfg_presence || !(f = fopen(cfg_presence, "rb")))
		return;
	if (fread(hdr, sizeof(hdr), 1, f) == 1 && hdr[0] == PRES_MAGIC && (hdr[1] == 1 || hdr[1] == PRES_VERSION) &&
	    hdr[2] <= SPAN_MAX && hdr[3] <= MAX_DEV) {
		nspans = (unsigned)fread(spans, sizeof(spans[0]), hdr[2], f);
		span_head = nspans % SPAN_MAX;
		if (nspans == hdr[2]) {
			struct span o;

			for (i = 0; i < hdr[3] && fread(&o, sizeof(o), 1, f) == 1; i++)
				if (dev_find(o.mac) && !open_find(o.mac) && nopen < MAX_DEV)   /* only devices still known */
					opens[nopen++] = o;
			all = i == hdr[3];
		}
		syslog(LOG_INFO, "loaded %u presence periods and %u open ones from %s", nspans, nopen, cfg_presence);
	}
	if (all && hdr[1] == 2 && fread(shdr, sizeof(shdr), 1, f) == 1 && shdr[0] <= SIG_MAX && shdr[1] <= SIG_OPEN_MAX) {
		nsigs = (unsigned)fread(sigs, sizeof(sigs[0]), shdr[0], f);
		sig_head = nsigs % SIG_MAX;
		if (nsigs == shdr[0])
			nsigopen = (unsigned)fread(sigopen, sizeof(sigopen[0]), shdr[1], f);
		for (i = 0; i < nsigopen; i++)
			if (!sigopen[i].n)   /* damaged: drop it */
				sigopen[i--] = sigopen[--nsigopen];
		syslog(LOG_INFO, "loaded %u Wi-Fi signal buckets", nsigs + nsigopen);
	}
	fclose(f);
}

/* ------------------------------------------------------------------ */
/* DNS (mDNS) parsing                                                  */
/* ------------------------------------------------------------------ */

/* Decode a possibly compressed name into dotted text. Pointers must go back. */
static bool dns_name(const uint8_t *p, size_t len, size_t *off, char *out, size_t size)
{
	size_t pos = *off, next = 0, o = 0;
	bool jumped = false;

	for (;;) {
		uint8_t l;

		if (pos >= len)
			return false;
		l = p[pos];
		if ((l & 0xc0) == 0xc0) {
			size_t t;

			if (pos + 1 >= len)
				return false;
			t = (size_t)(l & 0x3f) << 8 | p[pos + 1];
			if (t >= pos)
				return false;
			if (!jumped) {
				next = pos + 2;
				jumped = true;
			}
			pos = t;
			continue;
		}
		if (l & 0xc0 || pos + 1 + l > len)
			return false;
		if (l == 0) {
			pos++;
			break;
		}
		if (o && o + 1 < size)
			out[o++] = '.';
		if (o + l >= size)
			return false;
		clean_copy(out + o, size - o, p + pos + 1, l);
		o += strlen(out + o);
		pos += 1 + l;
	}
	out[o] = '\0';
	*off = jumped ? next : pos;
	return true;
}

static void parse_mdns(const uint8_t *p, size_t len, uint32_t src_ip, const uint8_t *src_mac)
{
	unsigned qd, an, ns, ar, i, total;
	size_t off = 12;
	char name[256], target[256];
	struct dev *d;

	if (len < 12 || !(p[2] & 0x80))
		return;  /* responses only */
	qd = (unsigned)(p[4] << 8 | p[5]);
	an = (unsigned)(p[6] << 8 | p[7]);
	ns = (unsigned)(p[8] << 8 | p[9]);
	ar = (unsigned)(p[10] << 8 | p[11]);
	for (i = 0; i < qd; i++)
		if (!dns_name(p, len, &off, name, sizeof(name)) || (off += 4) > len)
			return;
	total = an + ns + ar;
	if (total > 200)
		return;
	for (i = 0; i < total; i++) {
		uint16_t type, rdlen;
		size_t rd;

		if (!dns_name(p, len, &off, name, sizeof(name)) || off + 10 > len)
			return;
		type = (uint16_t)(p[off] << 8 | p[off + 1]);
		rdlen = (uint16_t)(p[off + 8] << 8 | p[off + 9]);
		off += 10;
		rd = off;
		if (off + rdlen > len)
			return;
		off += rdlen;
		if (type == 1 && rdlen == 4) {  /* A: name -> address */
			uint32_t a;

			memcpy(&a, p + rd, 4);
			if (a == src_ip && mac_valid(src_mac) && ip_in_lan(a)) {
				d = dev_seen(src_mac, V_MDNS);
				dev_set_ip(d, a);
				dev_set_name(d, name, N_MDNS);
			}
		} else if (type == 12) {  /* PTR: reverse answers name an address */
			unsigned b[4];
			size_t t = rd;
			char tail[16];

			if (sscanf(name, "%3u.%3u.%3u.%3u.%15s", &b[3], &b[2], &b[1], &b[0], tail) == 5 &&
			    !strcasecmp(tail, "in-addr.arpa") && b[0] < 256 && b[1] < 256 && b[2] < 256 &&
			    b[3] < 256 && dns_name(p, len, &t, target, sizeof(target))) {
				uint32_t a = htonl(b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3]);

				if ((d = dev_by_ip(a)))
					dev_set_name(d, target, N_MDNS_REV);
			}
		} else if (type == 16 && strstr(name, "._googlecast._tcp") && mac_valid(src_mac) &&
		           ip_in_lan(src_ip)) {  /* Cast: fn=friendly name, md=model */
			size_t q = rd;

			while (q < rd + rdlen) {
				uint8_t l = p[q];
				char val[INFO_LEN];

				if (q + 1 + l > rd + rdlen)
					break;
				if (l > 3 && (!memcmp(p + q + 1, "fn=", 3) || !memcmp(p + q + 1, "md=", 3))) {
					clean_copy(val, sizeof(val), p + q + 4, l - 3);
					d = dev_seen(src_mac, V_MDNS);
					dev_set_ip(d, src_ip);
					if (p[q + 1] == 'f')
						dev_set_name(d, val, N_CAST);
					else
						dev_set_info(d, val, I_MODEL);
				}
				q += 1 + l;
			}
		} else if (type == 16 && strstr(name, "._device-info._tcp")) {  /* TXT model=... */
			size_t q = rd;

			while (q < rd + rdlen) {
				uint8_t l = p[q];

				if (q + 1 + l > rd + rdlen)
					break;
				if (l > 6 && !memcmp(p + q + 1, "model=", 6) && mac_valid(src_mac) && ip_in_lan(src_ip)) {
					char model[INFO_LEN];

					clean_copy(model, sizeof(model), p + q + 7, l - 6);
					d = dev_seen(src_mac, V_MDNS);
					dev_set_ip(d, src_ip);
					dev_set_info(d, model, I_MODEL);
				}
				q += 1 + l;
			}
		}
	}
}

/* ------------------------------------------------------------------ */
/* DHCP, SSDP, NetBIOS                                                */
/* ------------------------------------------------------------------ */

static void parse_dhcp(const uint8_t *p, size_t len)
{
	const uint8_t *chaddr;
	uint32_t yiaddr, ciaddr, req = 0;
	char host[NAME_LEN] = "", vendor[INFO_LEN] = "";
	size_t off = 240;
	uint8_t mtype = 0;
	struct dev *d;

	if (len < 240 || p[1] != 1 || p[2] != 6 || memcmp(p + 236, "\x63\x82\x53\x63", 4))
		return;  /* Ethernet BOOTP with the DHCP magic cookie */
	chaddr = p + 28;
	memcpy(&ciaddr, p + 12, 4);
	memcpy(&yiaddr, p + 16, 4);
	while (off < len && p[off] != 255) {
		uint8_t opt = p[off], l;

		if (opt == 0) {
			off++;
			continue;
		}
		if (off + 1 >= len || off + 2 + (l = p[off + 1]) > len)
			break;
		if (opt == 12)
			clean_copy(host, sizeof(host), p + off + 2, l);
		else if (opt == 60)
			clean_copy(vendor, sizeof(vendor), p + off + 2, l);
		else if (opt == 50 && l == 4)
			memcpy(&req, p + off + 2, 4);
		else if (opt == 53 && l == 1)
			mtype = p[off + 2];
		off += 2 + l;
	}
	if (!mac_valid(chaddr))
		return;
	if (p[0] == 1) {  /* client -> server: the client describes itself */
		d = dev_seen(chaddr, V_DHCP);
		dev_set_ip(d, ciaddr ? ciaddr : req);
		if (host[0])
			dev_set_name(d, host, N_DHCP);
		if (vendor[0])
			dev_set_info(d, vendor, I_DHCP);
	} else if (p[0] == 2 && mtype == 5 && yiaddr) {  /* server ACK: the address it got */
		d = dev_find(chaddr);
		if (d)
			dev_set_ip(d, yiaddr);
	}
}

static void upnp_offer(const uint8_t *mac, uint32_t ip, uint16_t port, const char *path);

/* LOCATION: http://<ip>[:port]/path -- only accepted if <ip> is the sender. */
static void ssdp_location(const uint8_t *v, size_t n, uint32_t src_ip, const uint8_t *src_mac)
{
	char url[160], host[16], *h, *e, *path;
	unsigned long port = 80;
	struct in_addr a;
	size_t hl, i;

	if (n >= sizeof(url))
		return;
	memcpy(url, v, n);
	url[n] = '\0';
	if (strncasecmp(url, "http://", 7))
		return;
	h = url + 7;
	hl = strcspn(h, ":/");
	if (hl == 0 || hl >= sizeof(host))
		return;
	memcpy(host, h, hl);
	host[hl] = '\0';
	if (inet_pton(AF_INET, host, &a) != 1 || a.s_addr != src_ip || !ip_in_lan(a.s_addr))
		return;  /* never fetch from anywhere but the device that told us */
	e = h + hl;
	if (*e == ':') {
		port = strtoul(e + 1, &e, 10);
		if (port < 1 || port > 65535)
			return;
	}
	path = *e == '/' ? e : (char *)"/";
	for (i = 0; path[i]; i++)
		if ((unsigned char)path[i] <= ' ' || (unsigned char)path[i] >= 0x7f)
			return;
	if (strlen(path) >= 96)
		return;
	upnp_offer(src_mac, src_ip, (uint16_t)port, path);
}

static void parse_ssdp(const uint8_t *p, size_t len, uint32_t src_ip, const uint8_t *src_mac)
{
	const uint8_t *line = p, *end = p + len;
	struct dev *d;

	if (!mac_valid(src_mac) || !ip_in_lan(src_ip))
		return;
	d = dev_seen(src_mac, V_SSDP);
	dev_set_ip(d, src_ip);
	while (line < end) {
		const uint8_t *nl = memchr(line, '\n', (size_t)(end - line));
		size_t l = nl ? (size_t)(nl - line) : (size_t)(end - line);

		if (l > 7 && !strncasecmp((const char *)line, "SERVER:", 7)) {
			const uint8_t *v = line + 7;
			char server[INFO_LEN];

			size_t vl;

			while (v < line + l && *v == ' ')
				v++;
			vl = (size_t)(line + l - v);
			if (vl && v[vl - 1] == '\r')
				vl--;  /* strip CR before cleaning, or it becomes '?' */
			clean_copy(server, sizeof(server), v, vl);
			dev_set_info(d, server, I_SSDP);
		} else if (l > 9 && !strncasecmp((const char *)line, "LOCATION:", 9)) {
			const uint8_t *v = line + 9;
			size_t vl;

			while (v < line + l && *v == ' ')
				v++;
			vl = (size_t)(line + l - v);
			if (vl && v[vl - 1] == '\r')
				vl--;
			ssdp_location(v, vl, src_ip, src_mac);
		}
		if (!nl)
			break;
		line = nl + 1;
	}
}

/* NetBIOS node status response: the first unique name with suffix 0x00. */
static void parse_nbns(const uint8_t *p, size_t len, uint32_t src_ip, const uint8_t *src_mac)
{
	size_t off = 12;
	unsigned n, i;
	char name[NAME_LEN];
	struct dev *d;

	if (len < 12 + 34 + 10 || !(p[2] & 0x80) || (p[6] << 8 | p[7]) < 1)
		return;
	if ((p[off] & 0xc0) == 0xc0)
		off += 2;  /* name given as a pointer to the question */
	else if (p[off] == 32 && off + 34 <= len)
		off += 34;  /* the "*" name: 32 encoded bytes + root */
	else
		return;
	if (off + 10 > len || p[off] != 0 || p[off + 1] != 0x21)
		return;  /* NBSTAT */
	off += 10;
	if (off >= len)
		return;
	n = p[off++];
	for (i = 0; i < n && off + 18 <= len; i++, off += 18) {
		bool group = (p[off + 16] & 0x80) != 0;

		if (p[off + 15] == 0x00 && !group) {
			clean_copy(name, sizeof(name), p + off, 15);
			if (!mac_valid(src_mac) || !ip_in_lan(src_ip) || !name[0])
				return;
			d = dev_seen(src_mac, V_NBNS);
			dev_set_ip(d, src_ip);
			dev_set_name(d, name, N_NBNS);
			return;
		}
	}
}

static void parse_arp(const uint8_t *p, size_t len)
{
	uint32_t sip;
	struct dev *d;

	if (len < 28 || p[0] != 0 || p[1] != 1 || p[2] != 8 || p[3] != 0 || p[4] != 6 || p[5] != 4)
		return;
	if (!mac_valid(p + 8))
		return;
	memcpy(&sip, p + 14, 4);
	d = dev_seen(p + 8, V_ARP);
	dev_set_ip(d, sip);  /* 0.0.0.0 in ARP probes: MAC only */
}

/* ------------------------------------------------------------------ */
/* Raw socket                                                         */
/* ------------------------------------------------------------------ */

/* tcpdump -dd 'arp or (ip and udp and (port 67 or port 68 or port 5353 or port 1900 or port 137))
 *              or (ether broadcast and ip)' */
static struct sock_filter bpf_code[] = {
	{ 0x28, 0, 0, 0x0000000c }, { 0x15, 24, 0, 0x00000806 }, { 0x15, 0, 17, 0x00000800 },
	{ 0x30, 0, 0, 0x00000017 }, { 0x15, 0, 15, 0x00000011 }, { 0x28, 0, 0, 0x00000014 },
	{ 0x45, 13, 0, 0x00001fff }, { 0xb1, 0, 0, 0x0000000e }, { 0x48, 0, 0, 0x0000000e },
	{ 0x15, 16, 0, 0x00000043 }, { 0x15, 15, 0, 0x00000044 }, { 0x15, 14, 0, 0x000014e9 },
	{ 0x15, 13, 0, 0x0000076c }, { 0x15, 12, 0, 0x00000089 }, { 0x48, 0, 0, 0x00000010 },
	{ 0x15, 10, 0, 0x00000043 }, { 0x15, 9, 0, 0x00000044 }, { 0x15, 8, 0, 0x000014e9 },
	{ 0x15, 7, 0, 0x0000076c }, { 0x15, 6, 0, 0x00000089 }, { 0x20, 0, 0, 0x00000002 },
	{ 0x15, 0, 5, 0xffffffff }, { 0x28, 0, 0, 0x00000000 }, { 0x15, 0, 3, 0x0000ffff },
	{ 0x28, 0, 0, 0x0000000c }, { 0x15, 0, 1, 0x00000800 }, { 0x6, 0, 0, 0x00040000 },
	{ 0x6, 0, 0, 0x00000000 },
};

static struct uloop_fd rawfd = { .fd = -1 };
static int udpfd = -1;
static struct uloop_fd udpu = { .fd = -1 };

static void handle_frame(const uint8_t *f, size_t len)
{
	uint16_t etype;
	const uint8_t *src_mac = f + 6, *ip, *udp, *pl;
	size_t ihl, iplen, pllen;
	uint16_t sport, dport;
	uint32_t src_ip;

	if (len < 14)
		return;
	frames_seen++;
	etype = (uint16_t)(f[12] << 8 | f[13]);
	if (etype == 0x0806) {
		parse_arp(f + 14, len - 14);
		return;
	}
	if (etype != 0x0800 || len < 14 + 20)
		return;
	ip = f + 14;
	ihl = (size_t)(ip[0] & 0x0f) * 4;
	iplen = (size_t)(ip[2] << 8 | ip[3]);
	if ((ip[0] >> 4) != 4 || ihl < 20 || iplen < ihl || 14 + iplen > len)
		return;
	memcpy(&src_ip, ip + 12, 4);
	/* Any IPv4 broadcast tells us its sender exists (devices that ignore ARP
	 * and ping often still broadcast announcements). Contents aren't read. */
	if (f[0] == 0xff && f[1] == 0xff && f[2] == 0xff && f[3] == 0xff && f[4] == 0xff && f[5] == 0xff &&
	    mac_valid(src_mac) && ip_in_lan(src_ip))
		dev_set_ip(dev_seen(src_mac, V_BCAST), src_ip);
	if (ip[9] != 17 || iplen < ihl + 8)
		return;
	if ((ip[6] & 0x3f) || ip[7])
		return;  /* fragments */
	udp = ip + ihl;
	sport = (uint16_t)(udp[0] << 8 | udp[1]);
	dport = (uint16_t)(udp[2] << 8 | udp[3]);
	pl = udp + 8;
	pllen = iplen - ihl - 8;
	if (sport == 68 && dport == 67)
		parse_dhcp(pl, pllen);
	else if (sport == 67 && dport == 68)
		parse_dhcp(pl, pllen);
	else if (sport == 5353)
		parse_mdns(pl, pllen, src_ip, src_mac);
	else if (sport == 1900 || dport == 1900)
		parse_ssdp(pl, pllen, src_ip, src_mac);
	else if (sport == 137)
		parse_nbns(pl, pllen, src_ip, src_mac);
}

static void raw_cb(struct uloop_fd *fd, unsigned int events)
{
	uint8_t buf[2048];
	struct sockaddr_ll from;
	socklen_t fl;
	ssize_t n;

	(void)events;
	for (;;) {
		fl = sizeof(from);
		n = recvfrom(fd->fd, buf, sizeof(buf), MSG_DONTWAIT | MSG_TRUNC,
		             (struct sockaddr *)&from, &fl);
		if (n < 0)
			return;
		if (from.sll_pkttype == PACKET_OUTGOING || (size_t)n > sizeof(buf))
			continue;  /* our own, or truncated */
		handle_frame(buf, (size_t)n);
	}
}

/*
 * Unicast replies to our queries. NetBIOS and mDNS replies come from ports
 * 137/5353 and are also seen (with the sender's MAC) on the raw socket.
 * SSDP replies come from any port, so the raw filter can't catch them:
 * handle them here, matching the sender to a device by IP.
 */
static void udp_cb(struct uloop_fd *fd, unsigned int events)
{
	uint8_t buf[2048];
	struct sockaddr_in from;
	socklen_t fl;
	ssize_t n;
	struct dev *d;

	(void)events;
	for (;;) {
		fl = sizeof(from);
		n = recvfrom(fd->fd, buf, sizeof(buf), MSG_DONTWAIT | MSG_TRUNC, (struct sockaddr *)&from, &fl);
		if (n < 0)
			return;
		if ((size_t)n > sizeof(buf) || n < 12 || memcmp(buf, "HTTP/1.1 200", 12))
			continue;  /* not an SSDP search reply */
		if ((d = dev_by_ip(from.sin_addr.s_addr)))
			parse_ssdp(buf, (size_t)n, from.sin_addr.s_addr, d->mac);
	}
}

static bool if_info(void)
{
	struct ifreq r;
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	bool ok = false;

	if (s < 0)
		return false;
	memset(&r, 0, sizeof(r));
	snprintf(r.ifr_name, sizeof(r.ifr_name), "%s", cfg_if);
	if (ioctl(s, SIOCGIFHWADDR, &r) == 0) {
		memcpy(my_mac, r.ifr_hwaddr.sa_data, 6);
		if (ioctl(s, SIOCGIFADDR, &r) == 0) {
			my_ip = ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr;
			if (ioctl(s, SIOCGIFNETMASK, &r) == 0) {
				my_mask = ((struct sockaddr_in *)&r.ifr_netmask)->sin_addr.s_addr;
				ok = true;
			}
		}
	}
	close(s);
	return ok;
}

static bool raw_open(void)
{
	struct sock_fprog prog = { sizeof(bpf_code) / sizeof(bpf_code[0]), bpf_code };
	struct sockaddr_ll sll;

	if (rawfd.fd >= 0) {
		uloop_fd_delete(&rawfd);
		close(rawfd.fd);
	}
	ifindex = (int)if_nametoindex(cfg_if);
	if (!ifindex)
		return false;
	rawfd.fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_ALL));
	if (rawfd.fd < 0) {
		syslog(LOG_ERR, "packet socket: %s", strerror(errno));
		return false;
	}
	if (setsockopt(rawfd.fd, SOL_SOCKET, SO_ATTACH_FILTER, &prog, sizeof(prog)) < 0)
		syslog(LOG_WARNING, "BPF filter: %s", strerror(errno));
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex = ifindex;
	if (bind(rawfd.fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) {
		syslog(LOG_ERR, "bind %s: %s", cfg_if, strerror(errno));
		close(rawfd.fd);
		rawfd.fd = -1;
		return false;
	}
	/* Receive all multicast (mDNS, SSDP) even for groups nobody on this
	 * host joined; lasts only while this socket is open. */
	{
		struct packet_mreq mr;

		memset(&mr, 0, sizeof(mr));
		mr.mr_ifindex = ifindex;
		mr.mr_type = PACKET_MR_ALLMULTI;
		if (setsockopt(rawfd.fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof(mr)) < 0)
			syslog(LOG_WARNING, "all-multicast on %s: %s", cfg_if, strerror(errno));
	}
	rawfd.cb = raw_cb;
	uloop_fd_add(&rawfd, ULOOP_READ);
	return true;
}

/* ------------------------------------------------------------------ */
/* UPnP device descriptions: friendlyName and modelName               */
/* ------------------------------------------------------------------ */

#define UPNP_MAX      32
#define UPNP_BODY     16384
#define UPNP_REFRESH  86400
#define UPNP_TIMEOUT  3000

struct upnp_target {
	uint8_t mac[6];
	uint16_t port;
	uint32_t ip, fetched;
	bool queued;
	char path[96];
};
static struct upnp_target upnp[UPNP_MAX];
static unsigned nupnp;

static struct {
	struct uloop_fd fd;
	struct uloop_timeout timeout;
	int cur;                 /* index in upnp[], -1 = idle */
	bool connecting;
	char req[256];
	size_t req_len, sent, len;
	char buf[UPNP_BODY + 1];
} hc;  /* zero-initialised (.bss, no space in the binary); fd/cur set in main() */

static void upnp_kick(void);

/* Text of the first <tag>...</tag>, with the five XML entities decoded. */
static bool xml_tag(const char *body, const char *tag, char *out, size_t size)
{
	char open[40], close_[40];
	const char *a, *b2, *p;
	size_t o = 0;

	snprintf(open, sizeof(open), "<%s>", tag);
	snprintf(close_, sizeof(close_), "</%s>", tag);
	if (!(a = strstr(body, open)) || !(b2 = strstr(a += strlen(open), close_)))
		return false;
	for (p = a; p < b2 && o + 1 < size; p++) {
		static const struct { const char *e; char c; } ents[] = {
			{ "&amp;", '&' }, { "&lt;", '<' }, { "&gt;", '>' }, { "&quot;", '"' }, { "&apos;", '\'' } };
		unsigned k;
		char c = *p;

		if (c == '&')
			for (k = 0; k < 5; k++)
				if (!strncmp(p, ents[k].e, strlen(ents[k].e)) && p + strlen(ents[k].e) <= b2) {
					c = ents[k].c;
					p += strlen(ents[k].e) - 1;
					break;
				}
		out[o++] = c;
	}
	out[o] = '\0';
	return o > 0;
}

static void upnp_done(void)
{
	struct upnp_target *t = &upnp[hc.cur];
	char name[NAME_LEN], model[INFO_LEN], *body;
	struct dev *d;

	uloop_timeout_cancel(&hc.timeout);
	if (hc.fd.fd >= 0) {
		uloop_fd_delete(&hc.fd);
		close(hc.fd.fd);
		hc.fd.fd = -1;
	}
	hc.buf[hc.len] = '\0';
	if (hc.len > 12 && !strncmp(hc.buf, "HTTP/1.", 7) && !strncmp(hc.buf + 8, " 200", 4) &&
	    (body = strstr(hc.buf, "\r\n\r\n")) && (d = dev_find(t->mac)) && d->ip == t->ip) {
		if (xml_tag(body, "friendlyName", name, sizeof(name)))
			dev_set_name(d, name, N_UPNP);
		if (xml_tag(body, "modelName", model, sizeof(model)))
			dev_set_info(d, model, I_UPNP);
	}
	t->fetched = now_s();  /* success or not: try again in a day */
	t->queued = false;
	hc.cur = -1;
	upnp_kick();
}

static void hc_timeout_cb(struct uloop_timeout *to)
{
	(void)to;
	hc.len = 0;  /* treat as a failed fetch */
	upnp_done();
}

static void hc_fd_cb(struct uloop_fd *fd, unsigned int events)
{
	ssize_t n;

	if (hc.connecting) {
		int err = 0;
		socklen_t el = sizeof(err);

		if (fd->error || getsockopt(fd->fd, SOL_SOCKET, SO_ERROR, &err, &el) || err) {
			hc.len = 0;
			upnp_done();
			return;
		}
		if (!(events & ULOOP_WRITE))
			return;
		while (hc.sent < hc.req_len) {
			n = send(fd->fd, hc.req + hc.sent, hc.req_len - hc.sent, MSG_NOSIGNAL);
			if (n < 0 && (errno == EAGAIN || errno == EINTR))
				return;
			if (n <= 0) {
				hc.len = 0;
				upnp_done();
				return;
			}
			hc.sent += (size_t)n;
		}
		hc.connecting = false;
		uloop_fd_add(fd, ULOOP_READ);
		return;
	}
	for (;;) {
		if (hc.len >= UPNP_BODY) {  /* enough: descriptions put the names early */
			upnp_done();
			return;
		}
		n = recv(fd->fd, hc.buf + hc.len, UPNP_BODY - hc.len, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN)
			return;
		if (n <= 0) {  /* closed (or error): done */
			upnp_done();
			return;
		}
		hc.len += (size_t)n;
	}
}

static void upnp_kick(void)
{
	char ip[16], port[8];
	unsigned i;
	int fd;

	while (hc.cur < 0) {
		for (i = 0; i < nupnp && !upnp[i].queued; i++)
			;
		if (i == nupnp)
			return;
		inet_ntop(AF_INET, &upnp[i].ip, ip, sizeof(ip));
		snprintf(port, sizeof(port), "%u", upnp[i].port);
		hc.req_len = (size_t)snprintf(hc.req, sizeof(hc.req),
			"GET %s HTTP/1.0\r\nHost: %s:%s\r\nUser-Agent: lanwatch\r\nConnection: close\r\n\r\n",
			upnp[i].path, ip, port);
		fd = usock(USOCK_TCP | USOCK_NONBLOCK | USOCK_NUMERIC | USOCK_IPV4ONLY, ip, port);
		if (fd < 0) {
			upnp[i].queued = false;
			upnp[i].fetched = now_s();
			continue;
		}
		hc.cur = (int)i;
		hc.fd.fd = fd;
		hc.fd.cb = hc_fd_cb;
		hc.connecting = true;
		hc.sent = hc.len = 0;
		uloop_fd_add(&hc.fd, ULOOP_WRITE);
		hc.timeout.cb = hc_timeout_cb;
		uloop_timeout_set(&hc.timeout, UPNP_TIMEOUT);
	}
}

/* A device told us where its description is: fetch it, at most daily. */
static void upnp_offer(const uint8_t *mac, uint32_t ip, uint16_t port, const char *path)
{
	struct upnp_target *t = NULL;
	unsigned i, oldest = 0;

	for (i = 0; i < nupnp; i++)
		if (!memcmp(upnp[i].mac, mac, 6))
			t = &upnp[i];
	if (t) {
		if (t->queued || (t->fetched && now_s() - t->fetched < UPNP_REFRESH && t->ip == ip))
			return;
	} else {
		if (nupnp < UPNP_MAX) {
			t = &upnp[nupnp++];
		} else {
			for (i = 1; i < nupnp; i++)
				if (upnp[i].fetched < upnp[oldest].fetched && !upnp[i].queued)
					oldest = i;
			if (upnp[oldest].queued || (int)oldest == hc.cur)
				return;
			t = &upnp[oldest];
		}
		memset(t, 0, sizeof(*t));
		memcpy(t->mac, mac, 6);
	}
	t->ip = ip;
	t->port = port;
	snprintf(t->path, sizeof(t->path), "%s", path);
	t->queued = true;
	upnp_kick();
}

/* ------------------------------------------------------------------ */
/* The Huawei's DHCP lease names (optional: needs its admin password) */
/* ------------------------------------------------------------------ */
/*
 * The Huawei B310s-22 (HiLink) lists its DHCP clients, with the host name
 * each one sent, at /api/dhcp/dhcp-host-info, for an admin session only.
 * Every cfg_hw_every seconds: get a session cookie and token
 * (webserver/SesTokInfo), log in with password_type 4
 * (base64(sha256hex(user + base64(sha256hex(password)) + token))), read the
 * list, log out. One request at a time on the event loop. Names go to devices
 * already known, ranked like DHCP; nothing else is changed. A refused login
 * stops it until lanwatch restarts (the Huawei locks out repeated failures).
 */
#define HW_BODY     16384
#define HW_TIMEOUT  5000

static const char *cfg_hw_host, *cfg_hw_user = "admin", *cfg_hw_pass;
static unsigned cfg_hw_every = 3600;

enum { HW_IDLE, HW_TOKEN, HW_LOGIN, HW_HOSTS, HW_LOGOUT };
static struct {
	struct uloop_fd fd;
	struct uloop_timeout timeout, timer;
	int stage;
	bool connecting, stopped;
	char cookie[160], token[80];
	char req[1024];
	size_t req_len, sent, len;
	char buf[HW_BODY + 1];
	uint32_t last_ok, last_try;
	unsigned names, leases;
	char error[96];
} hw;

/* SHA-256, as lowercase hex (FIPS 180-4; small and plain). */
static void sha256_hex(const void *data, size_t len, char out[65])
{
	static const uint32_t K[64] = {
		0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
		0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
		0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
		0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
		0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
		0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
		0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
		0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };
	uint32_t h[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
	const uint8_t *p = data;
	uint8_t blk[64];
	uint64_t bits = (uint64_t)len * 8;
	size_t off = 0;
	int done = 0, i;

#define ROR(x, n) ((x) >> (n) | (x) << (32 - (n)))
	while (done < 2) {
		uint32_t w[64], a, b2, c, d, e, f, g, hh, t1, t2;
		size_t take = len - off < 64 ? len - off : 64;

		memset(blk, 0, 64);
		memcpy(blk, p + off, take);
		off += take;
		if (take < 64) {  /* last data block: padding, and the length if it fits */
			if (done == 0 && (take || off == len))
				blk[take] = 0x80;
			if (take < 56 || done == 1) {
				for (i = 0; i < 8; i++)
					blk[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
				done = 2;
			} else {
				done = 1;  /* the length goes in one more block */
			}
		}
		for (i = 0; i < 16; i++)
			w[i] = (uint32_t)blk[4 * i] << 24 | (uint32_t)blk[4 * i + 1] << 16 | (uint32_t)blk[4 * i + 2] << 8 | blk[4 * i + 3];
		for (; i < 64; i++)
			w[i] = w[i - 16] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ w[i - 15] >> 3) + w[i - 7] +
			       (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ w[i - 2] >> 10);
		a = h[0]; b2 = h[1]; c = h[2]; d = h[3]; e = h[4]; f = h[5]; g = h[6]; hh = h[7];
		for (i = 0; i < 64; i++) {
			t1 = hh + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
			t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b2) ^ (a & c) ^ (b2 & c));
			hh = g; g = f; f = e; e = d + t1; d = c; c = b2; b2 = a; a = t1 + t2;
		}
		h[0] += a; h[1] += b2; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
		if (take == 64 && off == len && done == 0)
			continue;  /* data ended on a block boundary: padding block next */
	}
#undef ROR
	for (i = 0; i < 8; i++)
		snprintf(out + 8 * i, 9, "%08x", h[i]);
}

static void hw_close(void)
{
	uloop_timeout_cancel(&hw.timeout);
	if (hw.fd.fd >= 0) {
		uloop_fd_delete(&hw.fd);
		close(hw.fd.fd);
		hw.fd.fd = -1;
	}
}

static void hw_fail(const char *why)
{
	hw_close();
	snprintf(hw.error, sizeof(hw.error), "%s", why);
	hw.stage = HW_IDLE;
	uloop_timeout_set(&hw.timer, cfg_hw_every * 1000);
}

/* Value of an HTTP response header (case-insensitive name), up to ';' or CR. */
static bool hw_header(const char *hdrs, const char *name, char *out, size_t size, bool to_semicolon)
{
	const char *p = hdrs;
	size_t nl = strlen(name), o = 0;

	while ((p = strstr(p, "\r\n"))) {
		p += 2;
		if (!strncasecmp(p, name, nl) && p[nl] == ':') {
			p += nl + 1;
			while (*p == ' ')
				p++;
			while (*p && *p != '\r' && !(to_semicolon && *p == ';') && o + 1 < size)
				out[o++] = *p++;
			out[o] = '\0';
			return o > 0;
		}
	}
	return false;
}

/* Fill hw.req for the current stage and connect. */
static void hw_send(const char *method, const char *path, const char *body, const char *token)
{
	char ip[16], hdr[160] = "";
	int fd;

	snprintf(ip, sizeof(ip), "%s", cfg_hw_host);
	if (token && *token)
		snprintf(hdr, sizeof(hdr), "__RequestVerificationToken: %s\r\n", token);
	hw.req_len = (size_t)snprintf(hw.req, sizeof(hw.req),
		"%s %s HTTP/1.0\r\nHost: %s\r\nUser-Agent: lanwatch\r\nConnection: close\r\n%s%s%s%s"
		"Content-Type: application/xml\r\nContent-Length: %u\r\n\r\n%s",
		method, path, ip, *hw.cookie ? "Cookie: " : "", hw.cookie, *hw.cookie ? "\r\n" : "", hdr,
		(unsigned)(body ? strlen(body) : 0), body ? body : "");
	if (hw.req_len >= sizeof(hw.req)) {
		hw_fail("request too long");
		return;
	}
	fd = usock(USOCK_TCP | USOCK_NONBLOCK | USOCK_NUMERIC | USOCK_IPV4ONLY, ip, "80");
	if (fd < 0) {
		hw_fail("can't connect to the Huawei");
		return;
	}
	hw.fd.fd = fd;
	hw.connecting = true;
	hw.sent = hw.len = 0;
	uloop_fd_add(&hw.fd, ULOOP_WRITE);
	uloop_timeout_set(&hw.timeout, HW_TIMEOUT);
}

/* The DHCP lease list: <Host>...<ClientHw>MAC</ClientHw>...<ClientName>name</ClientName>...</Host> */
static void hw_hosts(char *body)
{
	char *h = body, *end, name[NAME_LEN], hwaddr[24];
	unsigned leases = 0, named = 0, m[6], i;

	while ((h = strstr(h, "<Host>")) && (end = strstr(h, "</Host>"))) {
		*end = '\0';
		if (xml_tag(h, "ClientHw", hwaddr, sizeof(hwaddr)) &&
		    sscanf(hwaddr, "%2x:%2x:%2x:%2x:%2x:%2x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) == 6) {
			uint8_t mac[6];
			struct dev *d;

			for (i = 0; i < 6; i++)
				mac[i] = (uint8_t)m[i];
			leases++;
			if (xml_tag(h, "ClientName", name, sizeof(name)) && (d = dev_find(mac))) {
				dev_set_name(d, name, N_HUAWEI);
				named += d->name_src == N_HUAWEI;
			}
		}
		h = end + 7;
	}
	hw.leases = leases;
	hw.names = named;
}

static void hw_done(void)
{
	char *body = NULL, code[12] = "", tok[80];
	bool ok;

	hw_close();
	hw.buf[hw.len] = '\0';
	ok = hw.len > 12 && !strncmp(hw.buf, "HTTP/1.", 7) && !strncmp(hw.buf + 8, " 200", 4) &&
	     (body = strstr(hw.buf, "\r\n\r\n"));
	if (!ok) {
		if (hw.stage == HW_LOGOUT) {  /* the list is in; a failed logout just expires */
			hw.stage = HW_IDLE;
			uloop_timeout_set(&hw.timer, cfg_hw_every * 1000);
			return;
		}
		hw_fail(hw.len ? "unexpected answer from the Huawei" : "no answer from the Huawei");
		return;
	}
	body[2] = '\0';   /* split headers / body */
	body += 4;
	if (xml_tag(body, "code", code, sizeof(code)) && hw.stage != HW_LOGOUT) {
		/* <error><code>…</code>: 108006/108002/108007 and friends are login errors */
		if (hw.stage == HW_LOGIN && !strncmp(code, "1080", 4)) {
			hw.stopped = true;
			snprintf(hw.error, sizeof(hw.error), "login refused (Huawei error %s); not retrying until restart", code);
			syslog(LOG_WARNING, "huawei: %s", hw.error);
			hw_close();
			hw.stage = HW_IDLE;
			return;
		}
		snprintf(tok, sizeof(tok), "Huawei error %s", code);
		hw_fail(tok);
		return;
	}
	switch (hw.stage) {
	case HW_TOKEN:
		if (!xml_tag(body, "SesInfo", hw.cookie, sizeof(hw.cookie)) || !xml_tag(body, "TokInfo", hw.token, sizeof(hw.token))) {
			hw_fail("no session token from the Huawei");
			return;
		}
		{
			char h1[65], b1[100], *cat, h2[65], proof[100], xml[400];
			size_t n = strlen(cfg_hw_user) + 100 + strlen(hw.token) + 1;

			sha256_hex(cfg_hw_pass, strlen(cfg_hw_pass), h1);
			b64_encode(h1, 64, b1, sizeof(b1));
			if (!(cat = malloc(n))) {
				hw_fail("out of memory");
				return;
			}
			snprintf(cat, n, "%s%s%s", cfg_hw_user, b1, hw.token);
			sha256_hex(cat, strlen(cat), h2);
			memset(cat, 0, n);
			free(cat);
			b64_encode(h2, 64, proof, sizeof(proof));
			snprintf(xml, sizeof(xml), "<?xml version=\"1.0\" encoding=\"UTF-8\"?><request><Username>%s</Username>"
			         "<Password>%s</Password><password_type>4</password_type></request>", cfg_hw_user, proof);
			hw.stage = HW_LOGIN;
			hw_send("POST", "/api/user/login", xml, hw.token);
		}
		return;
	case HW_LOGIN:
		if (!strstr(body, "<response>OK</response>")) {
			hw_fail("login not confirmed by the Huawei");
			return;
		}
		hw_header(hw.buf, "Set-Cookie", hw.cookie, sizeof(hw.cookie), true);
		if (!hw_header(hw.buf, "__RequestVerificationTokenone", hw.token, sizeof(hw.token), false))
			hw_header(hw.buf, "__RequestVerificationToken", hw.token, sizeof(hw.token), false);
		hw.stage = HW_HOSTS;
		hw_send("GET", "/api/dhcp/dhcp-host-info", NULL, NULL);
		return;
	case HW_HOSTS:
		hw_hosts(body);
		hw.last_ok = now_s();
		hw.error[0] = '\0';
		hw.stage = HW_LOGOUT;
		hw_send("POST", "/api/user/logout", "<?xml version=\"1.0\" encoding=\"UTF-8\"?><request><Logout>1</Logout></request>", hw.token);
		return;
	case HW_LOGOUT:
	default:
		hw.stage = HW_IDLE;
		hw.cookie[0] = hw.token[0] = '\0';
		uloop_timeout_set(&hw.timer, cfg_hw_every * 1000);
		return;
	}
}

/* The Huawei may keep the connection open after answering: a response is
 * complete once its headers and Content-Length bytes of body are in. */
static bool hw_complete(void)
{
	char *e, cl[16], save;
	bool have;

	hw.buf[hw.len] = '\0';
	if (!(e = strstr(hw.buf, "\r\n\r\n")))
		return false;
	save = e[2];
	e[2] = '\0';
	have = hw_header(hw.buf, "Content-Length", cl, sizeof(cl), false);
	e[2] = save;
	return have && hw.len >= (size_t)(e + 4 - hw.buf) + strtoul(cl, NULL, 10);
}

static void hw_timeout_cb(struct uloop_timeout *to)
{
	(void)to;
	hw.len = 0;
	hw_done();
}

static void hw_fd_cb(struct uloop_fd *fd, unsigned int events)
{
	ssize_t n;

	if (hw.connecting) {
		int err = 0;
		socklen_t el = sizeof(err);

		if (fd->error || getsockopt(fd->fd, SOL_SOCKET, SO_ERROR, &err, &el) || err) {
			hw.len = 0;
			hw_done();
			return;
		}
		if (!(events & ULOOP_WRITE))
			return;
		while (hw.sent < hw.req_len) {
			n = send(fd->fd, hw.req + hw.sent, hw.req_len - hw.sent, MSG_NOSIGNAL);
			if (n < 0 && (errno == EAGAIN || errno == EINTR))
				return;
			if (n <= 0) {
				hw.len = 0;
				hw_done();
				return;
			}
			hw.sent += (size_t)n;
		}
		memset(hw.req, 0, sizeof(hw.req));  /* it held the login proof */
		hw.connecting = false;
		uloop_fd_delete(fd);
		uloop_fd_add(fd, ULOOP_READ);
		return;
	}
	for (;;) {
		if (hw.len >= HW_BODY) {
			hw_done();
			return;
		}
		n = recv(fd->fd, hw.buf + hw.len, HW_BODY - hw.len, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && errno == EAGAIN)
			return;
		if (n <= 0) {
			hw_done();
			return;
		}
		hw.len += (size_t)n;
		if (hw_complete()) {
			hw_done();
			return;
		}
	}
}

static void hw_timer_cb(struct uloop_timeout *t)
{
	(void)t;
	if (hw.stopped || hw.stage != HW_IDLE)
		return;
	hw.last_try = now_s();
	hw.cookie[0] = hw.token[0] = '\0';
	hw.stage = HW_TOKEN;
	hw_send("GET", "/api/webserver/SesTokInfo", NULL, NULL);
}

/* ------------------------------------------------------------------ */
/* Active discovery                                                   */
/* ------------------------------------------------------------------ */

static void send_arp(uint32_t target)
{
	uint8_t f[42];
	struct sockaddr_ll to;

	memset(f, 0xff, 6);
	memcpy(f + 6, my_mac, 6);
	f[12] = 0x08; f[13] = 0x06;
	f[14] = 0; f[15] = 1; f[16] = 8; f[17] = 0; f[18] = 6; f[19] = 4; f[20] = 0; f[21] = 1;
	memcpy(f + 22, my_mac, 6);
	memcpy(f + 28, &my_ip, 4);
	memset(f + 32, 0, 6);
	memcpy(f + 38, &target, 4);
	memset(&to, 0, sizeof(to));
	to.sll_family = AF_PACKET;
	to.sll_ifindex = ifindex;
	to.sll_halen = 6;
	memset(to.sll_addr, 0xff, 6);
	sendto(rawfd.fd, f, sizeof(f), 0, (struct sockaddr *)&to, sizeof(to));
}

static void send_name_queries(struct dev *d)
{
	static const uint8_t nbstat[] = {
		0x4c, 0x57, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x20, 'C', 'K', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A',
		'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 'A', 0x00,
		0x00, 0x21, 0x00, 0x01,
	};
	uint8_t q[64];
	struct sockaddr_in to;
	const uint8_t *b = (const uint8_t *)&d->ip;
	char rev[40], *lab;
	size_t n = 12;

	if (udpfd < 0 || !d->ip)
		return;
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_addr.s_addr = d->ip;
	to.sin_port = htons(137);
	sendto(udpfd, nbstat, sizeof(nbstat), 0, (struct sockaddr *)&to, sizeof(to));

	/* unicast mDNS reverse lookup straight to the device (RFC 6762 §5.5) */
	memset(q, 0, 12);
	q[5] = 1;  /* one question */
	snprintf(rev, sizeof(rev), "%u.%u.%u.%u.in-addr.arpa", b[3], b[2], b[1], b[0]);
	for (lab = strtok(rev, "."); lab; lab = strtok(NULL, ".")) {
		size_t l = strlen(lab);

		q[n++] = (uint8_t)l;
		memcpy(q + n, lab, l);
		n += l;
	}
	q[n++] = 0;
	q[n++] = 0; q[n++] = 12;  /* PTR */
	q[n++] = 0; q[n++] = 1;   /* IN */
	to.sin_port = htons(5353);
	sendto(udpfd, q, n, 0, (struct sockaddr *)&to, sizeof(to));
	d->name_tried = now_s();
}

/* Ask Cast devices to announce themselves (their TXT carries the real name). */
static void send_cast_query(void)
{
	static const uint8_t q[] = {
		0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0,
		11, '_', 'g', 'o', 'o', 'g', 'l', 'e', 'c', 'a', 's', 't', 4, '_', 't', 'c', 'p',
		5, 'l', 'o', 'c', 'a', 'l', 0, 0, 12, 0, 1,
	};
	struct sockaddr_in to;

	if (udpfd < 0)
		return;
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_port = htons(5353);
	inet_pton(AF_INET, "224.0.0.251", &to.sin_addr);
	if (my_ip)
		setsockopt(udpfd, IPPROTO_IP, IP_MULTICAST_IF, &my_ip, sizeof(my_ip));
	sendto(udpfd, q, sizeof(q), 0, (struct sockaddr *)&to, sizeof(to));
}

/* Ask UPnP devices (TVs, media boxes, printers, NAS) to answer with their LOCATION. */
static void send_ssdp_search(void)
{
	static const char q[] = "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n"
	                        "MAN: \"ssdp:discover\"\r\nMX: 2\r\nST: upnp:rootdevice\r\n\r\n";
	struct sockaddr_in to;

	if (udpfd < 0)
		return;
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_port = htons(1900);
	inet_pton(AF_INET, "239.255.255.250", &to.sin_addr);
	if (my_ip)
		setsockopt(udpfd, IPPROTO_IP, IP_MULTICAST_IF, &my_ip, sizeof(my_ip));
	sendto(udpfd, q, sizeof(q) - 1, 0, (struct sockaddr *)&to, sizeof(to));
}

static struct uloop_timeout sweep_timer, step_timer, wifi_timer;
static uint32_t sweep_next, sweep_end;   /* host order */

static void wifi_update(void)
{
#ifdef NO_IWINFO
	return;
#else
	const struct iwinfo_ops *iw;
	char buf[IWINFO_BUFSIZE];
	int len = 0, i;
	uint32_t now = now_s();

	if (!cfg_wifi || !*cfg_wifi || !(iw = iwinfo_backend(cfg_wifi)))
		return;
	for (i = 0; i < (int)ndev; i++)
		devs[i].signal = 0;
	sig_round(now);
	if (iw->assoclist(cfg_wifi, buf, &len) == 0)
		for (i = 0; i + (int)sizeof(struct iwinfo_assoclist_entry) <= len;
		     i += (int)sizeof(struct iwinfo_assoclist_entry)) {
			struct iwinfo_assoclist_entry *e = (struct iwinfo_assoclist_entry *)(buf + i);
			struct dev *d;

			if (!mac_valid(e->mac))
				continue;
			d = dev_seen(e->mac, V_WIFI);
			d->signal = e->signal ? e->signal : -1;
			sig_add(now, e->mac, e->signal, e->tx_rate.rate / 1000);   /* rate: kbit/s */
		}
	iwinfo_finish();
#endif
}

static void wifi_cb(struct uloop_timeout *t)
{
	uloop_timeout_set(t, WIFI_EVERY * 1000);
	wifi_update();
}

static void step_cb(struct uloop_timeout *t)
{
	unsigned i;
	uint32_t now = now_s();

	if (sweep_next <= sweep_end) {
		uint32_t ip = htonl(sweep_next++);

		if (ip_in_lan(ip))
			send_arp(ip);
		uloop_timeout_set(t, SWEEP_GAP_MS);
		return;
	}
	/* Sweep done: names for nameless devices that answered recently. */
	for (i = 0; i < ndev; i++)
		if (devs[i].ip && !devs[i].name[0] && now - devs[i].last_seen < 60 &&
		    now - devs[i].name_tried >= NAME_RETRY)
			send_name_queries(&devs[i]);
	send_cast_query();
	send_ssdp_search();
	sweeps++;
	sweep_last = now;
}

/* Label the device that is our default route (the internet gateway). */
static void gateway_update(void)
{
	char line[256];
	FILE *f = fopen("/proc/net/route", "r");
	struct dev *d;

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char ifn[IFNAMSIZ + 1];
		unsigned long dst, gw;

		if (sscanf(line, "%16s %lx %lx", ifn, &dst, &gw) == 3 && dst == 0 && gw &&
		    (d = dev_by_ip((uint32_t)gw)))
			dev_set_info(d, "default gateway", I_GATEWAY);
	}
	fclose(f);
}

static void self_update(void)
{
	char host[NAME_LEN] = "";
	struct dev *d;
	FILE *f = fopen("/proc/sys/kernel/hostname", "r");

	if (f) {
		if (fgets(host, sizeof(host), f))
			host[strcspn(host, "\n")] = '\0';
		fclose(f);
	}
	if (!my_mac[0] && !my_mac[1] && !my_mac[2])
		return;
	d = dev_find(my_mac);
	if (!d) {
		d = dev_alloc();
		memcpy(d->mac, my_mac, 6);
		d->first_seen = now_s();
	}
	d->last_seen = now_s();
	d->via |= V_SELF;
	d->ip = my_ip;
	d->vendor = oui_lookup(my_mac);
	if (host[0])
		dev_set_name(d, host, N_SELF);
	dev_set_info(d, "this router (lanwatch)", I_SELF);
}

/* Forget devices not seen for a while (never this router's own entry).
 * Private MACs (locally administered bit) expire sooner: phones pick a new
 * random address per network or now and then, leaving the old entry behind. */
static void expire_devices(uint32_t now)
{
	unsigned i = 0, n = 0;

	if (now < 1577836800u)   /* clock not set yet (before 2020): ages would be nonsense */
		return;
	while (i < ndev) {
		const struct dev *d = &devs[i];
		unsigned days = (d->mac[0] & 2) ? cfg_expire_private : cfg_expire;

		/* last_seen > now: the clock is behind (e.g. just after boot, before NTP) */
		if (!(d->via & V_SELF) && d->name_src != N_USER &&   /* named by hand: kept */
		    days && d->last_seen <= now && now - d->last_seen > days * 86400u) {
			syslog(LOG_INFO, "forgetting %02x:%02x:%02x:%02x:%02x:%02x (%s), not seen for %u days",
			       d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5],
			       d->name[0] ? d->name : "no name", (now - d->last_seen) / 86400);
			presence_forget(d->mac);
			devs[i] = devs[--ndev];   /* order doesn't matter: the page sorts */
			n++;
			continue;
		}
		i++;
	}
	if (n) {
		forgotten += n;
		dirty = true;
		unsaved_new++;   /* save soon, so a reboot doesn't bring them back */
	}
}

static void sweep_cb(struct uloop_timeout *t)
{
	uint32_t net, bcast, now = now_s();

	uloop_timeout_set(t, cfg_sweep * 1000);
	expire_devices(now);
	if (!if_info()) {
		syslog(LOG_WARNING, "%s has no IPv4 address yet", cfg_if);
		return;
	}
	if ((int)if_nametoindex(cfg_if) != ifindex)
		raw_open();
	self_update();
	gateway_update();
	net = ntohl(my_ip & my_mask);
	bcast = ntohl((my_ip & my_mask) | ~my_mask);
	if (bcast - net > 1024) {  /* big subnets: only the /24 around us */
		net = ntohl(my_ip) & 0xffffff00u;
		bcast = net | 0xff;
	}
	sweep_next = net + 1;
	sweep_end = bcast - 1;
	uloop_timeout_set(&step_timer, 1);
	if (cfg_state && ((unsaved_new && now - last_save >= SAVE_MIN_GAP) ||
	                  (dirty && now - last_save >= 86400)))
		state_save();
}

/* ------------------------------------------------------------------ */
/* ubus                                                               */
/* ------------------------------------------------------------------ */

static struct blob_buf b;

static bool dev_online(const struct dev *d, uint32_t now)
{
	return (d->via & V_SELF) || now - d->last_seen <= cfg_sweep * 2 + 60;
}

static int m_devices(struct ubus_context *ctx, struct ubus_object *obj,
                     struct ubus_request_data *req, const char *method, struct blob_attr *msg)
{
	uint32_t now = now_s();
	void *arr;
	unsigned i, k;

	(void)obj; (void)method; (void)msg;
	blob_buf_init(&b, 0);
	arr = blobmsg_open_array(&b, "devices");
	for (i = 0; i < ndev; i++) {
		const struct dev *d = &devs[i];
		char mac[18], vendor[48], ip[16];
		void *t, *v;

		snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
		         d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5]);
		t = blobmsg_open_table(&b, NULL);
		blobmsg_add_string(&b, "mac", mac);
		if (d->ip)
			blobmsg_add_string(&b, "ip", inet_ntop(AF_INET, &d->ip, ip, sizeof(ip)));
		if (d->name[0]) {
			blobmsg_add_string(&b, "name", d->name);
			blobmsg_add_string(&b, "name_source", name_src_names[d->name_src < sizeof(name_src_names) / sizeof(name_src_names[0]) ? d->name_src : 0]);
		}
		oui_name(d->vendor, vendor, sizeof(vendor));
		if (vendor[0])
			blobmsg_add_string(&b, "vendor", vendor);
		blobmsg_add_u8(&b, "private_mac", (d->mac[0] & 2) != 0);
		if (d->info[0]) {
			blobmsg_add_string(&b, "info", d->info);
			blobmsg_add_string(&b, "info_source", info_src_names[d->info_src < 7 ? d->info_src : 0]);
		}
		blobmsg_add_u32(&b, "first_seen", d->first_seen);
		blobmsg_add_u32(&b, "last_seen", d->last_seen);
		blobmsg_add_u8(&b, "online", dev_online(d, now));
		blobmsg_add_u8(&b, "new", now - d->first_seen < NEW_SECONDS);
		if (d->signal)
			blobmsg_add_u32(&b, "wifi_signal", (uint32_t)(int32_t)d->signal);
		v = blobmsg_open_array(&b, "seen_via");
		for (k = 0; k < 8; k++)
			if (d->via & (1u << k))
				blobmsg_add_string(&b, NULL, via_names[k]);
		blobmsg_close_array(&b, v);
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, arr);
	return ubus_send_reply(ctx, req, b.head);
}

static int m_status(struct ubus_context *ctx, struct ubus_object *obj,
                    struct ubus_request_data *req, const char *method, struct blob_attr *msg)
{
	uint32_t now = now_s();
	unsigned i, online = 0, fresh = 0;
	char ip[16];

	(void)obj; (void)method; (void)msg;
	for (i = 0; i < ndev; i++) {
		online += dev_online(&devs[i], now);
		fresh += now - devs[i].first_seen < NEW_SECONDS;
	}
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "interface", cfg_if);
	if (my_ip)
		blobmsg_add_string(&b, "address", inet_ntop(AF_INET, &my_ip, ip, sizeof(ip)));
	blobmsg_add_u32(&b, "devices", ndev);
	blobmsg_add_u32(&b, "online", online);
	blobmsg_add_u32(&b, "new", fresh);
	blobmsg_add_u32(&b, "sweep_interval", cfg_sweep);
	blobmsg_add_u32(&b, "expire_days", cfg_expire);
	blobmsg_add_u32(&b, "expire_private_days", cfg_expire_private);
	blobmsg_add_u32(&b, "forgotten", forgotten);
	blobmsg_add_u32(&b, "sweeps", sweeps);
	blobmsg_add_u32(&b, "last_sweep", sweep_last);
	blobmsg_add_u32(&b, "frames_seen", frames_seen);
	blobmsg_add_u32(&b, "signal_buckets", nsigs + nsigopen);
	blobmsg_add_u32(&b, "now", now);
	if (cfg_state) {
		blobmsg_add_string(&b, "state_file", cfg_state);
		blobmsg_add_u32(&b, "last_save", last_save);
	}
	if (cfg_hw_host) {
		void *t = blobmsg_open_table(&b, "huawei");

		blobmsg_add_string(&b, "host", cfg_hw_host);
		blobmsg_add_u8(&b, "enabled", cfg_hw_pass && !hw.stopped);
		blobmsg_add_u32(&b, "interval", cfg_hw_every);
		if (hw.last_try)
			blobmsg_add_u32(&b, "last_try", hw.last_try);
		if (hw.last_ok) {
			blobmsg_add_u32(&b, "last_ok", hw.last_ok);
			blobmsg_add_u32(&b, "leases", hw.leases);
			blobmsg_add_u32(&b, "names", hw.names);
		}
		if (!cfg_hw_pass)
			blobmsg_add_string(&b, "error", "no password (LANWATCH_HUAWEI_PASSWORD)");
		else if (hw.error[0])
			blobmsg_add_string(&b, "error", hw.error);
		blobmsg_close_table(&b, t);
	}
	return ubus_send_reply(ctx, req, b.head);
}

/* presence {since?, mac?}: periods per device, [start, end] pairs, oldest first. The last pair
 * of a device is its current period (end = last seen; it is online if that is within "gap").
 * Replies stop at about 36 KB ("truncated"), for the 2015 uhttpd. */
enum { P_SINCE, P_MAC, __P_MAX };
static const struct blobmsg_policy presence_policy[__P_MAX] = {
	[P_SINCE] = { .name = "since", .type = BLOBMSG_TYPE_INT32 },
	[P_MAC] = { .name = "mac", .type = BLOBMSG_TYPE_STRING },
};

static bool parse_mac(const char *s, uint8_t mac[6])
{
	unsigned v[6], i;
	char end;

	if (sscanf(s, "%2x:%2x:%2x:%2x:%2x:%2x%c", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &end) != 6)
		return false;
	for (i = 0; i < 6; i++)
		mac[i] = (uint8_t)v[i];
	return true;
}

static int m_presence(struct ubus_context *ctx, struct ubus_object *obj,
                      struct ubus_request_data *req, const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__P_MAX];
	uint32_t now = now_s(), since = now - 86400;
	uint8_t want[6];
	bool one = false, truncated = false;
	unsigned i, k;
	void *tbl;

	(void)obj; (void)method;
	blobmsg_parse(presence_policy, __P_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[P_SINCE])
		since = blobmsg_get_u32(tb[P_SINCE]);
	if (tb[P_MAC]) {
		if (!parse_mac(blobmsg_get_string(tb[P_MAC]), want))
			return UBUS_STATUS_INVALID_ARGUMENT;
		one = true;
	}
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "now", now);
	blobmsg_add_u32(&b, "since", since);
	blobmsg_add_u32(&b, "gap", cfg_sweep * 2 + 60);
	tbl = blobmsg_open_table(&b, "devices");
	for (i = 0; i < nopen && !truncated; i++) {
		const struct span *o = &opens[i];
		const struct dev *d = dev_find(o->mac);
		char mac[18];
		void *arr, *pr;

		if (!d || (one && memcmp(o->mac, want, 6)) || d->last_seen < since)
			continue;
		snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
		         o->mac[0], o->mac[1], o->mac[2], o->mac[3], o->mac[4], o->mac[5]);
		arr = blobmsg_open_array(&b, mac);
		for (k = 0; k < nspans; k++) {
			const struct span *s = &spans[(span_head + SPAN_MAX - nspans + k) % SPAN_MAX];

			if (s->end < since || memcmp(s->mac, o->mac, 6))
				continue;
			pr = blobmsg_open_array(&b, NULL);
			blobmsg_add_u32(&b, NULL, s->start);
			blobmsg_add_u32(&b, NULL, s->end);
			blobmsg_close_array(&b, pr);
		}
		pr = blobmsg_open_array(&b, NULL);
		blobmsg_add_u32(&b, NULL, o->start);
		blobmsg_add_u32(&b, NULL, d->last_seen);
		blobmsg_close_array(&b, pr);
		blobmsg_close_array(&b, arr);
		if (blob_len(b.head) > 36000)
			truncated = true;
	}
	blobmsg_close_table(&b, tbl);
	if (truncated)
		blobmsg_add_u8(&b, "truncated", true);
	return ubus_send_reply(ctx, req, b.head);
}

/* signal {mac?, since?, step?}: Wi-Fi signal history. With mac: points [start, avg, min, max,
 * rate] (dBm, Mbit/s) in step-second groups (a multiple of 300; default 300), oldest first, at
 * most SIG_POINTS (the newest; "truncated" if more). Without mac: a summary per client. */
enum { S_MAC, S_SINCE, S_STEP, __S_MAX };
static const struct blobmsg_policy signal_policy[__S_MAX] = {
	[S_MAC] = { .name = "mac", .type = BLOBMSG_TYPE_STRING },
	[S_SINCE] = { .name = "since", .type = BLOBMSG_TYPE_INT32 },
	[S_STEP] = { .name = "step", .type = BLOBMSG_TYPE_INT32 },
};

/* Group mac's buckets from since on into step-second points; add those after the first skip
 * to b if add is set. Returns the number of points. */
static unsigned sig_points(const uint8_t *mac, uint32_t since, uint32_t step, unsigned skip, bool add)
{
	unsigned k, total = nsigs + nsigopen, count = 0;
	uint32_t gstart = 0;
	int sum = 0, rsum = 0, n = 0, mn = 0, mx = 0;
	struct sigb tmp;

	for (k = 0; k <= total; k++) {
		const struct sigb *s = k < total ? sig_at(k, &tmp) : NULL;
		uint32_t g;

		if (s && (memcmp(s->mac, mac, 6) || s->start + SIG_STEP <= since))
			continue;
		g = s ? s->start - s->start % step : 0;
		if (n && (!s || g != gstart)) {
			if (count++ >= skip && add) {
				void *pt = blobmsg_open_array(&b, NULL);

				blobmsg_add_u32(&b, NULL, gstart);
				blobmsg_add_u32(&b, NULL, (uint32_t)div_round(sum, n));
				blobmsg_add_u32(&b, NULL, (uint32_t)mn);
				blobmsg_add_u32(&b, NULL, (uint32_t)mx);
				blobmsg_add_u32(&b, NULL, (uint32_t)div_round(rsum, n));
				blobmsg_close_array(&b, pt);
			}
			n = 0;
		}
		if (!s)
			break;
		if (!n) {
			gstart = g;
			sum = rsum = 0;
			mn = s->min;
			mx = s->max;
		}
		sum += s->avg;
		rsum += s->rate;
		n++;
		if (s->min < mn)
			mn = s->min;
		if (s->max > mx)
			mx = s->max;
	}
	return count;
}

static int m_signal(struct ubus_context *ctx, struct ubus_object *obj,
                    struct ubus_request_data *req, const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__S_MAX];
	uint32_t now = now_s(), since = now - 86400, step = SIG_STEP;
	uint8_t want[6];
	char mac[18];
	unsigned k;

	(void)obj; (void)method;
	blobmsg_parse(signal_policy, __S_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[S_SINCE])
		since = blobmsg_get_u32(tb[S_SINCE]);
	if (tb[S_STEP]) {
		step = blobmsg_get_u32(tb[S_STEP]);
		if (step < SIG_STEP || step > 86400 || step % SIG_STEP)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	if (tb[S_MAC] && !parse_mac(blobmsg_get_string(tb[S_MAC]), want))
		return UBUS_STATUS_INVALID_ARGUMENT;
	blob_buf_init(&b, 0);
	blobmsg_add_u32(&b, "now", now);
	blobmsg_add_u32(&b, "since", since);
	blobmsg_add_u32(&b, "step", step);
	if (tb[S_MAC]) {
		unsigned n = sig_points(want, since, step, 0, false), skip = n > SIG_POINTS ? n - SIG_POINTS : 0;
		void *arr = blobmsg_open_array(&b, "points");

		sig_points(want, since, step, skip, true);
		blobmsg_close_array(&b, arr);
		if (skip)
			blobmsg_add_u8(&b, "truncated", true);
	} else {
		static struct { uint8_t mac[6]; int8_t min, last_avg; int sum; unsigned n; uint32_t last; } sum[64];
		unsigned ns = 0, i;
		struct sigb tmp;
		void *tbl;

		for (k = 0; k < nsigs + nsigopen; k++) {
			const struct sigb *s = sig_at(k, &tmp);

			if (s->start + SIG_STEP <= since)
				continue;
			for (i = 0; i < ns && memcmp(sum[i].mac, s->mac, 6); i++)
				;
			if (i == ns) {
				if (ns == ARRAY_SIZE(sum))
					continue;
				memcpy(sum[ns].mac, s->mac, 6);
				sum[ns].min = s->min;
				sum[ns].sum = 0;
				sum[ns].n = 0;
				sum[ns].last = 0;
				ns++;
			}
			sum[i].sum += s->avg;
			sum[i].n++;
			if (s->min < sum[i].min)
				sum[i].min = s->min;
			if (s->start >= sum[i].last) {
				sum[i].last = s->start;
				sum[i].last_avg = s->avg;
			}
		}
		tbl = blobmsg_open_table(&b, "devices");
		for (i = 0; i < ns; i++) {
			void *t;

			snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", sum[i].mac[0], sum[i].mac[1],
			         sum[i].mac[2], sum[i].mac[3], sum[i].mac[4], sum[i].mac[5]);
			t = blobmsg_open_table(&b, mac);
			blobmsg_add_u32(&b, "buckets", sum[i].n);
			blobmsg_add_u32(&b, "avg", (uint32_t)div_round(sum[i].sum, (int)sum[i].n));
			blobmsg_add_u32(&b, "min", (uint32_t)(int32_t)sum[i].min);
			blobmsg_add_u32(&b, "last", sum[i].last);
			blobmsg_add_u32(&b, "last_avg", (uint32_t)(int32_t)sum[i].last_avg);
			blobmsg_close_table(&b, t);
		}
		blobmsg_close_table(&b, tbl);
	}
	return ubus_send_reply(ctx, req, b.head);
}

/* rename {mac, name?}: a custom name, which no other source replaces; without a name (or an
 * empty one) the name is reset: cleared and asked for again, so the next source heard wins.
 * Saved at once. Not in the anonymous ACL: only logged-in sessions can call it. */
enum { R_MAC, R_NAME, __R_MAX };
static const struct blobmsg_policy rename_policy[__R_MAX] = {
	[R_MAC] = { .name = "mac", .type = BLOBMSG_TYPE_STRING },
	[R_NAME] = { .name = "name", .type = BLOBMSG_TYPE_STRING },
};

/* Valid UTF-8 without control characters */
static bool text_ok(const char *s)
{
	const uint8_t *p = (const uint8_t *)s;

	while (*p) {
		unsigned n = 0, i;
		uint32_t c;

		if (*p < 0x20 || *p == 0x7f)
			return false;
		if (*p < 0x80) {
			p++;
			continue;
		}
		if ((*p & 0xe0) == 0xc0) { n = 1; c = *p & 0x1f; }
		else if ((*p & 0xf0) == 0xe0) { n = 2; c = *p & 0x0f; }
		else if ((*p & 0xf8) == 0xf0) { n = 3; c = *p & 0x07; }
		else
			return false;
		for (i = 1; i <= n; i++) {
			if ((p[i] & 0xc0) != 0x80)
				return false;
			c = c << 6 | (p[i] & 0x3f);
		}
		if (c < (n == 1 ? 0x80u : n == 2 ? 0x800u : 0x10000u) || c > 0x10ffff || (c >= 0xd800 && c < 0xe000) ||
		    (c >= 0x80 && c < 0xa0))
			return false;
		p += n + 1;
	}
	return true;
}

static int m_rename(struct ubus_context *ctx, struct ubus_object *obj,
                    struct ubus_request_data *req, const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__R_MAX];
	char name[NAME_LEN], mac[18];
	const char *in;
	uint8_t want[6];
	struct dev *d;
	size_t l;

	(void)obj; (void)method;
	blobmsg_parse(rename_policy, __R_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[R_MAC] || !parse_mac(blobmsg_get_string(tb[R_MAC]), want))
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (!(d = dev_find(want)))
		return UBUS_STATUS_NOT_FOUND;
	in = tb[R_NAME] ? blobmsg_get_string(tb[R_NAME]) : "";
	while (*in == ' ')
		in++;
	l = strlen(in);
	while (l && in[l - 1] == ' ')
		l--;
	if (l >= sizeof(name))
		return UBUS_STATUS_INVALID_ARGUMENT;
	memcpy(name, in, l);
	name[l] = '\0';
	if (!text_ok(name))
		return UBUS_STATUS_INVALID_ARGUMENT;
	snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", want[0], want[1], want[2], want[3], want[4], want[5]);
	if (l) {
		snprintf(d->name, sizeof(d->name), "%s", name);
		d->name_src = N_USER;
		syslog(LOG_INFO, "%s renamed to \"%s\"", mac, d->name);
	} else {
		d->name[0] = '\0';
		d->name_src = N_NONE;
		d->name_tried = 0;
		if (d->ip)
			send_name_queries(d);
		syslog(LOG_INFO, "%s: name reset", mac);
	}
	dirty = true;
	if (cfg_state)
		state_save();
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "mac", mac);
	blobmsg_add_string(&b, "name", d->name);
	blobmsg_add_string(&b, "name_source", name_src_names[d->name_src]);
	return ubus_send_reply(ctx, req, b.head);
}

static const struct ubus_method methods[] = {
	UBUS_METHOD_NOARG("devices", m_devices),
	UBUS_METHOD_NOARG("status", m_status),
	UBUS_METHOD("presence", m_presence, presence_policy),
	UBUS_METHOD("signal", m_signal, signal_policy),
	UBUS_METHOD("rename", m_rename, rename_policy),
};
static struct ubus_object_type obj_type = UBUS_OBJECT_TYPE("lanwatch", methods);
static struct ubus_object ubus_obj = {
	.name = "lanwatch", .type = &obj_type, .methods = methods, .n_methods = ARRAY_SIZE(methods),
};
static struct ubus_auto_conn conn;
static bool ubus_ever_connected;

static void ubus_connected(struct ubus_context *ctx)
{
	int ret = ubus_add_object(ctx, &ubus_obj);

	ubus_ever_connected = true;
	if (ret)
		syslog(LOG_ERR, "ubus_add_object: %s", ubus_strerror(ret));
}

/* ------------------------------------------------------------------ */

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  -i device    LAN bridge to watch (default br-lan)\n"
		"  -w device    Wi-Fi interface for signal of our own clients (default wlan0, '' = none)\n"
		"  -f file      keep the device list in file (written on new devices, daily, on stop)\n"
		"  -P file      keep presence and Wi-Fi signal history in file across restarts\n"
		"               (written on stop; use /tmp)\n"
		"  -o file      vendor table (default /usr/share/lanwatch/oui.bin)\n"
		"  -t seconds   ARP sweep interval (default 300, minimum 60)\n"
		"  -x days      forget devices not seen for this long (default 30, 0 = never)\n"
		"  -y days      the same for private (random) MAC addresses (default 7)\n"
		"  -H address   also read the Huawei's DHCP lease names (IPv4 address; admin\n"
		"               password in the environment variable LANWATCH_HUAWEI_PASSWORD)\n"
		"  -U user      Huawei admin user (default admin)\n"
		"  -E seconds   read the Huawei's leases this often (default 3600, minimum 300)\n"
		"  -s socket    ubus socket path\n", prog);
	exit(2);
}

int main(int argc, char **argv)
{
	int opt;
	struct sockaddr_in any;

	while ((opt = getopt(argc, argv, "i:w:f:o:t:s:H:U:E:x:y:P:h")) != -1) {
		switch (opt) {
		case 'i': cfg_if = optarg; break;
		case 'w': cfg_wifi = optarg; break;
		case 'f': cfg_state = *optarg ? optarg : NULL; break;
		case 'P': cfg_presence = *optarg ? optarg : NULL; break;
		case 'o': cfg_oui = optarg; break;
		case 't':
			cfg_sweep = (unsigned)strtoul(optarg, NULL, 10);
			if (cfg_sweep < 60 || cfg_sweep > 86400)
				usage(argv[0]);
			break;
		case 's': cfg_socket = optarg; break;
		case 'x': cfg_expire = (unsigned)strtoul(optarg, NULL, 10); break;
		case 'y': cfg_expire_private = (unsigned)strtoul(optarg, NULL, 10); break;
		case 'H': cfg_hw_host = *optarg ? optarg : NULL; break;
		case 'U': cfg_hw_user = optarg; break;
		case 'E':
			cfg_hw_every = (unsigned)strtoul(optarg, NULL, 10);
			if (cfg_hw_every < 300 || cfg_hw_every > 86400)
				usage(argv[0]);
			break;
		default: usage(argv[0]);
		}
	}
	if (optind != argc)
		usage(argv[0]);

	openlog("lanwatch", LOG_PID | LOG_PERROR, LOG_DAEMON);
	signal(SIGPIPE, SIG_IGN);
	if (cfg_state) {  /* create the directory (e.g. /srv/lanwatch) if needed */
		char dir[PATH_MAX], *slash;

		snprintf(dir, sizeof(dir), "%s", cfg_state);
		if ((slash = strrchr(dir, '/')) && slash != dir) {
			*slash = '\0';
			mkdir(dir, 0755);
		}
	}
	hc.fd.fd = -1;
	hc.cur = -1;
	hw.fd.fd = -1;
	if (cfg_hw_host) {
		struct in_addr a;
		const char *pw = getenv("LANWATCH_HUAWEI_PASSWORD");

		if (inet_pton(AF_INET, cfg_hw_host, &a) != 1)
			usage(argv[0]);
		if (pw && *pw) {
			cfg_hw_pass = strdup(pw);
			memset((char *)pw, 0, strlen(pw));  /* also wipes it from /proc/<pid>/environ */
			unsetenv("LANWATCH_HUAWEI_PASSWORD");
		}
	}
	oui_load();
	state_load();
	presence_load();

	udpfd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	memset(&any, 0, sizeof(any));
	any.sin_family = AF_INET;
	if (udpfd >= 0 && bind(udpfd, (struct sockaddr *)&any, sizeof(any)) < 0) {
		close(udpfd);
		udpfd = -1;
	}

	if_info();  /* address and netmask first: the parsers check senders against them */
	uloop_init();
	if (udpfd >= 0) {
		udpu.fd = udpfd;
		udpu.cb = udp_cb;
		uloop_fd_add(&udpu, ULOOP_READ);
	}
	if (!raw_open())
		syslog(LOG_WARNING, "%s not available yet; will retry", cfg_if);
	conn.path = cfg_socket;
	conn.cb = ubus_connected;
	ubus_auto_connect(&conn);
	sweep_timer.cb = sweep_cb;
	step_timer.cb = step_cb;
	uloop_timeout_set(&sweep_timer, 2000);
	wifi_timer.cb = wifi_cb;
	uloop_timeout_set(&wifi_timer, 1000);
	if (cfg_hw_host && cfg_hw_pass) {
		hw.fd.cb = hw_fd_cb;
		hw.timeout.cb = hw_timeout_cb;
		hw.timer.cb = hw_timer_cb;
		uloop_timeout_set(&hw.timer, 60 * 1000);  /* after the first sweep has found the devices */
		syslog(LOG_INFO, "reading DHCP lease names from the Huawei at %s every %us", cfg_hw_host, cfg_hw_every);
	}
	syslog(LOG_INFO, "watching %s, sweeping every %us", cfg_if, cfg_sweep);

	uloop_run();

	if (cfg_state && (dirty || unsaved_new))
		state_save();
	presence_save();
	if (ubus_ever_connected)
		ubus_shutdown(&conn.ctx);
	uloop_done();
	return 0;
}
