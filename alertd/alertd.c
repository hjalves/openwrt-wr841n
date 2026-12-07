/*
 * alertd: push alerts from the router to a phone, through ntfy.
 *
 * Every interval (60 s) it reads what the router's daemons already collect,
 * over local ubus: huawei.traffic (internet, LTE, public IP), lanwatch (new
 * devices) and weather (the station), plus /proc/meminfo. Rules turn that
 * into alerts: each rule is a small state machine (ok -> pending -> firing ->
 * resolved), and every message carries the time of the event, since it may
 * only be delivered later (an internet outage is usually reported when it's
 * over). Messages wait in a RAM queue (16) and are sent one at a time to an
 * ntfy server, as JSON, by a forked child process, so DNS, TCP and TLS never
 * block the event loop. Failed sends are retried with backoff (30 s doubling
 * to 10 min), and at once when the internet comes back.
 *
 * TLS is BearSSL (static), with real certificate validation: embedded roots
 * for ntfy.sh (ta.h) plus an optional PEM file. Nothing is sent before the
 * clock is set (certificate dates). No listener, no HTTP server; the ubus
 * object "alertd" (status, send, test) is for root and admin sessions only.
 *
 * The topic and token come from the environment (ALERTD_TOPIC, ALERTD_TOKEN),
 * not the command line, and are wiped there after reading.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <netdb.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <libubus.h>

#include "bearssl.h"
#include "ta.h"

#define MIN_VALID_TIME   1577836800u   /* 2020-01-01: the clock is set */
#define QUEUE_MAX        16
#define SEND_TIMEOUT     30            /* s, for the whole child */
#define RETRY_MIN        30            /* s */
#define RETRY_MAX        600
#define CALL_TIMEOUT_MS  2000          /* per ubus call */
#define COOLDOWN         (30 * 60)     /* after a rule resolves */
#define TITLE_MAX        96
#define BODY_MAX         512

/* ------------------------------------------------------------------ */
/* Configuration                                                      */

static const char *cfg_server = "https://ntfy.sh";
static char *cfg_topic, *cfg_token;
static const char *cfg_ca_file;
static unsigned cfg_interval = 60;
static const char *cfg_prefix = "Router";

struct opt { const char *name; long value; bool set; };
static struct opt opts[] = {
	{ "internet", 1, true }, { "internet_minutes", 3, true },
	{ "degraded", 1, true },
	{ "network_type", 1, true }, { "network_type_minutes", 10, true },
	{ "public_ip", 1, true },
	{ "new_device", 1, true }, { "new_device_private", 0, true },
	{ "weather_silent_minutes", 30, true },
	{ "frost_below", 0, false }, { "gust_above", 0, false }, { "rain_above", 0, false },
	{ "rsrp_below", 0, false }, { "sinr_below", 0, false }, { "signal_minutes", 30, true },
	{ "low_memory_kb", 3072, true }, { "low_memory_minutes", 5, true },
	{ "low_flash_kb", 200, true },
	{ "offline_minutes", 5, true },
	{ "boot", 1, true },
};

static struct opt *opt_find(const char *name)
{
	unsigned i;

	for (i = 0; i < sizeof(opts) / sizeof(opts[0]); i++)
		if (!strcmp(opts[i].name, name))
			return &opts[i];
	return NULL;
}

static bool opt_on(const char *name)  { struct opt *o = opt_find(name); return o && o->set && o->value; }
static bool opt_set(const char *name) { struct opt *o = opt_find(name); return o && o->set; }
static long opt_val(const char *name) { struct opt *o = opt_find(name); return o ? o->value : 0; }

/* Watched devices: an event when one comes online or goes offline */
#define WATCH_MAX 16
enum { W_UNKNOWN, W_ONLINE, W_OFFLINE };
static struct watch {
	char mac[18];
	bool on, off;            /* in watch_online / watch_offline */
	int state;
	time_t away_since;       /* lanwatch says offline, waiting out offline_minutes */
	time_t since;            /* when the current state began (0 = baseline) */
} watches[WATCH_MAX];
static unsigned nwatch;

/* "aa:bb:cc:dd:ee:ff" in any case; false if it isn't a MAC */
static bool mac_norm(const char *in, size_t len, char out[18])
{
	size_t i;

	if (len != 17)
		return false;
	for (i = 0; i < 17; i++) {
		char c = in[i];

		if (i % 3 == 2 ? c != ':' && c != '-' : !isxdigit((unsigned char)c))
			return false;
		out[i] = i % 3 == 2 ? ':' : (char)tolower((unsigned char)c);
	}
	out[17] = 0;
	return true;
}

/* watch_online / watch_offline: MACs separated by spaces or commas */
static bool watch_parse(const char *list, bool online)
{
	const char *p = list;

	while (*p) {
		size_t n = strcspn(p, " ,");
		char mac[18];
		unsigned i;

		if (n) {
			if (!mac_norm(p, n, mac))
				return false;
			for (i = 0; i < nwatch && strcmp(watches[i].mac, mac); i++)
				;
			if (i == nwatch) {
				if (nwatch == WATCH_MAX)
					return false;
				memset(&watches[nwatch], 0, sizeof(watches[0]));
				memcpy(watches[nwatch++].mac, mac, sizeof(mac));
			}
			if (online)
				watches[i].on = true;
			else
				watches[i].off = true;
		}
		p += n;
		p += strspn(p, " ,");
	}
	return true;
}

/* "-o name=value"; an empty value unsets it (rule off) */
static bool opt_parse(const char *s)
{
	const char *eq = strchr(s, '=');
	char name[40], *end;
	struct opt *o;

	if (!eq || (size_t)(eq - s) >= sizeof(name))
		return false;
	memcpy(name, s, eq - s);
	name[eq - s] = 0;
	if (!strcmp(name, "watch_online") || !strcmp(name, "watch_offline"))
		return watch_parse(eq + 1, name[6] == 'o' && name[7] == 'n');
	if (!(o = opt_find(name)))
		return false;
	if (!eq[1]) {
		o->set = false;
		return true;
	}
	o->value = strtol(eq + 1, &end, 10);
	o->set = !*end;
	return o->set;
}

/* ------------------------------------------------------------------ */
/* Text helpers                                                       */

/* Copy untrusted text as valid UTF-8 without control characters
 * (invalid bytes become '?'), truncated to fit. */
static void clean_text(char *out, size_t size, const char *in)
{
	size_t o = 0;
	const unsigned char *p = (const unsigned char *)in;

	while (*p && o + 1 < size) {
		unsigned c = *p, n = c < 0x80 ? 0 : (c & 0xe0) == 0xc0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : (c & 0xf8) == 0xf0 ? 3 : 9;
		unsigned i;

		if (n != 9 && o + n + 1 >= size)   /* no room for the whole character */
			break;

		if (n == 9 || (n == 1 && c < 0xc2)) {
			out[o++] = '?';
			p++;
			continue;
		}
		for (i = 1; i <= n; i++)
			if ((p[i] & 0xc0) != 0x80)
				break;
		if (i <= n) {
			out[o++] = '?';
			p++;
			continue;
		}
		if (n == 0 && (c < 0x20 || c == 0x7f))
			out[o++] = ' ';
		else
			for (i = 0; i <= n; i++)
				out[o++] = p[i];
		p += n + 1;
	}
	out[o] = 0;
}

/* Append s to a JSON string being built in b (len in *n), escaped. */
static void json_esc(char *b, size_t size, size_t *n, const char *s)
{
	for (; *s && *n + 7 < size; s++) {
		unsigned char c = (unsigned char)*s;

		if (c == '"' || c == '\\') {
			b[(*n)++] = '\\';
			b[(*n)++] = c;
		} else if (c < 0x20) {
			*n += snprintf(b + *n, size - *n, "\\u%04x", c);
		} else {
			b[(*n)++] = c;
		}
	}
	b[*n] = 0;
}

/* "14:02", or "Dec 3 14:02" if not today */
static const char *when(time_t t, char *buf, size_t size)
{
	struct tm tm, now;
	time_t n = time(NULL);

	localtime_r(&t, &tm);
	localtime_r(&n, &now);
	if (tm.tm_yday == now.tm_yday && tm.tm_year == now.tm_year)
		strftime(buf, size, "%H:%M", &tm);
	else
		strftime(buf, size, "%b %e %H:%M", &tm);
	return buf;
}

static const char *duration(long s, char *buf, size_t size)
{
	if (s < 0)
		s = 0;
	if (s < 3600)
		snprintf(buf, size, "%ld min", (s + 30) / 60);
	else if (s < 86400)
		snprintf(buf, size, "%ld h %02ld min", s / 3600, (s % 3600) / 60);
	else
		snprintf(buf, size, "%ld d %ld h", s / 86400, (s % 86400) / 3600);
	return buf;
}

/* ------------------------------------------------------------------ */
/* Message queue                                                      */

enum { MSG_EVENT, MSG_PROBLEM, MSG_RESOLVED };

