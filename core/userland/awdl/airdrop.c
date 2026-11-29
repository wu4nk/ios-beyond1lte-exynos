/*
 * The AirDrop receiver of hakios-awdld (airdrop.h): mDNS for _airdrop._tcp, HTTPS (mbedTLS) for /Discover, /Ask and
 * /Upload, the uploads unpacked (gzip, then cpio: odc or newc) without asking -- Everyone mode, as OpenDrop's
 * receiver (GPLv3, https://github.com/seemoo-lab/opendrop) answers.
 *
 * What a sender sends is anyone's: names are cleaned (no "..", no absolute paths, no links, no devices), the files
 * are new ones under a new directory, and the uploads stop while keep_free bytes would not be left. The log has no
 * names of senders or of files.
 */
#define __APPLE_USE_RFC_3542 1
#define _GNU_SOURCE 1

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include "airdrop.h"
#include "owl/log.h"

#ifndef IPV6_BOUND_IF
#define IPV6_BOUND_IF 125		/* (Darwin's: the socket's interface) */
#endif

/* ---- a binary property list: one dictionary of strings and data ----------------------------------------------- */

struct bpw {
	uint8_t *p;
	size_t n, cap;
	uint32_t offsets[32];
	int count;
	bool full;
};

static void
bpw_bytes(struct bpw *w, const void *bytes, size_t n)
{
	if (w->n + n > w->cap) {
		w->full = true;
		return;
	}
	memcpy(w->p + w->n, bytes, n);
	w->n += n;
}

static void
bpw_byte(struct bpw *w, uint8_t b)
{
	bpw_bytes(w, &b, 1);
}

static void
bpw_marker(struct bpw *w, uint8_t kind, size_t count)
{
	if (count < 15) {
		bpw_byte(w, (uint8_t)(kind | count));
	} else if (count < 0x100) {
		uint8_t m[3] = { (uint8_t)(kind | 15), 0x10, (uint8_t)count };
		bpw_bytes(w, m, 3);
	} else if (count < 0x10000) {
		uint8_t m[4] = { (uint8_t)(kind | 15), 0x11, (uint8_t)(count >> 8), (uint8_t)count };
		bpw_bytes(w, m, 4);
	} else {
		uint8_t m[6] = { (uint8_t)(kind | 15), 0x12, (uint8_t)(count >> 24), (uint8_t)(count >> 16),
			(uint8_t)(count >> 8), (uint8_t)count };
		bpw_bytes(w, m, 6);
	}
}

static void
bpw_begin(struct bpw *w)
{
	if (w->count < 32) {
		w->offsets[w->count++] = (uint32_t)w->n;
	} else {
		w->full = true;
	}
}

/* ASCII as it is; anything else as UTF-16 (big-endian) */
static void
bpw_string(struct bpw *w, const char *s)
{
	const unsigned char *u = (const unsigned char *)s;
	uint16_t units[256];
	size_t n = 0;
	bool ascii = true;

	bpw_begin(w);
	for (size_t i = 0; u[i]; i++) {
		ascii = ascii && u[i] < 0x80;
	}
	if (ascii) {
		bpw_marker(w, 0x50, strlen(s));
		bpw_bytes(w, s, strlen(s));
		return;
	}
	for (size_t i = 0; u[i] && n < 254;) {
		uint32_t c = u[i];
		int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;

		c &= more == 3 ? 0x07 : more == 2 ? 0x0f : more == 1 ? 0x1f : 0x7f;
		i++;
		for (; more > 0 && (u[i] & 0xc0) == 0x80; more--, i++) {
			c = c << 6 | (u[i] & 0x3f);
		}
		if (c >= 0x10000) {
			c -= 0x10000;
			units[n++] = (uint16_t)(0xd800 | c >> 10);
			units[n++] = (uint16_t)(0xdc00 | (c & 0x3ff));
		} else {
			units[n++] = (uint16_t)c;
		}
	}
	bpw_marker(w, 0x60, n);
	for (size_t i = 0; i < n; i++) {
		bpw_byte(w, (uint8_t)(units[i] >> 8));
		bpw_byte(w, (uint8_t)units[i]);
	}
}

static void
bpw_data(struct bpw *w, const void *bytes, size_t n)
{
	bpw_begin(w);
	bpw_marker(w, 0x40, n);
	bpw_bytes(w, bytes, n);
}

struct bp_value {
	const char *key;
	const char *string;		/* or */
	const void *data;
	size_t length;
};

/* the plist's length, 0 if it did not fit */
static size_t
bplist_dict(uint8_t *out, size_t cap, const struct bp_value *values, int pairs)
{
	struct bpw w = { .p = out, .cap = cap };
	uint32_t table;

	if (pairs > 14) {
		return 0;
	}
	bpw_bytes(&w, "bplist00", 8);
	bpw_begin(&w);
	bpw_marker(&w, 0xd0, (size_t)pairs);
	for (int i = 0; i < pairs; i++) {
		bpw_byte(&w, (uint8_t)(1 + i));
	}
	for (int i = 0; i < pairs; i++) {
		bpw_byte(&w, (uint8_t)(1 + pairs + i));
	}
	for (int i = 0; i < pairs; i++) {
		bpw_string(&w, values[i].key);
	}
	for (int i = 0; i < pairs; i++) {
		if (values[i].string != NULL) {
			bpw_string(&w, values[i].string);
		} else {
			bpw_data(&w, values[i].data, values[i].length);
		}
	}
	table = (uint32_t)w.n;
	for (int i = 0; i < w.count; i++) {
		uint8_t o[4] = { (uint8_t)(w.offsets[i] >> 24), (uint8_t)(w.offsets[i] >> 16), (uint8_t)(w.offsets[i] >> 8),
			(uint8_t)w.offsets[i] };
		bpw_bytes(&w, o, 4);
	}
	{
		uint8_t t[32] = { 0 };

		t[6] = 4;			/* (offsets of 4 bytes) */
		t[7] = 1;			/* (references of 1) */
		t[15] = (uint8_t)w.count;	/* (the objects; the top one is 0) */
		t[28] = (uint8_t)(table >> 24);
		t[29] = (uint8_t)(table >> 16);
		t[30] = (uint8_t)(table >> 8);
		t[31] = (uint8_t)table;
		bpw_bytes(&w, t, 32);
	}
	return w.full ? 0 : w.n;
}

