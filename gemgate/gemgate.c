/*
 * gemgate: a Gemini-to-HTTP gateway, as a CGI program for uhttpd.
 *
 *   GET /cgi-bin/gemini?url=<percent-encoded gemini:// URL>[&trust=<sha256 hex>]
 *
 * It makes one Gemini request (TLS 1.2 with SNI, port 1965 unless the URL says
 * otherwise) and passes the answer on:
 *   - Gemini's status and meta go into HTTP headers (X-Gemini-Status, and
 *     X-Gemini-Meta percent-encoded like encodeURIComponent); the HTTP status
 *     is 200 whenever the Gemini server answered, whatever its status;
 *   - for 2x answers the body is streamed through unbuffered, with the meta as
 *     Content-Type;
 *   - gateway failures (bad URL, DNS, connection, TLS, certificate change...)
 *     come back as HTTP 4xx/5xx with X-Gateway-Error naming the problem.
 *
 * Certificates: trust on first use, as most Gemini clients do. The SHA-256 of
 * a host's certificate is stored in KNOWN_HOSTS the first time it's seen; a
 * different certificate later is refused (X-Gateway-Error: cert-changed) unless
 * the request carries trust=<the new certificate's fingerprint>, which replaces
 * the stored one. CA signatures, names and dates aren't checked.
 *
 * Safety: only gemini:// URLs, no user info, at most 1024 bytes; hosts that
 * resolve to loopback, private, link-local, CGNAT or multicast addresses are
 * refused, so the gateway can't be used to reach the LAN. Answers carry
 * "Content-Security-Policy: sandbox", so a remote HTML file opened through the
 * gateway can't run scripts on the router's site.
 *
 * Client certificates ("identities"): a request whose URL falls under a bound
 * scope (host:port/path prefix, longest wins) is made with that identity's
 * certificate, a self-signed P-256 certificate made here. Identities and
 * bindings are managed with ?action=... (see README.md). Like the rest of the
 * gateway, there's no login: any LAN device may use and change them.
 *
 * TLS is BearSSL, linked statically; nothing else beyond uClibc.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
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
#include <dirent.h>
#include <sys/stat.h>

#include "bearssl.h"

#ifndef KNOWN_DIR
#define KNOWN_DIR        "/srv/gemgate"
#endif
#define KNOWN_HOSTS      KNOWN_DIR "/known_hosts"
#define ID_DIR           KNOWN_DIR "/identities"
#define BINDINGS         ID_DIR "/bindings"
#define ID_NAME_MAX      32
#define SCOPE_MAX        (HOST_MAX + 7 + URL_MAX)
#define URL_MAX          1024
#define HOST_MAX         255
#define CONNECT_TIMEOUT  10    /* s */
#define IO_TIMEOUT       20    /* s, per read or write */
#define HEADER_MAX       (2 + 1 + 1024 + 2)

static int allow_private;      /* tests only: GEMGATE_ALLOW_PRIVATE=1 */
static int cors = 1;           /* Access-Control-Allow-Origin: * (not for identity management) */

/* ------------------------------------------------------------------ */
/* Output helpers                                                     */

static void common_headers(void)
{
	if (cors)
		fputs("Access-Control-Allow-Origin: *\r\n"
		      "Access-Control-Expose-Headers: X-Gemini-Status, X-Gemini-Meta, X-Gemini-Cert, "
		      "X-Gemini-Cert-Status, X-Gemini-Cert-Known, X-Gemini-Identity, "
		      "X-Gateway-Error, X-Gateway-Detail\r\n", stdout);
	fputs("Cache-Control: no-store\r\n"
	      "Content-Security-Policy: sandbox\r\n"
	      "X-Content-Type-Options: nosniff\r\n", stdout);
}

/* A gateway failure: HTTP status, short code and a human-readable message. */
static void fail(int http, const char *code, const char *extra_hdrs, const char *fmt, ...)
	__attribute__((format(printf, 4, 5), noreturn));
static void fail(int http, const char *code, const char *extra_hdrs, const char *fmt, ...)
{
	static const struct { int n; const char *t; } names[] = {
		{400, "Bad Request"}, {403, "Forbidden"}, {404, "Not Found"}, {405, "Method Not Allowed"},
		{409, "Conflict"}, {500, "Internal Server Error"}, {502, "Bad Gateway"}, {504, "Gateway Timeout"} };
	const char *t = "Error";
	va_list ap;
	unsigned i;

	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
		if (names[i].n == http)
			t = names[i].t;
	printf("Status: %d %s\r\n", http, t);
	common_headers();
	printf("X-Gateway-Error: %s\r\n", code);
	if (extra_hdrs)
		fputs(extra_hdrs, stdout);
	fputs("Content-Type: text/plain; charset=utf-8\r\n\r\n", stdout);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	fflush(stdout);
	exit(0);
}

/* Percent-encode like JavaScript's encodeURIComponent. */
static void put_encoded(const char *s)
{
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;

		if (isalnum(c) || strchr("-_.!~*'()", c))
			putchar(c);
		else
			printf("%%%02X", c);
	}
}