struct msg {
	bool used;
	char key[24];
	int kind;
	time_t time;              /* when the event happened */
	time_t start;             /* MSG_PROBLEM: start of the problem */
	char title[TITLE_MAX];
	char body[BODY_MAX];
	int priority;             /* 1-5 */
	const char *tag;
};

static struct msg queue[QUEUE_MAX];   /* in order: oldest first */
static unsigned queued, dropped, dropped_sending;
static int sending = -1;              /* queue index being sent, or -1 */

static void send_kick(void);

static struct msg *queue_add(const char *key, int kind, time_t t, int prio, const char *tag)
{
	struct msg *m;

	if (queued == QUEUE_MAX) {
		/* drop the oldest that isn't being sent */
		unsigned i = sending == 0 ? 1 : 0;

		memmove(&queue[i], &queue[i + 1], (QUEUE_MAX - i - 1) * sizeof(queue[0]));
		if (sending > (int)i)
			sending--;
		queued--;
		dropped++;
	}
	m = &queue[queued++];
	memset(m, 0, sizeof(*m));
	m->used = true;
	snprintf(m->key, sizeof(m->key), "%s", key);
	m->kind = kind;
	m->time = t;
	m->priority = prio;
	m->tag = tag;
	return m;
}

static void queue_remove(unsigned i)
{
	memmove(&queue[i], &queue[i + 1], (queued - i - 1) * sizeof(queue[0]));
	queued--;
	if (sending > (int)i)
		sending--;
	else if (sending == (int)i)
		sending = -1;
}