/* ---- TLS ------------------------------------------------------------------------------------------------------ */

static const struct airdrop_config *cfg;
static mbedtls_ssl_config tls;
static mbedtls_x509_crt tls_cert;
static mbedtls_pk_context tls_key;
static mbedtls_entropy_context tls_entropy;
static mbedtls_ctr_drbg_context tls_random;
static atomic_int connections;
#define CONNECTIONS_MAX 6

static void
tls_said(const char *what, int error)
{
	char text[120];

	mbedtls_strerror(error, text, sizeof(text));
	log_warn("airdrop: %s: -%#x (%s)", what, -error, text);
}

static int
tls_init(void)
{
	int error;

	if (psa_crypto_init() != PSA_SUCCESS) {
		log_error("airdrop: no PSA crypto");
		return EIO;
	}
	mbedtls_entropy_init(&tls_entropy);
	mbedtls_ctr_drbg_init(&tls_random);
	mbedtls_x509_crt_init(&tls_cert);
	mbedtls_pk_init(&tls_key);
	mbedtls_ssl_config_init(&tls);
	if ((error = mbedtls_ctr_drbg_seed(&tls_random, mbedtls_entropy_func, &tls_entropy,
	    (const unsigned char *)"hakios-awdld", 12)) != 0) {
		tls_said("random", error);
		return EIO;
	}
	if ((error = mbedtls_x509_crt_parse_file(&tls_cert, cfg->cert)) != 0) {
		tls_said(cfg->cert, error);
		return ENOENT;
	}
	if ((error = mbedtls_pk_parse_keyfile(&tls_key, cfg->key, NULL, mbedtls_ctr_drbg_random, &tls_random)) != 0) {
		tls_said(cfg->key, error);
		return ENOENT;
	}
	if ((error = mbedtls_ssl_config_defaults(&tls, MBEDTLS_SSL_IS_SERVER, MBEDTLS_SSL_TRANSPORT_STREAM,
	    MBEDTLS_SSL_PRESET_DEFAULT)) != 0) {
		tls_said("TLS", error);
		return EIO;
	}
	mbedtls_ssl_conf_rng(&tls, mbedtls_ctr_drbg_random, &tls_random);
	mbedtls_ssl_conf_authmode(&tls, MBEDTLS_SSL_VERIFY_NONE);	/* (the senders' certificates are Apple's) */
	if ((error = mbedtls_ssl_conf_own_cert(&tls, &tls_cert, &tls_key)) != 0) {
		tls_said("own certificate", error);
		return EIO;
	}
	return 0;
}

/* ---- one connection: HTTP/1.1 over TLS ------------------------------------------------------------------------ */

struct conn {
	mbedtls_ssl_context ssl;
	int fd;
	uint8_t buf[16384];
	size_t have, at;
	char who[64];
};

static int
bio_send(void *ctx, const unsigned char *p, size_t n)
{
	int fd = *(int *)ctx;
	ssize_t r;

	do {
		r = send(fd, p, n, 0);
	} while (r < 0 && errno == EINTR);
	return r < 0 ? MBEDTLS_ERR_NET_SEND_FAILED : (int)r;
}

static int
bio_recv(void *ctx, unsigned char *p, size_t n)
{
	int fd = *(int *)ctx;
	ssize_t r;

	do {
		r = recv(fd, p, n, 0);
	} while (r < 0 && errno == EINTR);
	return r < 0 ? MBEDTLS_ERR_NET_RECV_FAILED : (int)r;
}

/* 1: bytes; 0: the end; -1: an error */
static int
c_fill(struct conn *c)
{
	int n;

	if (c->at < c->have) {
		return 1;
	}
	do {
		n = mbedtls_ssl_read(&c->ssl, c->buf, sizeof(c->buf));
	} while (n == MBEDTLS_ERR_SSL_WANT_READ || n == MBEDTLS_ERR_SSL_WANT_WRITE);
	if (n == 0 || n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
		return 0;
	}
	if (n < 0) {
		if (n != MBEDTLS_ERR_NET_RECV_FAILED && n != MBEDTLS_ERR_SSL_CONN_EOF) {
			tls_said("read", n);
		}
		return -1;
	}
	c->at = 0;
	c->have = (size_t)n;
	return 1;
}

static ssize_t
c_read(struct conn *c, void *p, size_t n)
{
	size_t m;
	int r = c_fill(c);

	if (r <= 0) {
		return r;
	}
	m = c->have - c->at < n ? c->have - c->at : n;
	memcpy(p, c->buf + c->at, m);
	c->at += m;
	return (ssize_t)m;
}

/* a line without its CRLF; its length, or -1 */
static int
c_line(struct conn *c, char *line, size_t cap)
{
	size_t n = 0;

	for (;;) {
		if (c_fill(c) <= 0) {
			return -1;
		}
		while (c->at < c->have) {
			char ch = (char)c->buf[c->at++];

			if (ch == '\n') {
				if (n > 0 && line[n - 1] == '\r') {
					n--;
				}
				line[n] = 0;
				return (int)n;
			}
			if (n + 1 >= cap) {
				return -1;
			}
			line[n++] = ch;
		}
	}
}

static int
c_write(struct conn *c, const void *p, size_t n)
{
	const unsigned char *u = p;

	while (n > 0) {
		int r = mbedtls_ssl_write(&c->ssl, u, n);

		if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
			continue;
		}
		if (r <= 0) {
			return -1;
		}
		u += r;
		n -= (size_t)r;
	}
	return 0;
}

struct request {
	char method[12];
	char path[160];
	char type[80];
	unsigned long long length;
	bool has_length, chunked, expect, close;
};