static void hex(const unsigned char *b, size_t n, char *out)
{
	size_t i;

	for (i = 0; i < n; i++)
		sprintf(out + 2 * i, "%02x", b[i]);
}

/* ------------------------------------------------------------------ */
/* Query string                                                       */

static int unhex(int c)
{
	return isdigit(c) ? c - '0' : isxdigit(c) ? (tolower(c) - 'a' + 10) : -1;
}

/* Value of name=... in the query string, percent-decoded ('+' stays '+':
 * clients encode with encodeURIComponent). NULL if absent or malformed. */
static char *query_param(const char *qs, const char *name)
{
	size_t nl = strlen(name);
	const char *p = qs;

	while (p && *p) {
		const char *amp = strchr(p, '&'), *end = amp ? amp : p + strlen(p);

		if ((size_t)(end - p) > nl && !strncmp(p, name, nl) && p[nl] == '=') {
			const char *v = p + nl + 1;
			char *out = malloc(end - v + 1), *o = out;

			if (!out)
				return NULL;
			while (v < end) {
				if (*v == '%') {
					int a, b;

					if (end - v < 3 || (a = unhex(v[1])) < 0 || (b = unhex(v[2])) < 0 || (!a && !b)) {
						free(out);
						return NULL;
					}
					*o++ = (char)(a << 4 | b);
					v += 3;
				} else {
					*o++ = *v++;
				}
			}
			*o = 0;
			return out;
		}
		p = amp ? amp + 1 : NULL;
	}
	return NULL;
}

/* ------------------------------------------------------------------ */
/* URL                                                                */

struct gurl {
	char request[URL_MAX + 1];   /* what's sent: the URL without fragment */
	char host[HOST_MAX + 1];     /* lower case */
	char port[6];
};

static void parse_url(const char *in, struct gurl *u)
{
	const char *h, *p, *hend, *frag;
	size_t n, hl;

	frag = strchr(in, '#');
	n = frag ? (size_t)(frag - in) : strlen(in);
	if (n > URL_MAX)
		fail(400, "bad-url", NULL, "The URL is longer than 1024 bytes.");
	if (n < 10 || strncasecmp(in, "gemini://", 9))
		fail(400, "bad-url", NULL, "Only gemini:// URLs can be fetched.");
	for (p = in; p < in + n; p++)
		if ((unsigned char)*p <= 0x20 || *p == 0x7f)
			fail(400, "bad-url", NULL, "The URL contains spaces or control characters.");
	memcpy(u->request, in, n);
	u->request[n] = 0;
	memcpy(u->request, "gemini://", 9);   /* scheme in lower case */

	h = u->request + 9;
	hend = h + strcspn(h, "/?");
	if (memchr(h, '@', hend - h))
		fail(400, "bad-url", NULL, "URLs with user information aren't allowed.");
	if (*h == '[')
		fail(400, "bad-url", NULL, "IPv6 addresses aren't supported (the router has no IPv6).");
	p = memchr(h, ':', hend - h);
	hl = (p ? p : hend) - h;
	if (!hl || hl > HOST_MAX)
		fail(400, "bad-url", NULL, "The URL has no valid host name.");
	for (n = 0; n < hl; n++) {
		unsigned char c = (unsigned char)h[n];

		if (!isalnum(c) && c != '-' && c != '.')
			fail(400, "bad-url", NULL, "Host names must be plain ASCII (internationalised names aren't supported).");
		u->host[n] = (char)tolower(c);
	}
	u->host[hl] = 0;
	strcpy(u->port, "1965");
	if (p) {
		size_t pl = hend - p - 1;
		long v;
		char *e;

		if (!pl || pl > 5)
			fail(400, "bad-url", NULL, "The URL has an invalid port.");
		memcpy(u->port, p + 1, pl);
		u->port[pl] = 0;
		v = strtol(u->port, &e, 10);
		if (*e || v < 1 || v > 65535)
			fail(400, "bad-url", NULL, "The URL has an invalid port.");
	}
}

/* ------------------------------------------------------------------ */
/* Network                                                            */

static int private_addr(const struct in_addr *a)
{
	uint32_t ip = ntohl(a->s_addr);

	return (ip >> 24) == 0 || (ip >> 24) == 10 || (ip >> 24) == 127 ||
	       (ip >> 16) == 0xa9fe ||                 /* 169.254/16 */
	       (ip >> 20) == 0xac1 ||                  /* 172.16/12 */
	       (ip >> 16) == 0xc0a8 ||                 /* 192.168/16 */
	       (ip >> 22) == (100u << 2 | 1) ||        /* 100.64/10 */
	       (ip >> 28) >= 0xe;                      /* multicast, reserved, broadcast */
}