static void msg_set(struct msg *m, const char *title, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void msg_set(struct msg *m, const char *title, const char *fmt, ...)
{
	va_list ap;

	snprintf(m->title, sizeof(m->title), "%s: %s", cfg_prefix, title);
	va_start(ap, fmt);
	vsnprintf(m->body, sizeof(m->body), fmt, ap);
	va_end(ap);
	syslog(LOG_NOTICE, "queued: %s: %s", title, m->body);
	send_kick();
}

/* An unsent problem message for this key, if any */
static struct msg *queue_find_problem(const char *key)
{
	unsigned i;

	for (i = 0; i < queued; i++)
		if ((int)i != sending && queue[i].kind == MSG_PROBLEM && !strcmp(queue[i].key, key))
			return &queue[i];
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Sending: a forked child does DNS, TCP, TLS and the HTTP request    */

static struct { bool tls; char host[128]; char port[8]; char path[128]; } srv;

static bool parse_server(const char *url)
{
	const char *h, *e, *colon;

	if (!strncmp(url, "https://", 8)) {
		srv.tls = true;
		h = url + 8;
	} else if (!strncmp(url, "http://", 7)) {
		srv.tls = false;
		h = url + 7;
	} else {
		return false;
	}
	e = h + strcspn(h, "/");
	colon = memchr(h, ':', e - h);
	if ((colon ? colon : e) == h || (size_t)((colon ? colon : e) - h) >= sizeof(srv.host))
		return false;
	snprintf(srv.host, sizeof(srv.host), "%.*s", (int)((colon ? colon : e) - h), h);
	if (colon)
		snprintf(srv.port, sizeof(srv.port), "%.*s", (int)(e - colon - 1), colon + 1);
	else
		strcpy(srv.port, srv.tls ? "443" : "80");
	/* ntfy's JSON publishing goes to the server root (or the root under a path prefix) */
	snprintf(srv.path, sizeof(srv.path), "%s", *e ? e : "/");
	return atoi(srv.port) > 0;
}

static int sock_read(void *ctx, unsigned char *buf, size_t len)
{
	ssize_t n;

	do n = read(*(int *)ctx, buf, len); while (n < 0 && errno == EINTR);
	return n > 0 ? (int)n : -1;
}

static int sock_write(void *ctx, const unsigned char *buf, size_t len)
{
	ssize_t n;

	do n = write(*(int *)ctx, buf, len); while (n < 0 && errno == EINTR);
	return n > 0 ? (int)n : -1;
}

/* Extra trust anchors from a PEM file (in the child) */
struct vbuf { unsigned char *buf; size_t len; };

static void vbuf_add(void *ctx, const void *data, size_t len)
{
	struct vbuf *v = ctx;
	unsigned char *b = realloc(v->buf, v->len + len);

	if (!b)
		return;
	memcpy(b + v->len, data, len);
	v->buf = b;
	v->len += len;
}

static unsigned char *dup_bytes(const void *p, size_t n)
{
	unsigned char *d = malloc(n ? n : 1);

	if (d)
		memcpy(d, p, n);
	return d;
}

static size_t load_anchors(const char *file, br_x509_trust_anchor **out, size_t n)
{
	FILE *f = fopen(file, "r");
	struct vbuf pem = { 0 }, der = { 0 };
	unsigned char chunk[4096];
	br_pem_decoder_context pc;
	size_t r, off;
	bool in_cert = false;

	if (!f)
		return n;
	while ((r = fread(chunk, 1, sizeof(chunk), f)) > 0)
		vbuf_add(&pem, chunk, r);
	fclose(f);
	br_pem_decoder_init(&pc);
	for (off = 0; off < pem.len;) {
		off += br_pem_decoder_push(&pc, pem.buf + off, pem.len - off);
		switch (br_pem_decoder_event(&pc)) {
		case BR_PEM_BEGIN_OBJ:
			in_cert = !strcmp(br_pem_decoder_name(&pc), "CERTIFICATE");
			der.len = 0;
			br_pem_decoder_setdest(&pc, in_cert ? vbuf_add : NULL, &der);
			break;
		case BR_PEM_END_OBJ:
			if (in_cert && der.len) {
				br_x509_decoder_context dc;
				struct vbuf dn = { 0 };
				const br_x509_pkey *pk;
				br_x509_trust_anchor *ta, *grown = realloc(*out, (n + 1) * sizeof(**out));

				if (!grown)
					break;
				*out = grown;
				br_x509_decoder_init(&dc, vbuf_add, &dn);
				br_x509_decoder_push(&dc, der.buf, der.len);
				if (!(pk = br_x509_decoder_get_pkey(&dc)))
					break;
				ta = &(*out)[n];
				memset(ta, 0, sizeof(*ta));
				ta->dn.data = dn.buf;
				ta->dn.len = dn.len;
				ta->flags = br_x509_decoder_isCA(&dc) ? BR_X509_TA_CA : 0;
				ta->pkey.key_type = pk->key_type;
				if (pk->key_type == BR_KEYTYPE_RSA) {
					ta->pkey.key.rsa.n = dup_bytes(pk->key.rsa.n, pk->key.rsa.nlen);
					ta->pkey.key.rsa.nlen = pk->key.rsa.nlen;
					ta->pkey.key.rsa.e = dup_bytes(pk->key.rsa.e, pk->key.rsa.elen);
					ta->pkey.key.rsa.elen = pk->key.rsa.elen;
				} else {
					ta->pkey.key.ec.curve = pk->key.ec.curve;
					ta->pkey.key.ec.q = dup_bytes(pk->key.ec.q, pk->key.ec.qlen);
					ta->pkey.key.ec.qlen = pk->key.ec.qlen;
				}
				n++;
			}
			in_cert = false;
			break;
		case BR_PEM_ERROR:
			return n;
		}
	}
	return n;
}

static void child_result(int fd, const char *fmt, ...) __attribute__((format(printf, 2, 3), noreturn));
static void child_result(int fd, const char *fmt, ...)
{
	char buf[160];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (write(fd, buf, n > 0 ? (size_t)n : 0) < 0) {}
	_exit(0);
}

static void child_timeout(int sig)
{
	(void)sig;
	_exit(1);   /* the parent reports "no answer within 30 s" */
}

/* Child: send req (len bytes) and report "OK nnn", "DROP nnn ..." or an error, then exit. */
static void child_send(int out, const char *req, size_t len)
{
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res;
	static br_ssl_client_context sc;
	static br_x509_minimal_context xc;
	static unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
	br_sslio_context ioc;
	char resp[256];
	size_t have = 0;
	int fd, err, n, code;

	signal(SIGALRM, child_timeout);
	alarm(SEND_TIMEOUT);
	if ((err = getaddrinfo(srv.host, srv.port, &hints, &res)))
		child_result(out, "ERR dns %s: %s", srv.host, gai_strerror(err));
	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0 || connect(fd, res->ai_addr, res->ai_addrlen) < 0)
		child_result(out, "ERR connect %s:%s: %s", srv.host, srv.port, strerror(errno));
	freeaddrinfo(res);

	if (srv.tls) {
		br_x509_trust_anchor *tas = malloc(sizeof(TAs));
		size_t nta = TAs_NUM;

		if (!tas)
			child_result(out, "ERR out of memory");
		memcpy(tas, TAs, sizeof(TAs));
		if (cfg_ca_file)
			nta = load_anchors(cfg_ca_file, &tas, nta);
		br_ssl_client_init_full(&sc, &xc, tas, nta);
		br_ssl_engine_set_versions(&sc.eng, BR_TLS12, BR_TLS12);
		br_ssl_engine_set_buffer(&sc.eng, iobuf, sizeof(iobuf), 1);
		if (!br_ssl_client_reset(&sc, srv.host, 0))
			child_result(out, "ERR tls setup");
		br_sslio_init(&ioc, &sc.eng, sock_read, &fd, sock_write, &fd);
		if (br_sslio_write_all(&ioc, req, len) < 0 || br_sslio_flush(&ioc) < 0) {
			int e = br_ssl_engine_last_error(&sc.eng);

			child_result(out, "ERR tls %d (%s)", e,
				e == BR_ERR_X509_NOT_TRUSTED ? "certificate not trusted" :
				e == BR_ERR_X509_EXPIRED ? "certificate expired, or the clock is wrong" :
				e == BR_ERR_X509_BAD_SERVER_NAME ? "certificate is for another name" :
				e == BR_ERR_BAD_VERSION ? "server needs a TLS version other than 1.2" :
				e == BR_ERR_IO ? "connection closed" : "handshake or send failed");
		}
		while (have < sizeof(resp) - 1 && !memchr(resp, '\n', have)) {
			n = br_sslio_read(&ioc, resp + have, sizeof(resp) - 1 - have);
			if (n <= 0)
				break;
			have += n;
		}
	} else {
		size_t off = 0;

		while (off < len) {
			n = sock_write(&fd, (const unsigned char *)req + off, len - off);
			if (n < 0)
				child_result(out, "ERR send: %s", strerror(errno));
			off += n;
		}
		while (have < sizeof(resp) - 1 && !memchr(resp, '\n', have)) {
			n = sock_read(&fd, (unsigned char *)resp + have, sizeof(resp) - 1 - have);
			if (n <= 0)
				break;
			have += n;
		}
	}
	resp[have] = 0;
	if (sscanf(resp, "HTTP/%*d.%*d %d", &code) != 1)
		child_result(out, "ERR no HTTP answer%s", srv.tls && br_ssl_engine_last_error(&sc.eng) ?
		             " (TLS error)" : "");
	if (code >= 200 && code < 300)
		child_result(out, "OK %d", code);
	/* a request the server rejects won't get better: drop it (but 429 = slow down) */
	if (code >= 400 && code < 500 && code != 429)
		child_result(out, "DROP HTTP %d", code);
	child_result(out, "ERR HTTP %d", code);
}

static struct uloop_process send_proc;
static struct uloop_fd send_pipe = { .fd = -1 };
static struct uloop_timeout send_timer;
static char send_buf[160];
static size_t send_len;
static unsigned retry_delay, sends_ok, sends_failed;
static time_t last_send_time;
static char last_send_result[160];

static void send_done(void)
{
	bool ok = !strncmp(send_buf, "OK", 2), drop = !strncmp(send_buf, "DROP", 4);
	unsigned delay;

	if (send_pipe.fd >= 0) {
		uloop_fd_delete(&send_pipe);
		close(send_pipe.fd);
		send_pipe.fd = -1;
	}
	if (!send_len)
		snprintf(send_buf, sizeof(send_buf), "ERR no answer within %d s", SEND_TIMEOUT);
	last_send_time = time(NULL);
	snprintf(last_send_result, sizeof(last_send_result), "%s", send_buf);
	if (sending >= 0 && (ok || drop)) {
		if (drop)
			syslog(LOG_WARNING, "dropped '%s': the server refused it (%s)", queue[sending].title, send_buf);
		queue_remove(sending);
	}
	sending = -1;
	if (ok) {
		dropped -= dropped_sending < dropped ? dropped_sending : dropped;
		sends_ok++;
		retry_delay = 0;
		delay = 0;
	} else {
		sends_failed++;
		if (!drop) {
			retry_delay = retry_delay ? retry_delay * 2 : RETRY_MIN;
			if (retry_delay > RETRY_MAX)
				retry_delay = RETRY_MAX;
			syslog(LOG_INFO, "send failed (%s); retrying in %u s", send_buf, retry_delay);
		}
		delay = drop ? 0 : retry_delay;
	}
	uloop_timeout_set(&send_timer, delay * 1000);
}

static void send_pipe_cb(struct uloop_fd *u, unsigned int events)
{
	ssize_t n;

	(void)events;
	while (send_len < sizeof(send_buf) - 1 &&
	       (n = read(u->fd, send_buf + send_len, sizeof(send_buf) - 1 - send_len)) > 0)
		send_len += n;
	send_buf[send_len] = 0;
}

static void send_reaped(struct uloop_process *p, int status)
{
	(void)p; (void)status;
	send_pipe_cb(&send_pipe, 0);   /* whatever is left */
	send_done();
}

/* Build the ntfy request for queue[i] */
static size_t build_request(const struct msg *m, char *req, size_t size)
{
	char body[1400], text[BODY_MAX + 64];
	size_t n = 0;

	snprintf(text, sizeof(text), "%s", m->body);
	if (dropped) {
		size_t l = strlen(text);
		snprintf(text + l, sizeof(text) - l, " (%u earlier alert%s dropped)", dropped, dropped == 1 ? "" : "s");
	}
	n = snprintf(body, sizeof(body), "{\"topic\":\"");
	json_esc(body, sizeof(body), &n, cfg_topic);
	n += snprintf(body + n, sizeof(body) - n, "\",\"title\":\"");
	json_esc(body, sizeof(body), &n, m->title);
	n += snprintf(body + n, sizeof(body) - n, "\",\"message\":\"");
	json_esc(body, sizeof(body), &n, text);
	n += snprintf(body + n, sizeof(body) - n, "\",\"priority\":%d", m->priority);
	if (m->tag)
		n += snprintf(body + n, sizeof(body) - n, ",\"tags\":[\"%s\"]", m->tag);
	n += snprintf(body + n, sizeof(body) - n, "}");
	return snprintf(req, size,
		"POST %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: alertd\r\nContent-Type: application/json\r\n"
		"%s%s%sContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
		srv.path, srv.host, cfg_token ? "Authorization: Bearer " : "", cfg_token ? cfg_token : "",
		cfg_token ? "\r\n" : "", n, body);
}

static void send_next(struct uloop_timeout *t)
{
	char req[2048];
	size_t len;
	int pfd[2];
	pid_t pid;

	(void)t;
	if (sending >= 0 || !queued || send_proc.pending)
		return;
	if ((unsigned)time(NULL) < MIN_VALID_TIME) {   /* certificate dates can't be checked yet */
		uloop_timeout_set(&send_timer, 10000);
		return;
	}
	sending = 0;
	len = build_request(&queue[0], req, sizeof(req));
	if (pipe(pfd) < 0) {
		sending = -1;
		uloop_timeout_set(&send_timer, RETRY_MIN * 1000);
		return;
	}
	pid = fork();
	if (pid < 0) {
		close(pfd[0]);
		close(pfd[1]);
		sending = -1;
		uloop_timeout_set(&send_timer, RETRY_MIN * 1000);
		return;
	}
	if (!pid) {
		close(pfd[0]);
		child_send(pfd[1], req, len);
		_exit(0);
	}
	close(pfd[1]);
	memset(req, 0, sizeof(req));   /* it holds the topic */
	dropped_sending = dropped;   /* reported in this message, if it gets through */
	send_len = 0;
	send_buf[0] = 0;
	fcntl(pfd[0], F_SETFL, O_NONBLOCK);
	send_pipe.fd = pfd[0];
	send_pipe.cb = send_pipe_cb;
	uloop_fd_add(&send_pipe, ULOOP_READ);
	send_proc.pid = pid;
	send_proc.cb = send_reaped;
	uloop_process_add(&send_proc);
}

/* Send now if idle; called when something is queued */
static void send_kick(void)
{
	if (sending < 0 && !send_proc.pending && !retry_delay)
		uloop_timeout_set(&send_timer, 100);
}

/* After the internet comes back: don't wait out the backoff */
static void send_retry_now(void)
{
	retry_delay = 0;
	if (sending < 0 && !send_proc.pending)
		uloop_timeout_set(&send_timer, 100);
}

/* ------------------------------------------------------------------ */
/* What the other daemons report                                      */

#define DEV_MAX 64

struct device_info {
	char mac[18], ip[16], name[48], vendor[40];
	bool private_mac, online;
	uint32_t first_seen, last_seen;
};

static struct {
	bool ok;                      /* huawei.traffic answered */
	uint32_t failures, last_success;
	char public_ip[16];
	bool have_sample;
	uint32_t time;                /* the latest sample */
	bool has_conn, has_net, has_ping, has_rtt, has_sig;
	uint32_t conn_status, net_type, ping_sent, ping_lost, ping_ok, rtt_avg;
	int32_t rsrp, sinr;
} tr;

static struct {
	bool ok, have_devices;
	uint32_t devices, new_count, sweeps;
	unsigned ndev;
	struct device_info dev[DEV_MAX];
	time_t devices_fetched;
} lw;

static struct {
	bool ok;
	uint32_t time, last_upload;
	bool has_temp, has_gust, has_rain;
	int32_t temp, gust, rain_rate;
} wx;

static long mem_available_kb = -1;

static void read_meminfo(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[128];
	long v;

	mem_available_kb = -1;
	if (!f)
		return;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "MemAvailable: %ld kB", &v) == 1)
			mem_available_kb = v;
	fclose(f);
}