/* 1: a request; 0: the connection's end; -1: a bad one */
static int
read_request(struct conn *c, struct request *rq)
{
	char line[4096];
	int n, lines = 0;

	memset(rq, 0, sizeof(*rq));
	do {
		if ((n = c_line(c, line, sizeof(line))) < 0) {
			return 0;
		}
	} while (n == 0 && ++lines < 4);	/* (CRLFs between requests) */
	if (sscanf(line, "%11s %159s", rq->method, rq->path) != 2) {
		return -1;
	}
	for (lines = 0; lines < 100; lines++) {
		char *colon, *value;

		if ((n = c_line(c, line, sizeof(line))) < 0) {
			return -1;
		}
		if (n == 0) {
			return 1;
		}
		if ((colon = strchr(line, ':')) == NULL) {
			continue;
		}
		*colon = 0;
		for (value = colon + 1; *value == ' ' || *value == '\t'; value++) {
		}
		if (strcasecmp(line, "Content-Length") == 0) {
			rq->length = strtoull(value, NULL, 10);
			rq->has_length = true;
		} else if (strcasecmp(line, "Transfer-Encoding") == 0) {
			rq->chunked = strcasestr(value, "chunked") != NULL;
		} else if (strcasecmp(line, "Expect") == 0) {
			rq->expect = strcasestr(value, "100-continue") != NULL;
		} else if (strcasecmp(line, "Connection") == 0) {
			rq->close = strcasestr(value, "close") != NULL;
		} else if (strcasecmp(line, "Content-Type") == 0) {
			snprintf(rq->type, sizeof(rq->type), "%s", value);
		}
	}
	return -1;
}

struct body {
	struct conn *c;
	bool chunked, done, bad;
	unsigned long long left;
};

/* bytes of the body; 0 at its end; -1 */
static ssize_t
body_read(struct body *b, void *p, size_t n)
{
	char line[256];
	ssize_t r;

	if (b->done) {
		return 0;
	}
	if (b->chunked && b->left == 0) {
		if (c_line(b->c, line, sizeof(line)) < 0) {
			b->bad = true;
			return -1;
		}
		b->left = strtoull(line, NULL, 16);
		if (b->left == 0) {
			while (c_line(b->c, line, sizeof(line)) > 0) {	/* (the trailer) */
			}
			b->done = true;
			return 0;
		}
	} else if (!b->chunked && b->left == 0) {
		b->done = true;
		return 0;
	}
	r = c_read(b->c, p, b->left < n ? (size_t)b->left : n);
	if (r <= 0) {
		b->bad = true;
		return -1;
	}
	b->left -= (unsigned long long)r;
	if (b->chunked && b->left == 0 && c_line(b->c, line, sizeof(line)) != 0) {
		b->bad = true;
		return -1;
	}
	return r;
}

/* the body thrown away (a plist we do not need); its length, or -1 */
static long long
body_skip(struct body *b, unsigned long long most)
{
	uint8_t junk[4096];
	unsigned long long total = 0;
	ssize_t r;

	while ((r = body_read(b, junk, sizeof(junk))) > 0) {
		if ((total += (unsigned long long)r) > most) {
			return -1;
		}
	}
	return r < 0 ? -1 : (long long)total;
}

static int
respond(struct conn *c, int status, const char *reason, const void *body, size_t length, bool close)
{
	char head[256];
	int n = snprintf(head, sizeof(head), "HTTP/1.1 %d %s\r\nContent-Length: %zu\r\n%s%s\r\n", status, reason, length,
	    length ? "Content-Type: application/octet-stream\r\n" : "", close ? "Connection: close\r\n" : "");

	if (c_write(c, head, (size_t)n) != 0 || (length && c_write(c, body, length) != 0)) {
		return -1;
	}
	return 0;
}

/* ---- the upload: gzip, cpio, files ---------------------------------------------------------------------------- */

struct unpack {
	char root[1024];
	bool sniffed, gz, z_on, done;
	z_stream z;
	int state;			/* 0 header, 1 name, 2 data, 3 data's pad */
	uint8_t hdr[110];
	size_t hdr_have, hdr_size;
	bool newc;
	unsigned long mode, namesize;
	unsigned long long filesize, data_left;
	char name[1024];
	size_t name_have;
	unsigned pad;
	int fd;
	char path[2048];
	unsigned files, dirs, skipped;
	unsigned long long bytes, since_check;
	int error;
};

static unsigned long long
field(const uint8_t *p, int n, int base)
{
	unsigned long long v = 0;

	for (int i = 0; i < n; i++) {
		int d = p[i] >= '0' && p[i] <= '9' ? p[i] - '0' : p[i] >= 'a' && p[i] <= 'f' ? p[i] - 'a' + 10 :
		    p[i] >= 'A' && p[i] <= 'F' ? p[i] - 'A' + 10 : -1;

		if (d < 0 || d >= base) {
			return ~0ull;
		}
		v = v * (unsigned)base + (unsigned)d;
	}
	return v;
}

static void
owned(const char *path)
{
	if (cfg->owner_uid >= 0) {
		(void)lchown(path, (uid_t)cfg->owner_uid, (gid_t)cfg->owner_gid);
	}
}

/* every directory of path (not its last part) made under the root */
static int
make_parents(const char *path, size_t root_length)
{
	char p[2048];

	snprintf(p, sizeof(p), "%s", path);
	for (char *s = p + root_length + 1; (s = strchr(s, '/')) != NULL; s++) {
		*s = 0;
		if (mkdir(p, 0755) == 0) {
			owned(p);
		} else if (errno != EEXIST) {
			return errno;
		}
		*s = '/';
	}
	return 0;
}

/* a sender's name made one under the root: no "..", no absolute paths; false: none left */
static bool
clean_name(const char *in, char *out, size_t cap)
{
	size_t n = 0;
	const char *s = in;

	while (*s) {
		const char *e = strchr(s, '/');
		size_t len = e ? (size_t)(e - s) : strlen(s);

		if (len == 0 || (len == 1 && s[0] == '.')) {
			/* (nothing) */
		} else if (len == 2 && s[0] == '.' && s[1] == '.') {
			return false;
		} else {
			if (n + len + 2 > cap) {
				return false;
			}
			if (n) {
				out[n++] = '/';
			}
			for (size_t i = 0; i < len; i++) {
				char ch = s[i];

				out[n++] = (ch < 0x20 && ch >= 0) || ch == 0x7f ? '_' : ch;
			}
		}
		if (!e) {
			break;
		}
		s = e + 1;
	}
	out[n] = 0;
	return n > 0;
}