static int connect_host(const struct gurl *u)
{
	struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res, *r;
	struct timeval tv = { IO_TIMEOUT, 0 };
	int fd = -1, err, blocked = 0, timed_out = 0;

	if ((err = getaddrinfo(u->host, u->port, &hints, &res)))
		fail(502, "dns", NULL, "Couldn't resolve %s: %s.", u->host, gai_strerror(err));
	for (r = res; r && fd < 0; r = r->ai_next) {
		struct pollfd pfd;
		socklen_t l = sizeof(err);

		if (!allow_private && private_addr(&((struct sockaddr_in *)r->ai_addr)->sin_addr)) {
			blocked = 1;
			continue;
		}
		fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		if (fd < 0)
			continue;
		fcntl(fd, F_SETFL, O_NONBLOCK);
		if (connect(fd, r->ai_addr, r->ai_addrlen) < 0 && errno != EINPROGRESS) {
			close(fd);
			fd = -1;
			continue;
		}
		pfd.fd = fd;
		pfd.events = POLLOUT;
		if (poll(&pfd, 1, CONNECT_TIMEOUT * 1000) != 1) {
			timed_out = 1;
			close(fd);
			fd = -1;
			continue;
		}
		if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l) < 0 || err) {
			close(fd);
			fd = -1;
			continue;
		}
		fcntl(fd, F_SETFL, 0);
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	}
	freeaddrinfo(res);
	if (fd < 0 && blocked)
		fail(403, "blocked-address", NULL, "%s resolves to a local or private address, which the gateway doesn't fetch.", u->host);
	if (fd < 0 && timed_out)
		fail(504, "timeout", NULL, "%s:%s didn't accept a connection within %d s.", u->host, u->port, CONNECT_TIMEOUT);
	if (fd < 0)
		fail(502, "connect", NULL, "Couldn't connect to %s:%s.", u->host, u->port);
	return fd;
}

static int timed_out;

static int sock_read(void *ctx, unsigned char *buf, size_t len)
{
	for (;;) {
		ssize_t n = read(*(int *)ctx, buf, len);

		if (n > 0)
			return (int)n;
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			timed_out = 1;
		return -1;
	}
}

static int sock_write(void *ctx, const unsigned char *buf, size_t len)
{
	for (;;) {
		ssize_t n = write(*(int *)ctx, buf, len);

		if (n > 0)
			return (int)n;
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			timed_out = 1;
		return -1;
	}
}

/* ------------------------------------------------------------------ */
/* Trust on first use: certificate fingerprints in KNOWN_HOSTS         */
/* Lines: "host:port <sha256 hex> <unix time first seen>"              */

enum { CERT_NEW, CERT_KNOWN, CERT_REPLACED, CERT_CHANGED };
static const char *const cert_status_names[] = { "new", "known", "replaced", "changed" };

static int known_lookup(const char *key, char *fp_out)
{
	FILE *f = fopen(KNOWN_HOSTS, "r");
	char line[512], k[300], fp[65];
	int found = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "%299s %64s", k, fp) == 2 && !strcmp(k, key)) {
			strcpy(fp_out, fp);
			found = 1;
		}
	fclose(f);
	return found;
}

/* Add or replace the entry for key. Small file, rewritten whole and renamed. */
static void known_store(const char *key, const char *fp)
{
	char tmp[] = KNOWN_HOSTS ".XXXXXX", line[512], k[300];
	FILE *in, *out;
	int fd;

	mkdir("/srv", 0755);
	mkdir(KNOWN_DIR, 0755);
	if ((fd = mkstemp(tmp)) < 0 || !(out = fdopen(fd, "w"))) {
		syslog(LOG_WARNING, "can't write %s: %s", KNOWN_HOSTS, strerror(errno));
		return;
	}
	if ((in = fopen(KNOWN_HOSTS, "r"))) {
		while (fgets(line, sizeof(line), in))
			if (sscanf(line, "%299s", k) != 1 || strcmp(k, key))
				fputs(line, out);
		fclose(in);
	}
	fprintf(out, "%s %s %ld\n", key, fp, (long)time(NULL));
	if (fflush(out) || fsync(fd) || fclose(out) || rename(tmp, KNOWN_HOSTS)) {
		syslog(LOG_WARNING, "can't update %s: %s", KNOWN_HOSTS, strerror(errno));
		unlink(tmp);
	}
}

/* A BearSSL X.509 engine that accepts any chain, keeps the server's key
 * (from the first certificate) and checks that certificate's fingerprint. */
struct tofu {
	const br_x509_class *vtable;
	br_x509_decoder_context dec;
	br_sha256_context sha;
	int ncerts, in_first, decode_err;
	unsigned char hash[32];
	const char *key;          /* "host:port" */
	const char *trust;        /* trust=<hex> from the request, or NULL */
	int status;               /* CERT_* */
	char fp[65], known_fp[65];
};

static void dn_ignore(void *ctx, const void *buf, size_t len) { (void)ctx; (void)buf; (void)len; }

static void tofu_start_chain(const br_x509_class **ctx, const char *server_name)
{
	struct tofu *t = (struct tofu *)ctx;

	(void)server_name;
	t->ncerts = 0;
	t->decode_err = 0;
}

static void tofu_start_cert(const br_x509_class **ctx, uint32_t length)
{
	struct tofu *t = (struct tofu *)ctx;

	(void)length;
	t->in_first = t->ncerts++ == 0;
	if (t->in_first) {
		br_x509_decoder_init(&t->dec, dn_ignore, NULL);
		br_sha256_init(&t->sha);
	}
}