/* Free space on the writable flash (the JFFS2 overlay); -1 if there is none */
#define FLASH_PATH "/overlay"
static long flash_free_kb = -1, flash_total_kb = -1;

static void read_flash(void)
{
	struct statvfs sv;

	flash_free_kb = flash_total_kb = -1;
	if (statvfs(FLASH_PATH, &sv) == 0 && sv.f_blocks) {
		flash_free_kb = (long)((unsigned long long)sv.f_bavail * sv.f_frsize / 1024);
		flash_total_kb = (long)((unsigned long long)sv.f_blocks * sv.f_frsize / 1024);
	}
}

static long read_uptime(void)
{
	FILE *f = fopen("/proc/uptime", "r");
	double up = -1;

	if (f) {
		if (fscanf(f, "%lf", &up) != 1)
			up = -1;
		fclose(f);
	}
	return (long)up;
}

/* blobmsg helpers: an int field of any width, or a bool */
static bool get_int(struct blob_attr *a, int32_t *v)
{
	if (!a)
		return false;
	switch (blobmsg_type(a)) {
	case BLOBMSG_TYPE_INT8:  *v = blobmsg_get_u8(a); return true;
	case BLOBMSG_TYPE_INT16: *v = (int16_t)blobmsg_get_u16(a); return true;
	case BLOBMSG_TYPE_INT32: *v = (int32_t)blobmsg_get_u32(a); return true;
	case BLOBMSG_TYPE_INT64: *v = (int32_t)blobmsg_get_u64(a); return true;
	default: return false;
	}
}

static bool get_uint(struct blob_attr *a, uint32_t *v)
{
	int32_t i;

	if (!get_int(a, &i))
		return false;
	*v = (uint32_t)i;
	return true;
}

static const char *get_str(struct blob_attr *a)
{
	return a && blobmsg_type(a) == BLOBMSG_TYPE_STRING ? blobmsg_get_string(a) : "";
}

static struct blob_attr *find(struct blob_attr *tbl, const char *name)
{
	struct blob_attr *cur;
	int rem;

	if (!tbl)
		return NULL;
	blobmsg_for_each_attr(cur, tbl, rem)
		if (!strcmp(blobmsg_name(cur), name))
			return cur;
	return NULL;
}

/* Replies: blob_data(msg) is the top-level table */
static struct blob_attr *reply_table(struct blob_attr *msg)
{
	static struct blob_buf b;

	blob_buf_init(&b, 0);
	blobmsg_add_field(&b, BLOBMSG_TYPE_TABLE, "r", blob_data(msg), blob_len(msg));
	return blob_memdup(blob_data(b.head));   /* caller frees */
}

static void parse_traffic_latest(struct blob_attr *t)
{
	struct blob_attr *s = find(t, "sample");
	int32_t v;

	tr.have_sample = s && get_uint(find(s, "time"), &tr.time);
	if (!tr.have_sample)
		return;
	tr.has_conn = get_uint(find(s, "conn_status"), &tr.conn_status);
	tr.has_net = get_uint(find(s, "net_type"), &tr.net_type);
	tr.has_ping = get_uint(find(s, "ping_sent"), &tr.ping_sent) && tr.ping_sent > 0;
	if (tr.has_ping) {
		get_uint(find(s, "ping_lost"), &tr.ping_lost);
		if (!get_uint(find(s, "ping_ok"), &tr.ping_ok))
			tr.ping_ok = 0;
	}
	tr.has_rtt = get_uint(find(s, "rtt_avg"), &tr.rtt_avg);
	tr.has_sig = get_int(find(s, "rsrp"), &tr.rsrp) && get_int(find(s, "sinr"), &tr.sinr);
	(void)v;
}

static void parse_traffic_status(struct blob_attr *t)
{
	struct blob_attr *pip = find(t, "public_ip");

	if (!get_uint(find(t, "failures"), &tr.failures))
		tr.failures = 0;
	get_uint(find(t, "last_success"), &tr.last_success);
	snprintf(tr.public_ip, sizeof(tr.public_ip), "%s", get_str(find(pip, "address")));
}

static void parse_lanwatch_status(struct blob_attr *t)
{
	get_uint(find(t, "devices"), &lw.devices);
	if (!get_uint(find(t, "new"), &lw.new_count))
		lw.new_count = 0;
	if (!get_uint(find(t, "sweeps"), &lw.sweeps))
		lw.sweeps = 0;
}

static void parse_lanwatch_devices(struct blob_attr *t)
{
	struct blob_attr *arr = find(t, "devices"), *d;
	int rem;

	lw.ndev = 0;
	if (!arr || blobmsg_type(arr) != BLOBMSG_TYPE_ARRAY)
		return;
	blobmsg_for_each_attr(d, arr, rem) {
		struct device_info *x;
		uint32_t fs;

		if (lw.ndev == DEV_MAX)
			break;
		if (!get_uint(find(d, "first_seen"), &fs))
			continue;
		x = &lw.dev[lw.ndev++];
		x->first_seen = fs;
		clean_text(x->mac, sizeof(x->mac), get_str(find(d, "mac")));
		clean_text(x->ip, sizeof(x->ip), get_str(find(d, "ip")));
		clean_text(x->name, sizeof(x->name), get_str(find(d, "name")));
		clean_text(x->vendor, sizeof(x->vendor), get_str(find(d, "vendor")));
		x->private_mac = find(d, "private_mac") && blobmsg_get_bool(find(d, "private_mac"));
		x->online = find(d, "online") && blobmsg_get_bool(find(d, "online"));
		if (!get_uint(find(d, "last_seen"), &x->last_seen))
			x->last_seen = 0;
	}
	lw.have_devices = true;
	lw.devices_fetched = time(NULL);
}

static void parse_weather_latest(struct blob_attr *t)
{
	struct blob_attr *s = find(t, "sample");

	if (!s || !get_uint(find(s, "time"), &wx.time))
		return;
	wx.has_temp = get_int(find(s, "temp"), &wx.temp);
	wx.has_gust = get_int(find(s, "gust"), &wx.gust);
	wx.has_rain = get_int(find(s, "rain_rate"), &wx.rain_rate);
}

static void parse_weather_status(struct blob_attr *t)
{
	if (!get_uint(find(t, "last_upload"), &wx.last_upload))
		wx.last_upload = 0;
}

/* ------------------------------------------------------------------ */
/* Polling over ubus                                                  */

static struct ubus_auto_conn conn;
static bool ubus_up;

enum { OBJ_TRAFFIC, OBJ_LANWATCH, OBJ_WEATHER, OBJ_N };
static const char *const obj_names[OBJ_N] = { "huawei.traffic", "lanwatch", "weather" };
static uint32_t obj_id[OBJ_N];
static bool obj_missing_logged[OBJ_N];

struct call {
	struct ubus_request req;
	struct uloop_timeout timeout;
	int obj;
	void (*parse)(struct blob_attr *);
	bool active, ok;
};

enum { C_TR_LATEST, C_TR_STATUS, C_LW_STATUS, C_LW_DEVICES, C_WX_LATEST, C_WX_STATUS, C_N };
static struct call calls[C_N];
static int calls_pending;
static void poll_done(void);

static void call_data(struct ubus_request *req, int type, struct blob_attr *msg)
{
	struct call *c = container_of(req, struct call, req);
	struct blob_attr *t;

	(void)type;
	if (!msg || !(t = reply_table(msg)))
		return;
	c->parse(t);
	free(t);
	c->ok = true;
}

static void call_finish(struct call *c)
{
	if (!c->active)
		return;
	c->active = false;
	uloop_timeout_cancel(&c->timeout);
	if (--calls_pending == 0)
		poll_done();
}

static void call_complete(struct ubus_request *req, int ret)
{
	struct call *c = container_of(req, struct call, req);

	if (ret) {
		c->ok = false;
		obj_id[c->obj] = 0;   /* e.g. the daemon restarted under a new object ID: look it up again */
	}
	call_finish(c);
}

static void call_timeout(struct uloop_timeout *t)
{
	struct call *c = container_of(t, struct call, timeout);

	ubus_abort_request(&conn.ctx, &c->req);
	c->ok = false;
	obj_id[c->obj] = 0;   /* look it up again next time */
	call_finish(c);
}