/* need more bytes to come, keep_free left after them */
static bool
room_left(struct unpack *u, unsigned long long need)
{
	struct statvfs sv;

	if (statvfs(u->root, &sv) != 0) {
		return true;
	}
	if ((unsigned long long)sv.f_bavail * sv.f_frsize < cfg->keep_free + need) {
		u->error = ENOSPC;
		return false;
	}
	return true;
}

static void
entry_begin(struct unpack *u)
{
	char clean[1024];
	unsigned long type = u->mode & 0170000;

	u->fd = -1;
	if (!clean_name(u->name, clean, sizeof(clean))) {
		u->skipped++;
		return;
	}
	snprintf(u->path, sizeof(u->path), "%s/%s", u->root, clean);
	if (make_parents(u->path, strlen(u->root)) != 0) {
		u->skipped++;
		return;
	}
	if (type == 0040000) {
		if (mkdir(u->path, 0755) == 0) {
			owned(u->path);
			u->dirs++;
		}
		return;
	}
	if (type != 0100000) {
		u->skipped++;		/* (links, devices: never) */
		return;
	}
	if (!room_left(u, u->filesize)) {
		return;
	}
	for (int i = 1; i < 100 && u->fd < 0; i++) {
		if (i > 1) {
			char *dot = strrchr(clean, '.');
			char *slash = strrchr(clean, '/');

			if (dot != NULL && (slash == NULL || dot > slash) && dot != clean) {
				snprintf(u->path, sizeof(u->path), "%s/%.*s %d%s", u->root, (int)(dot - clean), clean, i, dot);
			} else {
				snprintf(u->path, sizeof(u->path), "%s/%s %d", u->root, clean, i);
			}
		}
		u->fd = open(u->path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
		if (u->fd < 0 && errno != EEXIST) {
			break;
		}
	}
	if (u->fd < 0) {
		u->skipped++;
		return;
	}
	owned(u->path);
	u->files++;
}

static void
entry_end(struct unpack *u)
{
	if (u->fd >= 0) {
		close(u->fd);
		u->fd = -1;
	}
}

static void
entry_abort(struct unpack *u)
{
	if (u->fd >= 0) {
		close(u->fd);
		u->fd = -1;
		unlink(u->path);
		u->files--;
	}
}

/* cpio's bytes */
static void
unpack_cpio(struct unpack *u, const uint8_t *p, size_t n)
{
	while (n > 0 && !u->done && u->error == 0) {
		switch (u->state) {
		case 0: {
			size_t want, m;

			if (u->hdr_have < 6) {
				want = 6;
			} else {
				if (u->hdr_size == 0) {
					if (memcmp(u->hdr, "070707", 6) == 0) {
						u->hdr_size = 76;
						u->newc = false;
					} else if (memcmp(u->hdr, "070701", 6) == 0 || memcmp(u->hdr, "070702", 6) == 0) {
						u->hdr_size = 110;
						u->newc = true;
					} else {
						log_warn("airdrop: upload: not cpio (%02x %02x %02x %02x)", u->hdr[0], u->hdr[1],
						    u->hdr[2], u->hdr[3]);
						u->error = EPROTO;
						return;
					}
				}
				want = u->hdr_size;
			}
			m = want - u->hdr_have < n ? want - u->hdr_have : n;
			memcpy(u->hdr + u->hdr_have, p, m);
			u->hdr_have += m;
			p += m;
			n -= m;
			if (u->hdr_size == 0 || u->hdr_have < u->hdr_size) {
				break;
			}
			if (u->newc) {
				u->mode = (unsigned long)field(u->hdr + 14, 8, 16);
				u->filesize = field(u->hdr + 54, 8, 16);
				u->namesize = (unsigned long)field(u->hdr + 94, 8, 16);
			} else {
				u->mode = (unsigned long)field(u->hdr + 18, 6, 8);
				u->namesize = (unsigned long)field(u->hdr + 59, 6, 8);
				u->filesize = field(u->hdr + 65, 11, 8);
			}
			if (u->namesize == 0 || u->namesize > sizeof(u->name) || u->filesize == ~0ull || u->mode == ~0ul) {
				u->error = EPROTO;
				return;
			}
			u->name_have = 0;
			u->pad = u->newc ? (unsigned)((4 - (110 + u->namesize) % 4) % 4) : 0;
			u->state = 1;
			break;
		}
		case 1: {
			size_t m = u->namesize - u->name_have < n ? u->namesize - u->name_have : n;

			memcpy(u->name + u->name_have, p, m);
			u->name_have += m;
			p += m;
			n -= m;
			if (u->name_have < u->namesize) {
				break;
			}
			u->name[u->namesize - 1] = 0;
			if (strcmp(u->name, "TRAILER!!!") == 0) {
				u->done = true;
				return;
			}
			entry_begin(u);
			u->data_left = u->filesize;
			u->state = 2;
			break;
		}
		case 2: {
			size_t m;

			if (u->pad > 0) {		/* (newc: the name's pad) */
				m = u->pad < n ? u->pad : n;
				u->pad -= (unsigned)m;
				p += m;
				n -= m;
				break;
			}
			m = u->data_left < n ? (size_t)u->data_left : n;
			if (m > 0 && u->fd >= 0) {
				const uint8_t *w = p;
				size_t left = m;

				while (left > 0) {
					ssize_t r = write(u->fd, w, left);

					if (r <= 0) {
						u->error = r < 0 ? errno : EIO;
						entry_abort(u);
						return;
					}
					w += r;
					left -= (size_t)r;
				}
				u->bytes += m;
				if ((u->since_check += m) >= (4u << 20)) {
					u->since_check = 0;
					if (!room_left(u, u->data_left - m)) {
						entry_abort(u);
						return;
					}
				}
			}
			u->data_left -= m;
			p += m;
			n -= m;
			if (u->data_left == 0) {
				entry_end(u);
				u->pad = u->newc ? (unsigned)((4 - u->filesize % 4) % 4) : 0;
				u->state = 3;
			}
			break;
		}
		case 3: {
			size_t m = u->pad < n ? u->pad : n;

			u->pad -= (unsigned)m;
			p += m;
			n -= m;
			if (u->pad == 0) {
				u->hdr_have = u->hdr_size = 0;
				u->state = 0;
			}
			break;
		}
		}
	}
}

/* the body's bytes: gzip or cpio */
static void
unpack_feed(struct unpack *u, const uint8_t *p, size_t n)
{
	uint8_t out[65536];

	if (n == 0 || u->error || u->done) {
		return;
	}
	if (!u->sniffed) {
		u->sniffed = true;
		u->gz = p[0] == 0x1f;
		if (u->gz) {
			memset(&u->z, 0, sizeof(u->z));
			if (inflateInit2(&u->z, 16 + MAX_WBITS) != Z_OK) {
				u->error = ENOMEM;
				return;
			}
			u->z_on = true;
		}
	}
	if (!u->gz) {
		unpack_cpio(u, p, n);
		return;
	}
	u->z.next_in = (Bytef *)(uintptr_t)p;
	u->z.avail_in = (uInt)n;
	while (u->z.avail_in > 0 && !u->error && !u->done) {
		int r;

		u->z.next_out = out;
		u->z.avail_out = sizeof(out);
		r = inflate(&u->z, Z_NO_FLUSH);
		if (r != Z_OK && r != Z_STREAM_END && r != Z_BUF_ERROR) {
			log_warn("airdrop: upload: gzip: %d", r);
			u->error = EPROTO;
			return;
		}
		unpack_cpio(u, out, sizeof(out) - u->z.avail_out);
		if (r == Z_STREAM_END) {
			inflateReset(&u->z);	/* (another member may follow) */
		} else if (r == Z_BUF_ERROR && u->z.avail_out != 0) {
			break;
		}
	}
}

static int
mkdirs(const char *dir)
{
	char p[1024];

	snprintf(p, sizeof(p), "%s", dir);
	for (char *s = p + 1; ; s++) {
		if (*s == '/' || *s == 0) {
			char was = *s;

			*s = 0;
			if (mkdir(p, 0755) == 0) {
				owned(p);
			} else if (errno != EEXIST) {
				return errno;
			}
			*s = was;
			if (was == 0) {
				return 0;
			}
		}
	}
}

static void
handle_upload(struct conn *c, struct request *rq)
{
	struct body b = { .c = c, .chunked = rq->chunked, .left = rq->length };
	struct unpack *u;
	uint8_t chunk[16384];
	struct timeval t0, t1;
	time_t now = time(NULL);
	struct tm tm;
	char stamp[64];
	ssize_t r;
	double s;

	if (strncasecmp(rq->type, "application/x-cpio", 18) != 0) {
		log_warn("airdrop: upload of %s: not taken", rq->type[0] ? rq->type : "(no type)");
		respond(c, 406, "Not Acceptable", NULL, 0, true);
		rq->close = true;
		return;
	}
	if (!rq->chunked && !rq->has_length) {
		respond(c, 411, "Length Required", NULL, 0, true);
		rq->close = true;
		return;
	}
	if ((u = calloc(1, sizeof(*u))) == NULL) {
		respond(c, 500, "Internal Server Error", NULL, 0, true);
		rq->close = true;
		return;
	}
	u->fd = -1;
	localtime_r(&now, &tm);
	strftime(stamp, sizeof(stamp), "%Y-%m-%d %H.%M.%S", &tm);
	mkdirs(cfg->dir);
	snprintf(u->root, sizeof(u->root), "%s/%s", cfg->dir, stamp);
	for (int i = 2; mkdir(u->root, 0755) != 0 && i < 100; i++) {
		snprintf(u->root, sizeof(u->root), "%s/%s-%d", cfg->dir, stamp, i);
	}
	owned(u->root);
	if (rq->expect) {
		c_write(c, "HTTP/1.1 100 Continue\r\n\r\n", 25);
	}
	gettimeofday(&t0, NULL);
	log_info("airdrop: upload from %s: receiving", c->who);
	while ((r = body_read(&b, chunk, sizeof(chunk))) > 0) {
		unpack_feed(u, chunk, (size_t)r);
		if (u->error) {
			break;
		}
	}
	entry_abort(u);			/* (a file cut short) */
	if (u->z_on) {
		inflateEnd(&u->z);
	}
	gettimeofday(&t1, NULL);
	s = (double)(t1.tv_sec - t0.tv_sec) + (t1.tv_usec - t0.tv_usec) / 1e6;
	if (u->error || b.bad) {
		log_warn("airdrop: upload from %s: stopped after %llu bytes (%s)", c->who, u->bytes,
		    u->error ? strerror(u->error) : "the connection");
		respond(c, u->error == ENOSPC ? 507 : 500, u->error == ENOSPC ? "Insufficient Storage" : "Error", NULL, 0,
		    true);
	} else {
		log_info("airdrop: upload from %s: %u file(s), %u folder(s), %llu bytes in %.1f s (%.0f kB/s) in %s%s",
		    c->who, u->files, u->dirs, u->bytes, s, s > 0 ? u->bytes / s / 1024 : 0, u->root,
		    u->skipped ? " (some entries skipped)" : "");
		respond(c, 200, "OK", NULL, 0, true);
	}
	if (u->files == 0 && u->dirs == 0) {
		rmdir(u->root);
	}
	rq->close = true;
	free(u);
}

static void
handle(struct conn *c, struct request *rq)
{
	struct body b = { .c = c, .chunked = rq->chunked, .left = rq->length };
	uint8_t plist[512];
	size_t n;
	long long got;

	if (strcmp(rq->method, "POST") != 0) {
		body_skip(&b, 1 << 20);
		respond(c, 200, "OK", "\n", strcmp(rq->method, "HEAD") == 0 ? 0 : 1, rq->close);
		return;
	}
	if (strcmp(rq->path, "/Upload") == 0) {
		handle_upload(c, rq);
		return;
	}
	if ((got = body_skip(&b, 16 << 20)) < 0) {
		rq->close = true;
		return;
	}
	if (strcmp(rq->path, "/Discover") == 0) {
		static const char caps[] = "{\"Version\": 1}";
		struct bp_value v[] = {
			{ .key = "ReceiverMediaCapabilities", .data = caps, .length = sizeof(caps) - 1 },
			{ .key = "ReceiverComputerName", .string = cfg->name },
			{ .key = "ReceiverModelName", .string = cfg->model },
		};

		n = bplist_dict(plist, sizeof(plist), v, 3);
		log_info("airdrop: discover from %s (%lld bytes): answered", c->who, got);
		respond(c, 200, "OK", plist, n, rq->close);
	} else if (strcmp(rq->path, "/Ask") == 0) {
		struct bp_value v[] = {
			{ .key = "ReceiverModelName", .string = cfg->model },
			{ .key = "ReceiverComputerName", .string = cfg->name },
		};

		n = bplist_dict(plist, sizeof(plist), v, 2);
		log_info("airdrop: ask from %s (%lld bytes): accepted (Everyone)", c->who, got);
		respond(c, 200, "OK", plist, n, rq->close);
	} else {
		log_info("airdrop: POST %.40s from %s: 404", rq->path, c->who);
		respond(c, 404, "Not Found", NULL, 0, rq->close);
	}
}

static void *
conn_main(void *arg)
{
	struct conn *c = arg;
	struct request rq;
	int r;

	mbedtls_ssl_init(&c->ssl);
	if ((r = mbedtls_ssl_setup(&c->ssl, &tls)) != 0) {
		tls_said("setup", r);
		goto out;
	}
	mbedtls_ssl_set_bio(&c->ssl, &c->fd, bio_send, bio_recv, NULL);
	while ((r = mbedtls_ssl_handshake(&c->ssl)) != 0) {
		if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
			tls_said("handshake", r);
			goto out;
		}
	}
	for (;;) {
		r = read_request(c, &rq);
		if (r == 0) {
			break;
		}
		if (r < 0) {
			respond(c, 400, "Bad Request", NULL, 0, true);
			break;
		}
		handle(c, &rq);
		if (rq.close) {
			break;
		}
	}
	mbedtls_ssl_close_notify(&c->ssl);
out:
	mbedtls_ssl_free(&c->ssl);
	close(c->fd);
	free(c);
	atomic_fetch_sub(&connections, 1);
	return NULL;
}