static void tofu_append(const br_x509_class **ctx, const unsigned char *buf, size_t len)
{
	struct tofu *t = (struct tofu *)ctx;

	if (t->in_first) {
		br_x509_decoder_push(&t->dec, buf, len);
		br_sha256_update(&t->sha, buf, len);
	}
}

static void tofu_end_cert(const br_x509_class **ctx)
{
	struct tofu *t = (struct tofu *)ctx;

	if (!t->in_first)
		return;
	t->in_first = 0;
	br_sha256_out(&t->sha, t->hash);
	if (br_x509_decoder_last_error(&t->dec))
		t->decode_err = br_x509_decoder_last_error(&t->dec);
}

static unsigned tofu_end_chain(const br_x509_class **ctx)
{
	struct tofu *t = (struct tofu *)ctx;

	if (!t->ncerts)
		return BR_ERR_X509_EMPTY_CHAIN;
	if (t->decode_err)
		return t->decode_err;
	if (!br_x509_decoder_get_pkey(&t->dec))
		return BR_ERR_X509_UNSUPPORTED;
	hex(t->hash, 32, t->fp);
	if (!known_lookup(t->key, t->known_fp)) {
		t->status = CERT_NEW;
		known_store(t->key, t->fp);
	} else if (!strcmp(t->known_fp, t->fp)) {
		t->status = CERT_KNOWN;
	} else if (t->trust && !strcasecmp(t->trust, t->fp)) {
		t->status = CERT_REPLACED;
		known_store(t->key, t->fp);
		syslog(LOG_NOTICE, "%s: certificate replaced on request (was %s, now %s)", t->key, t->known_fp, t->fp);
	} else {
		t->status = CERT_CHANGED;
		return BR_ERR_X509_NOT_TRUSTED;
	}
	return 0;
}

static const br_x509_pkey *tofu_get_pkey(const br_x509_class *const *ctx, unsigned *usages)
{
	struct tofu *t = (struct tofu *)ctx;

	if (usages)
		*usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN;
	return br_x509_decoder_get_pkey(&t->dec);
}

static const br_x509_class tofu_vtable = {
	sizeof(struct tofu), tofu_start_chain, tofu_start_cert, tofu_append,
	tofu_end_cert, tofu_end_chain, tofu_get_pkey
};

/* ------------------------------------------------------------------ */
/* Identities: ID_DIR/<name>.key (P-256 private scalar, 32 bytes, 0600)  */
/* and <name>.crt (self-signed DER certificate). BINDINGS has lines     */
/* "host:port/path-prefix name".                                       */

static int valid_name(const char *n)
{
	size_t i, l = strlen(n);

	if (!l || l > ID_NAME_MAX || n[0] == '.')
		return 0;
	for (i = 0; i < l; i++)
		if (!isalnum((unsigned char)n[i]) && !strchr("-_.", n[i]))
			return 0;
	return 1;
}

static void id_path(char *out, size_t sz, const char *name, const char *ext)
{
	snprintf(out, sz, "%s/%s.%s", ID_DIR, name, ext);
}

/* "host:port/path" from a parsed URL, without the query; "/" if no path. */
static void url_scope(const struct gurl *u, char *out)
{
	const char *h = u->request + 9, *path = h + strcspn(h, "/?");
	int pl = (int)strcspn(path, "?");

	snprintf(out, SCOPE_MAX + 1, "%s:%s%.*s%s", u->host, u->port, pl, path, pl ? "" : "/");
}

static int write_file(const char *path, const void *data, size_t len, mode_t mode)
{
	char tmp[300];
	int fd, ok;

	snprintf(tmp, sizeof(tmp), "%s.XXXXXX", path);
	if ((fd = mkstemp(tmp)) < 0)
		return 0;
	fchmod(fd, mode);
	ok = write(fd, data, len) == (ssize_t)len && !fsync(fd);
	ok = !close(fd) && ok && !rename(tmp, path);
	if (!ok)
		unlink(tmp);
	return ok;
}

static size_t read_file(const char *path, unsigned char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return 0;
	n = read(fd, buf, sz);
	close(fd);
	return n > 0 && (size_t)n < sz ? (size_t)n : 0;
}

/* The identity bound to the longest scope that prefixes this one. */
static int binding_lookup(const char *scope, char *name_out)
{
	FILE *f = fopen(BINDINGS, "r");
	char line[SCOPE_MAX + ID_NAME_MAX + 8], sc[SCOPE_MAX + 1], nm[ID_NAME_MAX + 1];
	size_t best = 0;

	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		size_t l;

		if (sscanf(line, "%1279s %32s", sc, nm) != 2)
			continue;
		l = strlen(sc);
		if (l > best && !strncmp(scope, sc, l)) {
			best = l;
			strcpy(name_out, nm);
		}
	}
	fclose(f);
	return best > 0;
}