static void call_start(int i, int obj, const char *method, void (*parse)(struct blob_attr *))
{
	static struct blob_buf b;
	struct call *c = &calls[i];

	c->ok = false;
	c->obj = obj;
	c->parse = parse;
	if (!obj_id[obj] && ubus_lookup_id(&conn.ctx, obj_names[obj], &obj_id[obj])) {
		obj_id[obj] = 0;
		return;
	}
	blob_buf_init(&b, 0);
	memset(&c->req, 0, sizeof(c->req));
	if (ubus_invoke_async(&conn.ctx, obj_id[obj], method, b.head, &c->req)) {
		obj_id[obj] = 0;
		return;
	}
	c->req.data_cb = call_data;
	c->req.complete_cb = call_complete;
	ubus_complete_request_async(&conn.ctx, &c->req);
	c->timeout.cb = call_timeout;
	uloop_timeout_set(&c->timeout, CALL_TIMEOUT_MS);
	c->active = true;
	calls_pending++;
}

static struct uloop_timeout poll_timer;
static bool polling;
static uint32_t prev_lw_devices, prev_lw_new;
static bool devices_due;   /* lanwatch's counts changed: fetch the list at the next poll */

static void poll_start(struct uloop_timeout *t)
{
	bool want_devices;

	uloop_timeout_set(t, cfg_interval * 1000);
	if (!ubus_up || polling)
		return;
	polling = true;
	calls_pending = 1;   /* held until all calls are started */
	read_meminfo();
	read_flash();
	call_start(C_TR_LATEST, OBJ_TRAFFIC, "latest", parse_traffic_latest);
	call_start(C_TR_STATUS, OBJ_TRAFFIC, "status", parse_traffic_status);
	call_start(C_LW_STATUS, OBJ_LANWATCH, "status", parse_lanwatch_status);
	want_devices = nwatch || (opt_on("new_device") &&
		(!lw.have_devices || devices_due || time(NULL) - lw.devices_fetched >= 300));
	calls[C_LW_DEVICES].ok = false;
	if (want_devices)
		call_start(C_LW_DEVICES, OBJ_LANWATCH, "devices", parse_lanwatch_devices);
	call_start(C_WX_LATEST, OBJ_WEATHER, "latest", parse_weather_latest);
	call_start(C_WX_STATUS, OBJ_WEATHER, "status", parse_weather_status);
	if (--calls_pending == 0)
		poll_done();
}

static void note_presence(int obj, bool ok)
{
	if (!ok && !obj_missing_logged[obj]) {
		syslog(LOG_INFO, "%s isn't answering; its rules are off until it does", obj_names[obj]);
		obj_missing_logged[obj] = true;
	} else if (ok && obj_missing_logged[obj]) {
		syslog(LOG_INFO, "%s answers again", obj_names[obj]);
		obj_missing_logged[obj] = false;
	}
}

static void evaluate(time_t now);

static void poll_done(void)
{
	tr.ok = calls[C_TR_LATEST].ok && calls[C_TR_STATUS].ok;
	lw.ok = calls[C_LW_STATUS].ok;
	wx.ok = calls[C_WX_LATEST].ok;
	if (!calls[C_TR_LATEST].ok)
		tr.have_sample = false;
	note_presence(OBJ_TRAFFIC, tr.ok);
	note_presence(OBJ_LANWATCH, lw.ok);
	note_presence(OBJ_WEATHER, wx.ok);
	polling = false;
	evaluate(time(NULL));
	if (calls[C_LW_DEVICES].ok)
		devices_due = false;
	if (lw.ok && (lw.devices != prev_lw_devices || lw.new_count != prev_lw_new))
		devices_due = true;
	prev_lw_devices = lw.devices;
	prev_lw_new = lw.new_count;
}

/* ------------------------------------------------------------------ */
/* Rules                                                              */

enum { RS_OK, RS_PENDING, RS_FIRING };
static const char *const state_names[] = { "ok", "pending", "firing" };

struct rule {
	const char *id;
	int state;
	time_t since;           /* the problem started (event time) */
	time_t resolved;        /* for the cooldown */
	long hold;              /* seconds the condition must last */
	long cooldown;
	char detail[160];       /* what the problem is, for the messages */
};

enum { RU_INTERNET, RU_DEGRADED, RU_NETTYPE, RU_SIGNAL, RU_WEATHER, RU_FROST, RU_GUST, RU_RAIN, RU_MEMORY, RU_FLASH, RU_N };
static struct rule rules[RU_N] = {
	[RU_INTERNET] = { .id = "internet" },  [RU_DEGRADED] = { .id = "degraded" },
	[RU_NETTYPE] = { .id = "network_type" }, [RU_SIGNAL] = { .id = "signal" },
	[RU_WEATHER] = { .id = "weather_silent" }, [RU_FROST] = { .id = "frost" },
	[RU_GUST] = { .id = "gust" }, [RU_RAIN] = { .id = "rain" }, [RU_MEMORY] = { .id = "low_memory" },
	[RU_FLASH] = { .id = "low_flash" },
};

/* Messages for each rule's transitions */
static void fire_msg(int r, time_t now);
static void resolve_msg(int r, time_t now);

/* Advance a rule: bad = the condition holds now; t = when it started (if bad) */
static void rule_step(int r, bool bad, time_t t, time_t now)
{
	struct rule *ru = &rules[r];

	switch (ru->state) {
	case RS_OK:
		if (!bad)
			break;
		if (ru->cooldown && ru->resolved && now - ru->resolved < ru->cooldown)
			break;
		ru->state = RS_PENDING;
		ru->since = t;
		/* fall through */
	case RS_PENDING:
		if (!bad) {
			ru->state = RS_OK;
		} else if (now - ru->since >= ru->hold) {
			ru->state = RS_FIRING;
			syslog(LOG_INFO, "rule %s firing since %ld: %s", ru->id, (long)ru->since, ru->detail);
			fire_msg(r, now);
		}
		break;
	case RS_FIRING:
		if (!bad) {
			ru->state = RS_OK;
			ru->resolved = now;
			syslog(LOG_INFO, "rule %s resolved", ru->id);
			resolve_msg(r, now);
		}
		break;
	}
}

static bool clock_ok(time_t now) { return (uint32_t)now >= MIN_VALID_TIME; }

static const char *net_name(uint32_t t)
{
	static char buf[16];

	if (t == 19 || t == 101) return "LTE";
	if (t == 0) return "no service";
	if (t >= 1 && t <= 3) return "2G";
	if ((t >= 4 && t <= 18) || (t >= 41 && t <= 46)) return "3G";
	snprintf(buf, sizeof(buf), "type %u", t);
	return buf;
}

/* Recent samples, deduplicated by time, for degraded and signal */
#define RING 32
static struct { uint32_t time, sent, lost, rtt; bool has_rtt; bool has_sig; int32_t rsrp, sinr; } ring[RING];
static unsigned ring_n, ring_head;

static void ring_add(void)
{
	unsigned last = (ring_head + RING - 1) % RING;

	if (!tr.have_sample || (ring_n && ring[last].time == tr.time))
		return;
	ring[ring_head].time = tr.time;
	ring[ring_head].sent = tr.has_ping ? tr.ping_sent : 0;
	ring[ring_head].lost = tr.has_ping ? tr.ping_lost : 0;
	ring[ring_head].has_rtt = tr.has_ping && tr.has_rtt && tr.ping_lost < tr.ping_sent;
	ring[ring_head].rtt = tr.rtt_avg;
	ring[ring_head].has_sig = tr.has_sig;
	ring[ring_head].rsrp = tr.rsrp;
	ring[ring_head].sinr = tr.sinr;
	ring_head = (ring_head + 1) % RING;
	if (ring_n < RING)
		ring_n++;
}

/* Loss (%) and average RTT over the last n samples within max_age of now.
 * Samples where every ping failed are outages (the internet rule), not
 * degradation, and are left out. */
static unsigned ring_stats(unsigned n, time_t now, long max_age, double *loss, double *rtt)
{
	unsigned i, used = 0, sent = 0, lost = 0, nrtt = 0;
	double rsum = 0;

	for (i = 0; i < ring_n && used < n; i++) {
		unsigned k = (ring_head + RING - 1 - i) % RING;

		if (now - (time_t)ring[k].time > max_age)
			break;
		if (ring[k].sent && ring[k].lost >= ring[k].sent)
			continue;
		used++;
		sent += ring[k].sent;
		lost += ring[k].lost;
		if (ring[k].has_rtt) {
			rsum += ring[k].rtt;
			nrtt++;
		}
	}
	*loss = sent ? 100.0 * lost / sent : 0;
	*rtt = nrtt ? rsum / nrtt : 0;
	return used;
}

static unsigned ring_signal(time_t now, long window, double *rsrp, double *sinr)
{
	unsigned i, n = 0;
	double a = 0, b = 0;

	for (i = 0; i < ring_n; i++) {
		unsigned k = (ring_head + RING - 1 - i) % RING;

		if (now - (time_t)ring[k].time > window)
			break;
		if (ring[k].has_sig) {
			a += ring[k].rsrp;
			b += ring[k].sinr;
			n++;
		}
	}
	*rsrp = n ? a / n : 0;
	*sinr = n ? b / n : 0;
	return n;
}

static char last_public_ip[16];
static uint32_t devices_seen_until;     /* newest first_seen already handled */
static time_t started;