static int listener = -1;

static void *
accept_main(void *arg)
{
	(void)arg;
	for (;;) {
		struct sockaddr_in6 from;
		socklen_t length = sizeof(from);
		int fd = accept(listener, (struct sockaddr *)&from, &length);
		struct timeval tv = { .tv_sec = 60 };
		struct conn *c;
		pthread_t t;
		char ip[INET6_ADDRSTRLEN] = "?";

		if (fd < 0) {
			if (errno != EINTR && errno != ECONNABORTED) {
				log_error("airdrop: accept: %s", strerror(errno));
				sleep(1);
			}
			continue;
		}
		if (atomic_fetch_add(&connections, 1) >= CONNECTIONS_MAX || (c = calloc(1, sizeof(*c))) == NULL) {
			atomic_fetch_sub(&connections, 1);
			close(fd);
			continue;
		}
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		c->fd = fd;
		inet_ntop(AF_INET6, &from.sin6_addr, ip, sizeof(ip));
		/* (an address of AWDL's is the peer's MAC: only its first 3 bytes, fe80::xxyy:zzff:fe..) */
		if (strncmp(ip, "fe80::", 6) == 0 && strlen(ip) > 14) {
			ip[14] = 0;
			strcat(ip, "..");
		}
		snprintf(c->who, sizeof(c->who), "%s", ip);
		if (pthread_create(&t, NULL, conn_main, c) != 0) {
			close(fd);
			free(c);
			atomic_fetch_sub(&connections, 1);
			continue;
		}
		pthread_detach(t);
	}
	return NULL;
}