/* Rewrite BINDINGS without lines for drop_scope or drop_name, then add one. */
static int bindings_update(const char *drop_scope, const char *drop_name, const char *add_scope, const char *add_name)
{
	char line[SCOPE_MAX + ID_NAME_MAX + 8], sc[SCOPE_MAX + 1], nm[ID_NAME_MAX + 1], tmp[] = BINDINGS ".XXXXXX";
	FILE *in, *out;
	int fd, ok;

	if ((fd = mkstemp(tmp)) < 0 || !(out = fdopen(fd, "w")))
		return 0;
	if ((in = fopen(BINDINGS, "r"))) {
		while (fgets(line, sizeof(line), in))
			if (sscanf(line, "%1279s %32s", sc, nm) == 2 &&
			    !(drop_scope && !strcmp(sc, drop_scope)) && !(drop_name && !strcmp(nm, drop_name)))
				fprintf(out, "%s %s\n", sc, nm);
		fclose(in);
	}
	if (add_scope)
		fprintf(out, "%s %s\n", add_scope, add_name);
	ok = !fflush(out) && !fsync(fd);
	ok = !fclose(out) && ok && !rename(tmp, BINDINGS);
	if (!ok)
		unlink(tmp);
	return ok;
}

/* DER: tag, length and content (content must not overlap out). */
static size_t der(unsigned char *out, int tag, const void *c, size_t n)
{
	size_t h = 0;

	out[h++] = (unsigned char)tag;
	if (n < 0x80) {
		out[h++] = (unsigned char)n;
	} else if (n < 0x100) {
		out[h++] = 0x81;
		out[h++] = (unsigned char)n;
	} else {
		out[h++] = 0x82;
		out[h++] = (unsigned char)(n >> 8);
		out[h++] = (unsigned char)n;
	}
	memcpy(out + h, c, n);
	return h + n;
}

static const unsigned char OID_ECDSA_SHA256[] = {   /* SEQUENCE { 1.2.840.10045.4.3.2 } */
	0x30, 0x0a, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02 };
static const unsigned char SPKI_P256[] = {          /* SEQUENCE { ecPublicKey, prime256v1 } */
	0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
	0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07 };

/* Make a P-256 key and a self-signed certificate "CN=<name>", valid from
 * yesterday until 9999. Returns the certificate's length in cert, 0 on error. */
static size_t make_identity(const char *name, unsigned char *keyout, unsigned char *cert)
{
	const br_ec_impl *ec = br_ec_get_default();
	br_hmac_drbg_context rng;
	br_prng_seeder seeder = br_prng_seeder_system(NULL);
	br_ec_private_key sk;
	br_ec_public_key pk;
	br_sha256_context sha;
	unsigned char kbuf[BR_EC_KBUF_PRIV_MAX_SIZE], pbuf[BR_EC_KBUF_PUB_MAX_SIZE];
	unsigned char serial[16], a[256], b[256], nm[128], tbs[512], body[700], hash[32], sig[80];
	size_t n, t, nml, bl;
	time_t now = time(NULL) - 86400;
	struct tm tm;
	char when[16];

	br_hmac_drbg_init(&rng, &br_sha256_vtable, NULL, 0);
	if (!seeder || !seeder(&rng.vtable))
		return 0;
	if (br_ec_keygen(&rng.vtable, ec, &sk, kbuf, BR_EC_secp256r1) != 32 ||
	    br_ec_compute_pub(ec, &pk, pbuf, &sk) != 65)
		return 0;
	memcpy(keyout, sk.x, 32);
	br_hmac_drbg_generate(&rng, serial, sizeof(serial));
	serial[0] = (serial[0] & 0x7f) | 0x40;   /* positive, no leading zero */

	/* Name: SEQUENCE { SET { SEQUENCE { id-at-commonName, UTF8String name } } } */
	n = der(a, 0x06, "\x55\x04\x03", 3);
	n += der(a + n, 0x0c, name, strlen(name));
	n = der(b, 0x30, a, n);
	n = der(a, 0x31, b, n);
	nml = der(nm, 0x30, a, n);

	t = der(tbs, 0xa0, "\x02\x01\x02", 3);                  /* version 3 */
	t += der(tbs + t, 0x02, serial, sizeof(serial));
	memcpy(tbs + t, OID_ECDSA_SHA256, sizeof(OID_ECDSA_SHA256));
	t += sizeof(OID_ECDSA_SHA256);
	memcpy(tbs + t, nm, nml);                               /* issuer */
	t += nml;
	gmtime_r(&now, &tm);
	if (tm.tm_year < 100 || tm.tm_year >= 150)              /* UTCTime covers 2000-2049 */
		tm.tm_year = 100;
	strftime(when, sizeof(when), "%y%m%d%H%M%SZ", &tm);
	n = der(a, 0x17, when, 13);
	n += der(a + n, 0x18, "99991231235959Z", 15);
	t += der(tbs + t, 0x30, a, n);                          /* validity */
	memcpy(tbs + t, nm, nml);                               /* subject */
	t += nml;
	b[0] = 0;
	memcpy(b + 1, pk.q, 65);
	memcpy(a, SPKI_P256, sizeof(SPKI_P256));
	n = sizeof(SPKI_P256) + der(a + sizeof(SPKI_P256), 0x03, b, 66);
	t += der(tbs + t, 0x30, a, n);                          /* subjectPublicKeyInfo */

	bl = der(body, 0x30, tbs, t);                           /* TBSCertificate */
	br_sha256_init(&sha);
	br_sha256_update(&sha, body, bl);
	br_sha256_out(&sha, hash);
	sig[0] = 0;
	if (!(n = br_ecdsa_sign_asn1_get_default()(ec, &br_sha256_vtable, hash, &sk, sig + 1)))
		return 0;
	memcpy(body + bl, OID_ECDSA_SHA256, sizeof(OID_ECDSA_SHA256));
	bl += sizeof(OID_ECDSA_SHA256);
	bl += der(body + bl, 0x03, sig, n + 1);
	memset(kbuf, 0, sizeof(kbuf));
	return der(cert, 0x30, body, bl);
}