static void device_label(const struct device_info *d, char *out, size_t size)
{
	if (d->name[0] && d->vendor[0])
		snprintf(out, size, "%s (%s)", d->name, d->vendor);
	else
		snprintf(out, size, "%s", d->name[0] ? d->name : d->vendor[0] ? d->vendor : "unknown");
}

/* Watched devices. lanwatch calls a device online when it was seen in the last two sweeps
 * (about 11 minutes); going offline also waits offline_minutes, so a dozing phone doesn't
 * flap. Nothing fires until lanwatch has swept twice since it started: that state is the
 * baseline (after a restart every device starts as "not seen"). */
static void check_watches(time_t now)
{
	unsigned i, j;
	char t[32], label[100];

	if (!nwatch || !lw.ok || !calls[C_LW_DEVICES].ok || lw.sweeps < 2 || !clock_ok(now))
		return;
	for (i = 0; i < nwatch; i++) {
		struct watch *w = &watches[i];
		const struct device_info *d = NULL;
		struct device_info none;
		bool online;

		for (j = 0; j < lw.ndev; j++)
			if (!strcmp(lw.dev[j].mac, w->mac))
				d = &lw.dev[j];
		if (!d) {   /* forgotten by lanwatch, or never seen */
			memset(&none, 0, sizeof(none));
			memcpy(none.mac, w->mac, sizeof(none.mac));
			d = &none;
		}
		online = d->online;
		device_label(d, label, sizeof(label));
		if (online) {
			w->away_since = 0;
			if (w->state == W_OFFLINE && w->on) {
				struct msg *m = queue_add("device", MSG_EVENT, now, 3, "green_circle");

				msg_set(m, "Device online", "%s is online at %s: %s, %s", label, when(now, t, sizeof(t)),
				        d->ip[0] ? d->ip : "no IP", w->mac);
			}
			if (w->state != W_ONLINE)
				w->since = w->state == W_UNKNOWN ? 0 : now;
			w->state = W_ONLINE;
		} else if (w->state == W_UNKNOWN) {
			w->state = W_OFFLINE;
		} else if (w->state == W_ONLINE) {
			if (!w->away_since)
				w->away_since = now;
			if (now - w->away_since >= opt_val("offline_minutes") * 60) {
				w->state = W_OFFLINE;
				w->since = now;
				w->away_since = 0;
				if (w->off) {
					struct msg *m = queue_add("device", MSG_EVENT, now, 3, "red_circle");

					if (d->last_seen)
						msg_set(m, "Device offline", "%s went offline: last seen %s, %s, %s", label,
						        when(d->last_seen, t, sizeof(t)), d->ip[0] ? d->ip : "no IP", w->mac);
					else
						msg_set(m, "Device offline", "%s went offline, %s", label, w->mac);
				}
			}
		}
	}
}

static void check_new_devices(time_t now)
{
	unsigned i, shown = 0, more = 0;
	uint32_t newest = devices_seen_until;
	bool priv = opt_on("new_device_private");
	char t[32];

	if (!calls[C_LW_DEVICES].ok || !clock_ok(now))
		return;
	if (!devices_seen_until) {   /* first list: only what appears after start counts */
		devices_seen_until = (uint32_t)started;
		for (i = 0; i < lw.ndev; i++)
			if (lw.dev[i].first_seen > devices_seen_until && lw.dev[i].first_seen < (uint32_t)started)
				devices_seen_until = lw.dev[i].first_seen;
		newest = devices_seen_until;
	}
	for (i = 0; i < lw.ndev; i++) {
		const struct device_info *d = &lw.dev[i];

		if (d->first_seen <= devices_seen_until)
			continue;
		if (d->first_seen > newest)
			newest = d->first_seen;
		if (d->private_mac && !priv)
			continue;
		if (shown < 5) {
			struct msg *m = queue_add("new_device", MSG_EVENT, d->first_seen, 3, "new");
			char label[100];

			device_label(d, label, sizeof(label));
			msg_set(m, "New device", "New device on the LAN at %s: %s, %s, %s",
			        when(d->first_seen, t, sizeof(t)), label, d->ip[0] ? d->ip : "no IP", d->mac);
			shown++;
		} else {
			more++;
		}
	}
	if (more) {
		struct msg *m = queue_add("new_device", MSG_EVENT, now, 3, "new");

		msg_set(m, "New devices", "%u more new device%s on the LAN (see the device list)", more, more == 1 ? "" : "s");
	}
	devices_seen_until = newest;
}

static bool hyst(bool active, bool trip, bool clear)
{
	return active ? !clear : trip;
}

static void evaluate(time_t now)
{
	char a[32], b[32];
	bool fresh = tr.have_sample && now - (time_t)tr.time < 3 * (time_t)cfg_interval;
	double loss, rtt;

	ring_add();

	/* internet */
	if (opt_on("internet")) {
		struct rule *ru = &rules[RU_INTERNET];
		bool bad = false;
		time_t t = now;

		ru->hold = opt_val("internet_minutes") * 60;
		ru->cooldown = 0;
		if (tr.ok && tr.failures >= 3) {
			bad = true;
			snprintf(ru->detail, sizeof(ru->detail), "Huawei router not answering (the powerline or the Huawei is down)");
			if (tr.last_success)
				t = tr.last_success;
		} else if (tr.ok && fresh && tr.has_conn && tr.conn_status != 901) {
			bad = true;
			snprintf(ru->detail, sizeof(ru->detail), "LTE disconnected");
			t = tr.time;
		} else if (tr.ok && fresh && tr.has_ping && tr.ping_ok == 0) {
			bad = true;
			snprintf(ru->detail, sizeof(ru->detail), "no internet (pings failed)");
			t = tr.time;
		}
		if (tr.ok || ru->state != RS_OK)
			rule_step(RU_INTERNET, bad, ru->state == RS_OK ? t : ru->since, now);
	}

	/* degraded: needs 5 of the last 10 samples, outside an outage */
	if (opt_on("degraded") && tr.ok) {
		struct rule *ru = &rules[RU_DEGRADED];
		unsigned n = ring_stats(10, now, 15 * 60, &loss, &rtt);
		bool outage = rules[RU_INTERNET].state != RS_OK;

		ru->hold = 0;
		ru->cooldown = COOLDOWN;
		if (n >= 5 && !outage) {
			bool bad = hyst(ru->state == RS_FIRING, loss > 20 || rtt > 500, loss < 5 && rtt < 300);

			snprintf(ru->detail, sizeof(ru->detail), "%.0f%% loss, %.0f ms", loss, rtt);
			rule_step(RU_DEGRADED, bad, now, now);
		}
	}

	/* network type */
	if (opt_on("network_type") && tr.ok && fresh && tr.has_net && tr.net_type != 0) {
		struct rule *ru = &rules[RU_NETTYPE];
		bool bad = tr.net_type != 19 && tr.net_type != 101;

		ru->hold = opt_val("network_type_minutes") * 60;
		ru->cooldown = COOLDOWN;
		if (bad)
			snprintf(ru->detail, sizeof(ru->detail), "%s", net_name(tr.net_type));
		rule_step(RU_NETTYPE, bad, ru->state == RS_OK ? (time_t)tr.time : ru->since, now);
	}

	/* signal: average over signal_minutes, at least 2/3 of the samples */
	if ((opt_set("rsrp_below") || opt_set("sinr_below")) && tr.ok) {
		struct rule *ru = &rules[RU_SIGNAL];
		long win = opt_val("signal_minutes") * 60;
		double rsrp, sinr;
		unsigned n = ring_signal(now, win, &rsrp, &sinr);

		ru->hold = 0;
		ru->cooldown = COOLDOWN;
		if (n >= (unsigned)(win / cfg_interval * 2 / 3) && n > 0) {
			bool trip = (opt_set("rsrp_below") && rsrp < opt_val("rsrp_below")) ||
			            (opt_set("sinr_below") && sinr < opt_val("sinr_below"));
			bool clear = (!opt_set("rsrp_below") || rsrp >= opt_val("rsrp_below") + 2) &&
			             (!opt_set("sinr_below") || sinr >= opt_val("sinr_below") + 2);

			snprintf(ru->detail, sizeof(ru->detail), "RSRP %.0f dBm, SINR %.0f dB (%ld min average)",
			         rsrp, sinr, win / 60);
			rule_step(RU_SIGNAL, hyst(ru->state == RS_FIRING, trip, clear), now, now);
		}
	}

	/* public IP: a change from the previous non-empty value */
	if (tr.ok && tr.public_ip[0]) {
		if (opt_on("public_ip") && last_public_ip[0] && strcmp(last_public_ip, tr.public_ip)) {
			struct msg *m = queue_add("public_ip", MSG_EVENT, now, 2, "globe_with_meridians");

			msg_set(m, "Public IP", "Public IP changed: %s → %s", last_public_ip, tr.public_ip);
		}
		snprintf(last_public_ip, sizeof(last_public_ip), "%s", tr.public_ip);
	}

	/* new devices */
	if (opt_on("new_device") && lw.ok)
		check_new_devices(now);

	/* watched devices coming online / going offline */
	check_watches(now);

	/* weather station silent */
	if (opt_set("weather_silent_minutes") && opt_val("weather_silent_minutes") > 0 && wx.ok && wx.time && clock_ok(now)) {
		struct rule *ru = &rules[RU_WEATHER];
		long limit = opt_val("weather_silent_minutes") * 60;

		ru->hold = 0;
		ru->cooldown = COOLDOWN;
		snprintf(ru->detail, sizeof(ru->detail), "last upload %s", when(wx.time, a, sizeof(a)));
		rule_step(RU_WEATHER, now - (time_t)wx.time > limit, wx.time, now);
	}

	/* weather thresholds: hysteresis of one unit, 1 h cooldown, no resolution message */
	if (wx.ok && now - (time_t)wx.time < 30 * 60) {
		struct { int r; const char *opt; bool has; int32_t v; bool below; } th[] = {
			{ RU_FROST, "frost_below", wx.has_temp, wx.temp, true },
			{ RU_GUST, "gust_above", wx.has_gust, wx.gust, false },
			{ RU_RAIN, "rain_above", wx.has_rain, wx.rain_rate, false },
		};
		unsigned i;

		for (i = 0; i < 3; i++) {
			struct rule *ru = &rules[th[i].r];
			long lim = opt_val(th[i].opt);
			bool trip, clear;

			if (!opt_set(th[i].opt) || !th[i].has)
				continue;
			trip = th[i].below ? th[i].v <= lim : th[i].v >= lim;
			clear = th[i].below ? th[i].v > lim + 1 : th[i].v < lim - 1;
			ru->hold = 0;
			ru->cooldown = 3600;
			if (th[i].r == RU_FROST)
				snprintf(ru->detail, sizeof(ru->detail), "Frost warning: %.1f °C outside", th[i].v / 10.0);
			else if (th[i].r == RU_GUST)
				snprintf(ru->detail, sizeof(ru->detail), "Strong wind: gusts of %.0f km/h", th[i].v * 0.36);
			else
				snprintf(ru->detail, sizeof(ru->detail), "Heavy rain: %.1f mm/h", th[i].v / 10.0);
			rule_step(th[i].r, hyst(ru->state == RS_FIRING, trip, clear), wx.time, now);
		}
	}

	/* low memory */
	if (opt_set("low_memory_kb") && opt_val("low_memory_kb") > 0 && mem_available_kb >= 0) {
		struct rule *ru = &rules[RU_MEMORY];

		ru->hold = opt_val("low_memory_minutes") * 60;
		ru->cooldown = COOLDOWN;
		snprintf(ru->detail, sizeof(ru->detail), "%.1f MB available", mem_available_kb / 1024.0);
		rule_step(RU_MEMORY, mem_available_kb < opt_val("low_memory_kb"), now, now);
	}

	/* low flash: it fills in jumps (installs, copies), so a short hold; clears 50% above */
	if (opt_set("low_flash_kb") && opt_val("low_flash_kb") > 0 && flash_free_kb >= 0) {
		struct rule *ru = &rules[RU_FLASH];
		long lim = opt_val("low_flash_kb");

		ru->hold = 2 * 60;
		ru->cooldown = COOLDOWN;
		snprintf(ru->detail, sizeof(ru->detail), "%ld KB free of %.1f MB", flash_free_kb, flash_total_kb / 1024.0);
		rule_step(RU_FLASH, hyst(ru->state == RS_FIRING, flash_free_kb < lim, flash_free_kb >= lim + lim / 2), now, now);
	}
	(void)b;
}