int
airdrop_start(const struct airdrop_config *config)
{
	struct sockaddr_in6 sa = { .sin6_family = AF_INET6, .sin6_port = htons((uint16_t)config->port),
		.sin6_addr = IN6ADDR_ANY_INIT };
	int one = 1, error;
	pthread_t t;

#ifdef __APPLE__
	sa.sin6_len = sizeof(sa);
#endif
	cfg = config;
	if ((error = tls_init()) != 0) {
		return error;
	}
	if ((listener = socket(AF_INET6, SOCK_STREAM, 0)) < 0) {
		return errno;
	}
	setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	if (config->ifindex) {
		setsockopt(listener, IPPROTO_IPV6, IPV6_BOUND_IF, &config->ifindex, sizeof(config->ifindex));
	}
	if (bind(listener, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(listener, 8) != 0) {
		error = errno;
		close(listener);
		return error;
	}
	if (pthread_create(&t, NULL, accept_main, NULL) != 0) {
		return EAGAIN;
	}
	pthread_detach(t);
	log_info("airdrop: HTTPS on port %u, files into %s", config->port, config->dir);
	return 0;
}

/* ---- mDNS: _airdrop._tcp.local ----------------------------------------------------------------------------- */

static struct mdns_config mc;
static atomic_int mdns_kicked;
static int mdns_fd = -1;
static char svc_name[] = "_airdrop._tcp.local", enum_name[] = "_services._dns-sd._udp.local";
static char inst_name[96], host_name[96];

enum { R_PTR = 1, R_SRV = 2, R_TXT = 4, R_AAAA = 8, R_ENUM = 16 };

static uint8_t *
put_name(uint8_t *p, const uint8_t *end, const char *dotted)
{
	const char *s = dotted;

	while (*s) {
		const char *dot = strchr(s, '.');
		size_t len = dot ? (size_t)(dot - s) : strlen(s);

		if (len == 0 || len > 63 || p + 1 + len >= end) {
			return NULL;
		}
		*p++ = (uint8_t)len;
		memcpy(p, s, len);
		p += len;
		s += len + (dot ? 1 : 0);
	}
	if (p >= end) {
		return NULL;
	}
	*p++ = 0;
	return p;
}

static uint8_t *
put_rr(uint8_t *p, const uint8_t *end, const char *name, uint16_t type, bool unique, uint32_t ttl, const uint8_t *rdata,
    size_t rdlength)
{
	if (p == NULL || (p = put_name(p, end, name)) == NULL || p + 10 + rdlength > end) {
		return NULL;
	}
	*p++ = (uint8_t)(type >> 8);
	*p++ = (uint8_t)type;
	*p++ = unique ? 0x80 : 0x00;	/* (the cache-flush bit) */
	*p++ = 0x01;
	*p++ = (uint8_t)(ttl >> 24);
	*p++ = (uint8_t)(ttl >> 16);
	*p++ = (uint8_t)(ttl >> 8);
	*p++ = (uint8_t)ttl;
	*p++ = (uint8_t)(rdlength >> 8);
	*p++ = (uint8_t)rdlength;
	memcpy(p, rdata, rdlength);
	return p + rdlength;
}

/* the records of the mask; their count in *count */
static uint8_t *
put_records(uint8_t *p, const uint8_t *end, int mask, bool legacy, int *count)
{
	uint8_t rd[300], *q;

	if (mask & R_ENUM) {
		q = put_name(rd, rd + sizeof(rd), svc_name);
		p = put_rr(p, end, enum_name, 12, false, 4500, rd, q ? (size_t)(q - rd) : 0);
		(*count)++;
	}
	if (mask & R_PTR) {
		q = put_name(rd, rd + sizeof(rd), inst_name);
		p = put_rr(p, end, svc_name, 12, false, 4500, rd, q ? (size_t)(q - rd) : 0);
		(*count)++;
	}
	if (mask & R_SRV) {
		rd[0] = rd[1] = rd[2] = rd[3] = 0;
		rd[4] = (uint8_t)(mc.port >> 8);
		rd[5] = (uint8_t)mc.port;
		q = put_name(rd + 6, rd + sizeof(rd), host_name);
		p = put_rr(p, end, inst_name, 33, !legacy, 120, rd, q ? (size_t)(q - rd) : 0);
		(*count)++;
	}
	if (mask & R_TXT) {
		static const char txt[] = "flags=136";	/* (SUPPORTS_MIXED_TYPES | SUPPORTS_DISCOVER_MAYBE, as OpenDrop) */

		rd[0] = sizeof(txt) - 1;
		memcpy(rd + 1, txt, sizeof(txt) - 1);
		p = put_rr(p, end, inst_name, 16, !legacy, 4500, rd, sizeof(txt));
		(*count)++;
	}
	if (mask & R_AAAA) {
		p = put_rr(p, end, host_name, 28, !legacy, 120, mc.address.s6_addr, 16);
		(*count)++;
	}
	return p;
}

static int
additional_for(int mask)
{
	int more = 0;

	if (mask & R_PTR) {
		more |= R_SRV | R_TXT | R_AAAA;
	}
	if (mask & R_SRV) {
		more |= R_AAAA;
	}
	return more & ~mask;
}

static void
mdns_send(int answers, const uint8_t *query, size_t question_end, uint16_t questions, bool legacy,
    const struct sockaddr_in6 *to)
{
	uint8_t pkt[1400], *p = pkt + 12, *end = pkt + sizeof(pkt);
	int an = 0, ar = 0, extra = additional_for(answers);

	memset(pkt, 0, 12);
	pkt[2] = 0x84;				/* (a response, authoritative) */
	if (legacy && query != NULL) {
		pkt[0] = query[0];
		pkt[1] = query[1];
		pkt[4] = (uint8_t)(questions >> 8);
		pkt[5] = (uint8_t)questions;
		memcpy(p, query + 12, question_end - 12);	/* (as it was: its pointers still point right) */
		p += question_end - 12;
	}
	p = put_records(p, end, answers, legacy, &an);
	if (p != NULL) {
		p = put_records(p, end, extra, legacy, &ar);
	}
	if (p == NULL) {
		return;
	}
	pkt[6] = (uint8_t)(an >> 8);
	pkt[7] = (uint8_t)an;
	pkt[10] = (uint8_t)(ar >> 8);
	pkt[11] = (uint8_t)ar;
	(void)sendto(mdns_fd, pkt, (size_t)(p - pkt), 0, (const struct sockaddr *)to, sizeof(*to));
}

static void
mdns_announce(void)
{
	struct sockaddr_in6 to = { .sin6_family = AF_INET6, .sin6_port = htons(5353), .sin6_scope_id = mc.ifindex };

#ifdef __APPLE__
	to.sin6_len = sizeof(to);
#endif
	if (mc.ifindex == 0) {
		return;				/* (a test: no multicast) */
	}
	inet_pton(AF_INET6, "ff02::fb", &to.sin6_addr);
	mdns_send(R_PTR | R_SRV | R_TXT | R_AAAA, NULL, 0, 0, false, &to);
}

/* a name of the packet's, dotted, lower case; the offset after it, or 0 */
static size_t
get_name(const uint8_t *pkt, size_t length, size_t at, char *out, size_t cap)
{
	size_t n = 0, after = 0;
	int jumps = 0;

	for (;;) {
		uint8_t len;

		if (at >= length) {
			return 0;
		}
		len = pkt[at];
		if ((len & 0xc0) == 0xc0) {
			if (at + 1 >= length || ++jumps > 16) {
				return 0;
			}
			if (after == 0) {
				after = at + 2;
			}
			at = (size_t)(len & 0x3f) << 8 | pkt[at + 1];
			continue;
		}
		if (len & 0xc0) {
			return 0;
		}
		if (len == 0) {
			out[n] = 0;
			return after ? after : at + 1;
		}
		if (at + 1 + len > length || n + len + 2 > cap) {
			return 0;
		}
		if (n) {
			out[n++] = '.';
		}
		for (size_t i = 0; i < len; i++) {
			uint8_t ch = pkt[at + 1 + i];

			out[n++] = (char)(ch >= 'A' && ch <= 'Z' ? ch + 32 : ch);
		}
		at += 1 + len;
	}
}

static void
mdns_query(const uint8_t *pkt, size_t length, const struct sockaddr_in6 *from)
{
	uint16_t questions;
	size_t at = 12;
	int answers = 0;
	bool unicast = false, legacy = ntohs(from->sin6_port) != 5353;
	char name[256];

	if (length < 12 || (pkt[2] & 0x80)) {
		return;				/* (a response: not ours to answer) */
	}
	questions = (uint16_t)(pkt[4] << 8 | pkt[5]);
	for (unsigned i = 0; i < questions && i < 32; i++) {
		uint16_t type, class;

		if ((at = get_name(pkt, length, at, name, sizeof(name))) == 0 || at + 4 > length) {
			return;
		}
		type = (uint16_t)(pkt[at] << 8 | pkt[at + 1]);
		class = (uint16_t)(pkt[at + 2] << 8 | pkt[at + 3]);
		at += 4;
		unicast = unicast || (class & 0x8000);
		if (strcasecmp(name, svc_name) == 0 && (type == 12 || type == 255)) {
			answers |= R_PTR;
		} else if (strcasecmp(name, inst_name) == 0) {
			answers |= type == 33 ? R_SRV : type == 16 ? R_TXT : type == 255 ? R_SRV | R_TXT : 0;
		} else if (strcasecmp(name, host_name) == 0 && (type == 28 || type == 255)) {
			answers |= R_AAAA;
		} else if (strcasecmp(name, enum_name) == 0 && (type == 12 || type == 255)) {
			answers |= R_ENUM;
		}
	}
	if (answers == 0) {
		return;
	}
	if (legacy || unicast || mc.ifindex == 0) {
		mdns_send(answers, pkt, at, questions, legacy, from);
	} else {
		struct sockaddr_in6 to = { .sin6_family = AF_INET6, .sin6_port = htons(5353), .sin6_scope_id = mc.ifindex };

#ifdef __APPLE__
		to.sin6_len = sizeof(to);
#endif
		inet_pton(AF_INET6, "ff02::fb", &to.sin6_addr);
		mdns_send(answers, NULL, 0, 0, false, &to);
	}
	{
		static time_t said;
		static unsigned held;
		time_t now = time(NULL);

		if (now - said >= 30) {
			log_info("airdrop: mDNS: answered a question for%s%s%s%s (%u more since)", answers & R_PTR ? " PTR" : "",
			    answers & R_SRV ? " SRV" : "", answers & R_TXT ? " TXT" : "", answers & R_AAAA ? " AAAA" : "", held);
			said = now;
			held = 0;
		} else {
			held++;
		}
	}
}

static uint64_t
mono_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void *
mdns_main(void *arg)
{
	uint64_t start = mono_ms(), next = start + 1000, last_kick = 0;
	unsigned announced = 0;

	(void)arg;
	for (;;) {
		uint8_t pkt[1500], control[256];
		struct sockaddr_in6 from;
		struct iovec iov = { .iov_base = pkt, .iov_len = sizeof(pkt) };
		struct msghdr msg = { .msg_name = &from, .msg_namelen = sizeof(from), .msg_iov = &iov, .msg_iovlen = 1,
			.msg_control = control, .msg_controllen = sizeof(control) };
		struct timeval tv = { .tv_usec = 250000 };
		fd_set in;
		uint64_t now;

		FD_ZERO(&in);
		FD_SET(mdns_fd, &in);
		if (select(mdns_fd + 1, &in, NULL, NULL, &tv) > 0) {
			ssize_t n = recvmsg(mdns_fd, &msg, 0);
			unsigned arrived = 0;

			for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); n > 0 && cm != NULL; cm = CMSG_NXTHDR(&msg, cm)) {
				if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_PKTINFO) {
					arrived = ((struct in6_pktinfo *)(void *)CMSG_DATA(cm))->ipi6_ifindex;
				}
			}
			if (n > 0 && (mc.ifindex == 0 || arrived == mc.ifindex)) {
				mdns_query(pkt, (size_t)n, &from);
			}
		}
		now = mono_ms();
		if (atomic_exchange(&mdns_kicked, 0) && now - last_kick > 2000) {
			last_kick = now;
			next = now + 300;	/* (a new peer: tell it soon) */
		}
		if (now >= next) {
			mdns_announce();
			announced++;
			next = now + (announced < 3 ? 1000u << announced : 20000u);
		}
	}
	return NULL;
}