static void fingerprint(const unsigned char *d, size_t n, char *out)
{
	br_sha256_context sha;
	unsigned char h[32];

	br_sha256_init(&sha);
	br_sha256_update(&sha, d, n);
	br_sha256_out(&sha, h);
	hex(h, 32, out);
}

static void json_str(const char *s)
{
	putchar('"');
	for (; *s; s++)
		if (*s == '"' || *s == '\\')
			printf("\\%c", *s);
		else
			putchar(*s);
	putchar('"');
}

static void json_ok(void)
{
	fputs("Status: 200 OK\r\n", stdout);
	common_headers();
	fputs("Content-Type: application/json\r\n\r\n", stdout);
}

static void list_identities(void)
{
	DIR *d = opendir(ID_DIR);
	struct dirent *e;
	int first = 1;

	json_ok();
	fputs("{\"identities\":[", stdout);
	while (d && (e = readdir(d))) {
		size_t l = strlen(e->d_name), n;
		char name[ID_NAME_MAX + 1], path[300], fp[65], line[SCOPE_MAX + ID_NAME_MAX + 8], sc[SCOPE_MAX + 1], nm[ID_NAME_MAX + 1];
		unsigned char crt[1024];
		struct stat st;
		FILE *f;
		int fs = 1;

		if (l < 5 || l - 4 > ID_NAME_MAX || strcmp(e->d_name + l - 4, ".crt"))
			continue;
		memcpy(name, e->d_name, l - 4);
		name[l - 4] = 0;
		id_path(path, sizeof(path), name, "crt");
		if (!valid_name(name) || !(n = read_file(path, crt, sizeof(crt))) || stat(path, &st))
			continue;
		fingerprint(crt, n, fp);
		printf("%s{\"name\":\"%s\",\"fingerprint\":\"%s\",\"created\":%ld,\"scopes\":[", first ? "" : ",", name, fp, (long)st.st_mtime);
		first = 0;
		if ((f = fopen(BINDINGS, "r"))) {
			while (fgets(line, sizeof(line), f))
				if (sscanf(line, "%1279s %32s", sc, nm) == 2 && !strcmp(nm, name)) {
					if (!fs)
						putchar(',');
					fs = 0;
					json_str(sc);
				}
			fclose(f);
		}
		fputs("]}", stdout);
	}
	if (d)
		closedir(d);
	fputs("]}\n", stdout);
}

static int identity_exists(const char *name)
{
	char path[300];

	id_path(path, sizeof(path), name, "crt");
	return !access(path, F_OK);
}