static void fire_msg(int r, time_t now)
{
	struct rule *ru = &rules[r];
	struct msg *m;
	char t[32];

	(void)now;
	switch (r) {
	case RU_INTERNET:
		m = queue_add(ru->id, MSG_PROBLEM, ru->since, 4, "warning");
		m->start = ru->since;
		msg_set(m, "Internet down", "Internet down since %s: %s", when(ru->since, t, sizeof(t)), ru->detail);
		break;
	case RU_DEGRADED:
		m = queue_add(ru->id, MSG_PROBLEM, now, 3, "warning");
		m->start = ru->since;
		msg_set(m, "Internet degraded", "Internet degraded: %s", ru->detail);
		break;
	case RU_NETTYPE:
		m = queue_add(ru->id, MSG_PROBLEM, ru->since, 3, "warning");
		m->start = ru->since;
		msg_set(m, "Network type", "Dropped to %s since %s", ru->detail, when(ru->since, t, sizeof(t)));
		break;
	case RU_SIGNAL:
		m = queue_add(ru->id, MSG_PROBLEM, now, 3, "warning");
		m->start = ru->since;
		msg_set(m, "Weak signal", "Weak LTE signal: %s", ru->detail);
		break;
	case RU_WEATHER:
		m = queue_add(ru->id, MSG_PROBLEM, ru->since, 3, "warning");
		m->start = ru->since;
		msg_set(m, "Weather station", "Weather station silent since %s", when(ru->since, t, sizeof(t)));
		break;
	case RU_FROST: case RU_GUST: case RU_RAIN:
		m = queue_add(ru->id, MSG_EVENT, now, 4, "cloud");
		msg_set(m, "Weather", "%s", ru->detail);
		break;
	case RU_MEMORY:
		m = queue_add(ru->id, MSG_PROBLEM, ru->since, 4, "warning");
		m->start = ru->since;
		msg_set(m, "Low memory", "Router low on memory: %s", ru->detail);
		break;
	case RU_FLASH:
		m = queue_add(ru->id, MSG_PROBLEM, ru->since, 4, "warning");
		m->start = ru->since;
		msg_set(m, "Flash nearly full", "Router flash nearly full: %s. Settings may fail to save.", ru->detail);
		break;
	}
}

static void resolve_msg(int r, time_t now)
{
	struct rule *ru = &rules[r];
	struct msg *pending = queue_find_problem(ru->id), *m;
	char t1[32], t2[32], d[32];
	time_t start = pending ? pending->start : ru->since;

	if (r == RU_FROST || r == RU_GUST || r == RU_RAIN)
		return;
	/* the problem message is still unsent: one combined message instead */
	if (pending)
		queue_remove(pending - queue);
	m = queue_add(ru->id, MSG_RESOLVED, now, r == RU_INTERNET ? 3 : 2, "white_check_mark");
	switch (r) {
	case RU_INTERNET:
		msg_set(m, "Internet back", "Internet back. Down %s–%s (%s): %s", when(start, t1, sizeof(t1)),
		        when(now, t2, sizeof(t2)), duration(now - start, d, sizeof(d)), ru->detail);
		send_retry_now();
		break;
	case RU_DEGRADED:
		msg_set(m, "Internet normal", pending ? "Internet was degraded %s–%s (%s), now normal" :
		        "Internet normal again%s%s%s", pending ? when(start, t1, sizeof(t1)) : "",
		        pending ? when(now, t2, sizeof(t2)) : "", pending ? duration(now - start, d, sizeof(d)) : "");
		break;
	case RU_NETTYPE:
		msg_set(m, "Back on LTE", "Back on LTE%s%s%s%s", pending ? " (was on " : "", pending ? ru->detail : "",
		        pending ? " since " : "", pending ? when(start, t1, sizeof(t1)) : "");
		if (pending)
			strncat(m->body, ")", sizeof(m->body) - strlen(m->body) - 1);
		break;
	case RU_SIGNAL:
		msg_set(m, "Signal normal", "LTE signal normal again");
		break;
	case RU_WEATHER:
		msg_set(m, "Weather station", pending ? "Weather station was silent %s–%s (%s), uploading again" :
		        "Weather station back%s%s%s", pending ? when(start, t1, sizeof(t1)) : "",
		        pending ? when(now, t2, sizeof(t2)) : "", pending ? duration(now - start, d, sizeof(d)) : "");
		break;
	case RU_MEMORY:
		msg_set(m, "Memory", "Router memory back to normal (%s)", ru->detail);
		break;
	case RU_FLASH:
		msg_set(m, "Flash", "Router flash space back to normal (%s)", ru->detail);
		break;
	}
}

/* ------------------------------------------------------------------ */
/* ubus object "alertd" (no anonymous ACL: root and admin sessions)   */

static struct blob_buf b;