void
mdns_kick(void)
{
	atomic_store(&mdns_kicked, 1);
}

int
mdns_start(const struct mdns_config *config)
{
	struct sockaddr_in6 sa = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_ANY_INIT };
	int one = 1, hops = 255, zero = 0, error;
	pthread_t t;

	mc = *config;
	snprintf(inst_name, sizeof(inst_name), "%s.%s", mc.instance, svc_name);
	snprintf(host_name, sizeof(host_name), "%s.local", mc.host);
	for (char *s = inst_name; *s; s++) {
		*s = (char)(*s >= 'A' && *s <= 'Z' ? *s + 32 : *s);
	}
	for (char *s = host_name; *s; s++) {
		*s = (char)(*s >= 'A' && *s <= 'Z' ? *s + 32 : *s);
	}
	sa.sin6_port = htons((uint16_t)(mc.udp_port ? mc.udp_port : 5353));
#ifdef __APPLE__
	sa.sin6_len = sizeof(sa);
#endif
	if ((mdns_fd = socket(AF_INET6, SOCK_DGRAM, 0)) < 0) {
		return errno;
	}
	setsockopt(mdns_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(mdns_fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one));
	setsockopt(mdns_fd, IPPROTO_IPV6, IPV6_RECVPKTINFO, &one, sizeof(one));
	setsockopt(mdns_fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &hops, sizeof(hops));
	setsockopt(mdns_fd, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &hops, sizeof(hops));
	setsockopt(mdns_fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &zero, sizeof(zero));
	if (bind(mdns_fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		error = errno;
		close(mdns_fd);
		return error;
	}
	if (mc.ifindex) {
		struct ipv6_mreq mreq = { .ipv6mr_interface = mc.ifindex };

		inet_pton(AF_INET6, "ff02::fb", &mreq.ipv6mr_multiaddr);
		setsockopt(mdns_fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &mc.ifindex, sizeof(mc.ifindex));
		if (setsockopt(mdns_fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &mreq, sizeof(mreq)) != 0) {
			log_warn("airdrop: mDNS: joining ff02::fb: %s", strerror(errno));
		}
	}
	if (pthread_create(&t, NULL, mdns_main, NULL) != 0) {
		return EAGAIN;
	}
	pthread_detach(t);
	log_info("airdrop: mDNS: %s, port %u", inst_name, mc.port);
	return 0;
}