/* ?action=identities (GET), new|bind|unbind|delete (POST). */
static void identity_action(const char *method, const char *qs, const char *action)
{
	char *name = query_param(qs, "name"), *scope_url = query_param(qs, "scope"), scope[SCOPE_MAX + 1], path[300];

	cors = 0;
	if (!strcmp(action, "identities")) {
		list_identities();
		exit(0);
	}
	if (!method || strcmp(method, "POST"))
		fail(405, "bad-request", NULL, "Identities are changed with POST.");
	if (name && !valid_name(name))
		fail(400, "bad-name", NULL, "Identity names are 1-%d letters, digits, '-', '_' or '.'.", ID_NAME_MAX);
	if (scope_url) {
		struct gurl u;

		parse_url(scope_url, &u);
		url_scope(&u, scope);
	}
	mkdir("/srv", 0755);
	mkdir(KNOWN_DIR, 0755);
	mkdir(ID_DIR, 0700);

	if (!strcmp(action, "new")) {
		unsigned char key[32], cert[1024];
		size_t n;
		char fp[65];

		if (!name)
			fail(400, "bad-request", NULL, "Usage: POST ?action=new&name=<name>[&scope=<gemini:// URL>]");
		if (identity_exists(name))
			fail(409, "exists", NULL, "An identity named %s already exists.", name);
		if (!(n = make_identity(name, key, cert)))
			fail(500, "keygen", NULL, "Couldn't make a key and certificate.");
		id_path(path, sizeof(path), name, "key");
		if (!write_file(path, key, 32, 0600))
			fail(500, "storage", NULL, "Couldn't store the key: %s.", strerror(errno));
		memset(key, 0, sizeof(key));
		id_path(path, sizeof(path), name, "crt");
		if (!write_file(path, cert, n, 0644))
			fail(500, "storage", NULL, "Couldn't store the certificate: %s.", strerror(errno));
		if (scope_url && !bindings_update(scope, NULL, scope, name))
			fail(500, "storage", NULL, "Couldn't store the binding: %s.", strerror(errno));
		fingerprint(cert, n, fp);
		syslog(LOG_NOTICE, "identity %s created (%s)%s%s", name, fp, scope_url ? ", for " : "", scope_url ? scope : "");
		json_ok();
		printf("{\"name\":\"%s\",\"fingerprint\":\"%s\"}\n", name, fp);
	} else if (!strcmp(action, "bind")) {
		if (!name || !scope_url)
			fail(400, "bad-request", NULL, "Usage: POST ?action=bind&name=<name>&scope=<gemini:// URL>");
		if (!identity_exists(name))
			fail(404, "no-identity", NULL, "There's no identity named %s.", name);
		if (!bindings_update(scope, NULL, scope, name))
			fail(500, "storage", NULL, "Couldn't store the binding: %s.", strerror(errno));
		json_ok();
		printf("{\"name\":\"%s\",\"scope\":", name);
		json_str(scope);
		puts("}");
	} else if (!strcmp(action, "unbind")) {
		if (!scope_url)
			fail(400, "bad-request", NULL, "Usage: POST ?action=unbind&scope=<gemini:// URL>");
		if (!bindings_update(scope, NULL, NULL, NULL))
			fail(500, "storage", NULL, "Couldn't update the bindings: %s.", strerror(errno));
		json_ok();
		fputs("{\"scope\":", stdout);
		json_str(scope);
		puts("}");
	} else if (!strcmp(action, "delete")) {
		if (!name)
			fail(400, "bad-request", NULL, "Usage: POST ?action=delete&name=<name>");
		if (!identity_exists(name))
			fail(404, "no-identity", NULL, "There's no identity named %s.", name);
		if (!bindings_update(NULL, name, NULL, NULL))
			fail(500, "storage", NULL, "Couldn't update the bindings: %s.", strerror(errno));
		id_path(path, sizeof(path), name, "key");
		unlink(path);
		id_path(path, sizeof(path), name, "crt");
		unlink(path);
		syslog(LOG_NOTICE, "identity %s deleted", name);
		json_ok();
		printf("{\"deleted\":\"%s\"}\n", name);
	} else {
		fail(400, "bad-request", NULL, "Unknown action.");
	}
	exit(0);
}

/* ------------------------------------------------------------------ */

static br_ssl_client_context sc;
static br_x509_minimal_context xc;   /* only to satisfy init_full; replaced below */
static unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
static struct tofu tofu;
static unsigned char id_key[33], id_crt[1024];
static br_x509_certificate id_chain;
static br_ec_private_key id_sk;

static void tls_fail(const struct gurl *u)
{
	int err = br_ssl_engine_last_error(&sc.eng);
	char hdr[300];

	if (tofu.status == CERT_CHANGED) {
		snprintf(hdr, sizeof(hdr), "X-Gemini-Cert: %s\r\nX-Gemini-Cert-Known: %s\r\nX-Gemini-Cert-Status: changed\r\n",
		         tofu.fp, tofu.known_fp);
		fail(502, "cert-changed", hdr,
		     "%s presented a different certificate than the one stored when it was first visited.\n"
		     "Stored:    %s\nPresented: %s\n"
		     "If the change is expected, repeat the request with trust=%s.",
		     u->host, tofu.known_fp, tofu.fp, tofu.fp);
	}
	if (timed_out)
		fail(504, "timeout", NULL, "%s stopped answering (no data for %d s).", u->host, IO_TIMEOUT);
	snprintf(hdr, sizeof(hdr), "X-Gateway-Detail: bearssl-%d\r\n", err);
	fail(502, "tls", hdr, "TLS with %s failed (BearSSL error %d).%s", u->host, err,
	     err == BR_ERR_BAD_VERSION ? " The server may require TLS 1.3, which the gateway doesn't support." : "");
}