static int m_status(struct ubus_context *ctx, struct ubus_object *obj, struct ubus_request_data *req,
                    const char *method, struct blob_attr *msg)
{
	void *t, *a;
	unsigned i;
	char tp[8];

	(void)obj; (void)method; (void)msg;
	blob_buf_init(&b, 0);
	blobmsg_add_string(&b, "server", cfg_server);
	snprintf(tp, sizeof(tp), "%.4s…", cfg_topic);
	blobmsg_add_string(&b, "topic", tp);
	blobmsg_add_u8(&b, "token", cfg_token != NULL);
	blobmsg_add_u32(&b, "interval", cfg_interval);
	blobmsg_add_u32(&b, "now", (uint32_t)time(NULL));
	a = blobmsg_open_array(&b, "rules");
	for (i = 0; i < RU_N; i++) {
		t = blobmsg_open_table(&b, NULL);
		blobmsg_add_string(&b, "id", rules[i].id);
		blobmsg_add_string(&b, "state", state_names[rules[i].state]);
		if (rules[i].state != RS_OK) {
			blobmsg_add_u32(&b, "since", (uint32_t)rules[i].since);
			blobmsg_add_string(&b, "detail", rules[i].detail);
		}
		if (rules[i].resolved)
			blobmsg_add_u32(&b, "resolved", (uint32_t)rules[i].resolved);
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, a);
	t = blobmsg_open_table(&b, "sources");
	blobmsg_add_u8(&b, "huawei.traffic", tr.ok);
	blobmsg_add_u8(&b, "lanwatch", lw.ok);
	blobmsg_add_u8(&b, "weather", wx.ok);
	blobmsg_close_table(&b, t);
	a = blobmsg_open_array(&b, "watch");
	for (i = 0; i < nwatch; i++) {
		static const char *const wn[] = { "unknown", "online", "offline" };

		t = blobmsg_open_table(&b, NULL);
		blobmsg_add_string(&b, "mac", watches[i].mac);
		blobmsg_add_u8(&b, "online_alert", watches[i].on);
		blobmsg_add_u8(&b, "offline_alert", watches[i].off);
		blobmsg_add_string(&b, "state", wn[watches[i].state]);
		if (watches[i].since)
			blobmsg_add_u32(&b, "since", (uint32_t)watches[i].since);
		if (watches[i].away_since)
			blobmsg_add_u32(&b, "away_since", (uint32_t)watches[i].away_since);
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, a);
	a = blobmsg_open_array(&b, "queue");
	for (i = 0; i < queued; i++) {
		t = blobmsg_open_table(&b, NULL);
		blobmsg_add_string(&b, "key", queue[i].key);
		blobmsg_add_u32(&b, "time", (uint32_t)queue[i].time);
		blobmsg_add_string(&b, "title", queue[i].title);
		blobmsg_add_u8(&b, "sending", (int)i == sending);
		blobmsg_close_table(&b, t);
	}
	blobmsg_close_array(&b, a);
	if (dropped)
		blobmsg_add_u32(&b, "dropped", dropped);
	blobmsg_add_u32(&b, "sends_ok", sends_ok);
	blobmsg_add_u32(&b, "sends_failed", sends_failed);
	if (last_send_time) {
		blobmsg_add_u32(&b, "last_send", (uint32_t)last_send_time);
		blobmsg_add_string(&b, "last_result", last_send_result);
	}
	if (retry_delay)
		blobmsg_add_u32(&b, "retry_delay", retry_delay);
	return ubus_send_reply(ctx, req, b.head);
}

enum { S_TITLE, S_MESSAGE, S_PRIORITY, __S_MAX };
static const struct blobmsg_policy send_policy[__S_MAX] = {
	[S_TITLE] = { .name = "title", .type = BLOBMSG_TYPE_STRING },
	[S_MESSAGE] = { .name = "message", .type = BLOBMSG_TYPE_STRING },
	[S_PRIORITY] = { .name = "priority", .type = BLOBMSG_TYPE_INT32 },
};

static int m_send(struct ubus_context *ctx, struct ubus_object *obj, struct ubus_request_data *req,
                  const char *method, struct blob_attr *msg)
{
	struct blob_attr *tb[__S_MAX];
	char title[TITLE_MAX], text[BODY_MAX];
	int prio = 3;
	struct msg *m;

	(void)ctx; (void)obj; (void)req; (void)method;
	blobmsg_parse(send_policy, __S_MAX, tb, blob_data(msg), blob_len(msg));
	if (!tb[S_MESSAGE] || !*blobmsg_get_string(tb[S_MESSAGE]))
		return UBUS_STATUS_INVALID_ARGUMENT;
	if (tb[S_PRIORITY]) {
		prio = (int)blobmsg_get_u32(tb[S_PRIORITY]);
		if (prio < 1 || prio > 5)
			return UBUS_STATUS_INVALID_ARGUMENT;
	}
	clean_text(title, sizeof(title) - 16, tb[S_TITLE] ? blobmsg_get_string(tb[S_TITLE]) : "Message");
	clean_text(text, sizeof(text), blobmsg_get_string(tb[S_MESSAGE]));
	m = queue_add("send", MSG_EVENT, time(NULL), prio, NULL);
	msg_set(m, title, "%s", text);
	return 0;
}

static int m_test(struct ubus_context *ctx, struct ubus_object *obj, struct ubus_request_data *req,
                  const char *method, struct blob_attr *msg)
{
	char t[32];
	struct msg *m;

	(void)ctx; (void)obj; (void)req; (void)method; (void)msg;
	m = queue_add("test", MSG_EVENT, time(NULL), 3, "bell");
	msg_set(m, "Test", "Test notification from alertd, %s", when(time(NULL), t, sizeof(t)));
	return 0;
}

static const struct ubus_method methods[] = {
	UBUS_METHOD_NOARG("status", m_status),
	UBUS_METHOD("send", m_send, send_policy),
	UBUS_METHOD_NOARG("test", m_test),
};
static struct ubus_object_type obj_type = UBUS_OBJECT_TYPE("alertd", methods);
static struct ubus_object ubus_obj = {
	.name = "alertd", .type = &obj_type, .methods = methods, .n_methods = ARRAY_SIZE(methods),
};

static void ubus_connected(struct ubus_context *ctx)
{
	int ret = ubus_add_object(ctx, &ubus_obj);

	if (ret)
		syslog(LOG_ERR, "ubus_add_object: %s", ubus_strerror(ret));
	memset(obj_id, 0, sizeof(obj_id));
	ubus_up = true;
	uloop_timeout_set(&poll_timer, 2000);
}

/* ------------------------------------------------------------------ */

static char *take_env(const char *name)
{
	char *v = getenv(name), *copy;

	if (!v || !*v)
		return NULL;
	copy = strdup(v);
	memset(v, 0, strlen(v));   /* out of /proc/<pid>/environ */
	unsetenv(name);
	return copy;
}

static void usage(void)
{
	unsigned i;

	fprintf(stderr,
		"usage: alertd [-s server] [-c ca_file] [-i interval] [-p prefix] [-o name=value]... [-u ubus_socket]\n"
		"  environment: ALERTD_TOPIC (required), ALERTD_TOKEN (optional)\n"
		"  -o options (empty value = off):");
	for (i = 0; i < sizeof(opts) / sizeof(opts[0]); i++)
		fprintf(stderr, "%s %s", i % 6 ? "" : "\n   ", opts[i].name);
	fputc('\n', stderr);
	exit(2);
}

int main(int argc, char **argv)
{
	const char *sock = NULL;
	long up;
	int opt;

	while ((opt = getopt(argc, argv, "s:c:i:p:o:u:h")) != -1) {
		switch (opt) {
		case 's': cfg_server = optarg; break;
		case 'c': cfg_ca_file = *optarg ? optarg : NULL; break;
		case 'i': cfg_interval = (unsigned)atoi(optarg); break;
		case 'p': cfg_prefix = optarg; break;
		case 'o':
			if (!opt_parse(optarg)) {
				fprintf(stderr, "alertd: bad option %s\n", optarg);
				return 2;
			}
			break;
		case 'u': sock = optarg; break;
		default: usage();
		}
	}
	if (optind != argc || cfg_interval < 10 || cfg_interval > 3600)
		usage();
	cfg_topic = take_env("ALERTD_TOPIC");
	cfg_token = take_env("ALERTD_TOKEN");
	if (!cfg_topic) {
		fprintf(stderr, "alertd: no topic (ALERTD_TOPIC)\n");
		return 2;
	}
	if (!parse_server(cfg_server)) {
		fprintf(stderr, "alertd: bad server URL %s\n", cfg_server);
		return 2;
	}

	openlog("alertd", LOG_PID | LOG_PERROR, LOG_DAEMON);
	signal(SIGPIPE, SIG_IGN);
	uloop_init();
	started = time(NULL);
	send_timer.cb = send_next;
	poll_timer.cb = poll_start;

	up = read_uptime();
	if (opt_on("boot") && up >= 0 && up < 600) {
		struct msg *m = queue_add("boot", MSG_EVENT, started - up, 3, "arrows_counterclockwise");
		char t[32], d[32];

		msg_set(m, "Restarted", "Router restarted at %s (up %s)",
		        when(started - up, t, sizeof(t)), duration(up, d, sizeof(d)));
	}

	conn.path = sock;
	conn.cb = ubus_connected;
	ubus_auto_connect(&conn);
	syslog(LOG_INFO, "sending to %s%s, checking every %u s", cfg_server, cfg_token ? " with a token" : "", cfg_interval);
	uloop_run();
	if (send_proc.pending)
		kill(send_proc.pid, SIGKILL);
	uloop_done();
	return 0;
}