int main(void)
{
	const char *method = getenv("REQUEST_METHOD"), *qs = getenv("QUERY_STRING");
	char *url, *trust, *action, key[HOST_MAX + 8], buf[4096], header[HEADER_MAX + 1], *meta, *nl;
	char scope[SCOPE_MAX + 1], id_name[ID_NAME_MAX + 1];
	int identity = 0;
	struct gurl u;
	br_sslio_context ioc;
	size_t have = 0;
	int fd, n, status;

	openlog("gemgate", 0, LOG_DAEMON);
	allow_private = getenv("GEMGATE_ALLOW_PRIVATE") && !strcmp(getenv("GEMGATE_ALLOW_PRIVATE"), "1");
	if (method && !strcmp(method, "OPTIONS")) {
		fputs("Status: 204 No Content\r\nAccess-Control-Allow-Methods: GET\r\n", stdout);
		common_headers();
		fputs("\r\n", stdout);
		return 0;
	}
	if (qs && (action = query_param(qs, "action")))
		identity_action(method, qs, action);
	if (method && strcmp(method, "GET") && strcmp(method, "HEAD"))
		fail(405, "bad-request", NULL, "Only GET is supported.");
	if (!qs || !(url = query_param(qs, "url")))
		fail(400, "bad-request", NULL, "Usage: ?url=<percent-encoded gemini:// URL>[&trust=<sha256 fingerprint>]");
	trust = query_param(qs, "trust");
	parse_url(url, &u);
	snprintf(key, sizeof(key), "%s:%s", u.host, u.port);
	url_scope(&u, scope);
	if (binding_lookup(scope, id_name)) {
		char path[300];

		id_path(path, sizeof(path), id_name, "key");
		if (read_file(path, id_key, sizeof(id_key)) == 32) {
			id_path(path, sizeof(path), id_name, "crt");
			id_chain.data = id_crt;
			id_chain.data_len = read_file(path, id_crt, sizeof(id_crt));
			identity = id_chain.data_len > 0;
		}
		if (!identity)
			fail(500, "no-identity", NULL, "The identity %s bound to this address is missing or damaged.", id_name);
	}

	fd = connect_host(&u);
	br_ssl_client_init_full(&sc, &xc, NULL, 0);
	br_ssl_engine_set_versions(&sc.eng, BR_TLS12, BR_TLS12);   /* Gemini requires 1.2+; BearSSL has no 1.3 */
	tofu.vtable = &tofu_vtable;
	tofu.key = key;
	tofu.trust = trust;
	br_ssl_engine_set_x509(&sc.eng, &tofu.vtable);
	if (identity) {
		id_sk.curve = BR_EC_secp256r1;
		id_sk.x = id_key;
		id_sk.xlen = 32;
		br_ssl_client_set_single_ec(&sc, &id_chain, 1, &id_sk, BR_KEYTYPE_SIGN, BR_KEYTYPE_EC,
		                            br_ec_get_default(), br_ecdsa_sign_asn1_get_default());
	}
	br_ssl_engine_set_buffer(&sc.eng, iobuf, sizeof(iobuf), 1);
	if (!br_ssl_client_reset(&sc, u.host, 0))
		tls_fail(&u);
	br_sslio_init(&ioc, &sc.eng, sock_read, &fd, sock_write, &fd);

	if (br_sslio_write_all(&ioc, u.request, strlen(u.request)) < 0 ||
	    br_sslio_write_all(&ioc, "\r\n", 2) < 0 || br_sslio_flush(&ioc) < 0)
		tls_fail(&u);

	/* Response header: two-digit status, space, meta (up to 1024 bytes), CRLF. */
	for (;;) {
		if ((nl = memchr(buf, '\n', have)))
			break;
		if (have >= HEADER_MAX)
			fail(502, "bad-response", NULL, "%s sent a response header longer than Gemini allows.", u.host);
		n = br_sslio_read(&ioc, buf + have, sizeof(buf) - have);
		if (n < 0) {
			if (!have && br_ssl_engine_last_error(&sc.eng) != BR_ERR_OK && br_ssl_engine_last_error(&sc.eng) != BR_ERR_IO)
				tls_fail(&u);
			if (timed_out)
				tls_fail(&u);
			fail(502, "bad-response", NULL, "%s closed the connection without a complete response header.", u.host);
		}
		have += n;
	}
	memcpy(header, buf, nl - buf);
	header[nl - buf] = 0;
	if ((n = strlen(header)) && header[n - 1] == '\r')
		header[n - 1] = 0;
	if (!isdigit((unsigned char)header[0]) || !isdigit((unsigned char)header[1]) ||
	    (header[2] && header[2] != ' ' && header[2] != '\t'))
		fail(502, "bad-response", NULL, "%s sent an invalid response header.", u.host);
	status = (header[0] - '0') * 10 + header[1] - '0';
	meta = header[2] ? header + 3 : header + 2;

	fputs("Status: 200 OK\r\n", stdout);
	common_headers();
	printf("X-Gemini-Status: %d\r\nX-Gemini-Meta: ", status);
	put_encoded(meta);
	printf("\r\nX-Gemini-Cert: %s\r\nX-Gemini-Cert-Status: %s\r\n", tofu.fp, cert_status_names[tofu.status]);
	if (identity)
		printf("X-Gemini-Identity: %s\r\n", id_name);
	if (status / 10 == 2) {
		const char *ct = *meta ? meta : "text/gemini; charset=utf-8";
		const char *c;

		for (c = ct; *c; c++)
			if ((unsigned char)*c < 0x20 || (unsigned char)*c > 0x7e)
				ct = "application/octet-stream";
		printf("Content-Type: %s\r\n\r\n", ct);
		if (method && !strcmp(method, "HEAD"))
			return 0;
		fwrite(nl + 1, 1, have - (nl + 1 - buf), stdout);
		while ((n = br_sslio_read(&ioc, buf, sizeof(buf))) > 0)
			if (fwrite(buf, 1, n, stdout) != (size_t)n)
				break;   /* client went away */
	} else {
		fputs("Content-Type: text/plain; charset=utf-8\r\n\r\n", stdout);
	}
	fflush(stdout);
	br_sslio_close(&ioc);
	close(fd);
	return 0;
}
