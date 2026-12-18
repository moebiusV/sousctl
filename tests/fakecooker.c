/*
 * fakecooker.c -- a pretend Inkbird ISV-300W for sousctl's tests: a Tuya
 * device speaking protocol 3.3 on 127.0.0.1:6668 (seatuya v1 cannot be
 * told another port), with the cooker's data points and a little of its
 * behaviour.
 *
 *     fakecooker -k KEY -l LOG [-w WATER] [-r RATE] [-d DROPS] [-o OFFS] [-e N] [-E N] [-F] [-t SECS]
 *
 *   -k KEY    the local key (16 bytes), as in the test's seatuya.conf
 *   -l LOG    every request, a line each: "QUERY", "CONTROL 103=500", ...
 *   -w WATER  the water's temperature to start with, tenths of a degree C
 *             (default 200)
 *   -r RATE   how far the water moves toward the target at each status
 *             query while the cooker is on, tenths of a degree; 0 (the
 *             default): it is at the target at once
 *   -d DROPS  the first DROPS writes of the target (dp 103) are ignored,
 *             as a busy cooker drops them; -1: all of them
 *   -o OFFS   the first OFFS writes of power off (dp 101 false) are
 *             ignored, the same way
 *   -e N      after N status queries with the cooker on, E2 (low water),
 *             once: bit 1 of dp 107 set, and the cooker turns itself off,
 *             as the real one does; turning it on clears it
 *   -E N      after N status queries with the cooker on, E3 (overheat),
 *             once: bit 2 of dp 107 set, cooker off; turning on does NOT clear it
 *   -F        Fahrenheit mode (dp 108 = false)
 *   -t SECS   exit after SECS seconds (default 120), so a test never hangs
 *
 * It prints "ready" on the standard output when it listens.  It serves up
 * to four connections at once, as the real cooker answers a second one
 * (tested 2026-12-03); they share one state.
 *
 * The frames, as seatuya v1's tuyapp builds and reads them
 * (deps/tuyapp/src/tuyaAPI33.cpp):
 *   request:  000055aa seq cmd len | ["3.3" + 12 zero bytes, unless cmd is
 *             10 or 18] AES-ECB(payload) | crc32 0000aa55
 *   reply:    000055aa seq cmd len | retcode(0) ["3.3" + 12] AES-ECB(json)
 *             | crc32 0000aa55
 * Every reply carries a payload: tuyapp skips a read shorter than 30
 * bytes, which an empty acknowledgement is.
 *
 * Copyright (c) 2026 David Walther.  ISC licence: see COPYING.
 */
#include "config.h"   /* first: the feature-test macros configure chose */
#include "vendor/aes.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { CMD_CONTROL = 7, CMD_STATUS = 8, CMD_HEART_BEAT = 9, CMD_DP_QUERY = 10, CMD_UPDATEDPS = 18 };
enum { PORT = 6668, MAXFRAME = 4096, MAXCLIENTS = 4 };

struct client {
	int fd;
	uint8_t buf[MAXFRAME];
	size_t have;
};

static struct {
	int power;          /* dp 101 */
	int target;         /* dp 103, tenths C */
	int water;          /* dp 104, tenths C */
	int timer;          /* dp 105, minutes */
	int fault;          /* dp 107: bit 0 power available, bit 1 E2 */
	int celsius;        /* dp 108 */
} st = { 0, 500, 200, 0, 1, 1 };

static uint8_t key[16];
static FILE *reqlog;
static int rate, drops, offdrops, e2_after = -1, e3_after = -1, queries_on;

static uint32_t
crc32(const uint8_t *p, size_t n)
{
	uint32_t c = 0xFFFFFFFFu;
	for (size_t i = 0; i < n; i++) {
		c ^= p[i];
		for (int k = 0; k < 8; k++)
			c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
	}
	return ~c;
}

static void
put32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint32_t
get32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/* AES-128-ECB with PKCS#7 padding; the length written */
static size_t
frame_encrypt(const char *text, uint8_t *out)
{
	struct AES_ctx ctx;
	size_t n = strlen(text), pad = 16 - n % 16;
	memcpy(out, text, n);
	memset(out + n, (int)pad, pad);
	AES_init_ctx(&ctx, key);
	for (size_t i = 0; i < n + pad; i += 16)
		AES_ECB_encrypt(&ctx, out + i);
	return n + pad;
}

/* the plain text, NUL-terminated, or NULL */
static char *
frame_decrypt(const uint8_t *in, size_t n)
{
	struct AES_ctx ctx;
	if (n == 0 || n % 16)
		return NULL;
	char *out = malloc(n + 1);
	if (!out)
		return NULL;
	memcpy(out, in, n);
	AES_init_ctx(&ctx, key);
	for (size_t i = 0; i < n; i += 16)
		AES_ECB_decrypt(&ctx, (uint8_t *)out + i);
	size_t pad = (uint8_t)out[n - 1];
	if (pad < 1 || pad > 16)
		pad = 0;
	out[n - pad] = 0;
	return out;
}

static const char *
status_text(void)
{
	return !st.power ? "stop" : st.water >= st.target - 5 ? "complete" : "working";
}

/* the whole state as the cooker's dps */
static void
dps_json(char *buf, size_t cap)
{
	snprintf(buf, cap, "{\"101\":%s,\"102\":\"%s\",\"103\":%d,\"104\":%d,\"105\":%d,\"106\":0,"
	    "\"107\":%d,\"108\":%s,\"109\":0,\"110\":0}", st.power ? "true" : "false", status_text(),
	    st.target, st.water, st.timer, st.fault, st.celsius ? "true" : "false");
}

static int
send_frame(int fd, uint32_t seq, int cmd, const char *json, int version_header)
{
	uint8_t f[MAXFRAME];
	size_t p = 20;
	if (strlen(json) > MAXFRAME - 80)
		return -1;
	put32(f, 0x000055aa);
	put32(f + 4, seq);
	put32(f + 8, (uint32_t)cmd);
	put32(f + 16, 0);                       /* retcode */
	if (version_header) {
		memset(f + p, 0, 15);
		memcpy(f + p, "3.3", 3);
		p += 15;
	}
	p += frame_encrypt(json, f + p);
	put32(f + 12, (uint32_t)(p + 8 - 16));
	put32(f + p, crc32(f, p));
	put32(f + p + 4, 0x0000aa55);
	p += 8;
	return write(fd, f, p) == (ssize_t)p ? 0 : -1;
}

/* the dps a CONTROL sets: "101":true, "103":500 ...; each logged and applied */
static void
apply(const char *json)
{
	const char *d = strstr(json, "\"dps\"");
	if (!d || !(d = strchr(d, '{')))
		return;
	fprintf(reqlog, "CONTROL");
	for (const char *p = d + 1; *p && *p != '}';) {
		int dp;
		char val[32];
		if (sscanf(p, " \"%d\" : %31[^,}]", &dp, val) != 2)
			break;
		fprintf(reqlog, " %d=%s", dp, val);
		if (dp == 101 && strcmp(val, "true") != 0 && offdrops != 0) {
			fprintf(reqlog, "(dropped)");
			if (offdrops > 0)
				offdrops--;
		} else if (dp == 101) {
			st.power = strcmp(val, "true") == 0;
			if (st.power)
				st.fault &= ~2;                 /* on, in water: E2 clears */
		} else if (dp == 103) {
			if (drops != 0) {
				fprintf(reqlog, "(dropped)");
				if (drops > 0)
					drops--;
			} else
				st.target = atoi(val);
		} else if (dp == 105)
			st.timer = atoi(val);
		else if (dp == 108)
			st.celsius = strcmp(val, "true") == 0;
		const char *c = strchr(p, ',');
		if (!c)
			break;
		p = c + 1;
	}
	fprintf(reqlog, "\n");
}

static void
on_query(void)
{
	fprintf(reqlog, "QUERY\n");
	if (!st.power)
		return;
	queries_on++;
	if (e2_after >= 0 && queries_on > e2_after && !(st.fault & 2)) {
		st.fault |= 2;
		st.power = 0;                   /* the real cooker turns itself off on E2 */
		e2_after = -1;                  /* once */
		fprintf(reqlog, "E2\n");
		return;
	}
	if (e3_after >= 0 && queries_on > e3_after && !(st.fault & 4)) {
		st.fault |= 4;
		st.power = 0;                   /* overheat: stays set across power-on */
		e3_after = -1;                  /* once */
		fprintf(reqlog, "E3\n");
		return;
	}
	if (rate == 0)
		st.water = st.target;
	else if (st.water < st.target)
		st.water = st.water + rate > st.target ? st.target : st.water + rate;
	else if (st.water > st.target)
		st.water = st.water - rate < st.target ? st.target : st.water - rate;
}

/* what one client sent: read once, answer every whole frame; -1 when it has gone */
static int
serve(struct client *c)
{
	int fd = c->fd;
	uint8_t *buf = c->buf;
	ssize_t r = read(fd, buf + c->have, MAXFRAME - c->have);
	if (r <= 0)
		return -1;
	size_t have = c->have + (size_t)r;
	{
		while (have >= 24) {
			if (get32(buf) != 0x000055aa) {
				have = 0;
				break;
			}
			size_t len = get32(buf + 12), total = 16 + len;
			if (total > MAXFRAME || len < 8) {
				have = 0;
				break;
			}
			if (have < total)
				break;
			uint32_t seq = get32(buf + 4);
			int cmd = (int)get32(buf + 8);
			size_t off = 16;
			if (cmd != CMD_DP_QUERY && cmd != CMD_UPDATEDPS && memcmp(buf + off, "3.3", 3) == 0)
				off += 15;
			char *json = frame_decrypt(buf + off, total - 8 - off);
			char dps[512], reply[640];
			if (cmd == CMD_CONTROL && json) {
				apply(json);
				dps_json(dps, sizeof dps);
				snprintf(reply, sizeof reply, "{\"devId\":\"fake\",\"dps\":%s,\"t\":%ld}", dps,
				    (long)time(NULL));
				send_frame(fd, seq, CMD_STATUS, reply, 1);
			} else if (cmd == CMD_DP_QUERY) {
				on_query();
				dps_json(dps, sizeof dps);
				snprintf(reply, sizeof reply, "{\"devId\":\"fake\",\"dps\":%s}", dps);
				send_frame(fd, seq, CMD_DP_QUERY, reply, 0);
			} else if (cmd == CMD_HEART_BEAT) {
				fprintf(reqlog, "HEART_BEAT\n");
				send_frame(fd, seq, CMD_HEART_BEAT, "{}", 0);
			} else
				fprintf(reqlog, "COMMAND %d%s\n", cmd, json ? "" : " (not decrypted)");
			fflush(reqlog);
			free(json);
			memmove(buf, buf + total, have - total);
			have -= total;
		}
	}
	c->have = have;
	return 0;
}

int
main(int argc, char **argv)
{
	const char *keytext = NULL, *logpath = NULL;
	int ch, secs = 120, one = 1;
	struct sockaddr_in a;

	while ((ch = getopt(argc, argv, "k:l:w:r:d:o:e:E:Ft:")) != -1)
		switch (ch) {
		case 'k': keytext = optarg; break;
		case 'l': logpath = optarg; break;
		case 'w': st.water = atoi(optarg); break;
		case 'r': rate = atoi(optarg); break;
		case 'd': drops = atoi(optarg); break;
		case 'o': offdrops = atoi(optarg); break;
		case 'e': e2_after = atoi(optarg); break;
		case 'E': e3_after = atoi(optarg); break;
		case 'F': st.celsius = 0; break;
		case 't': secs = atoi(optarg); break;
		default: return 2;
		}
	if (!keytext || strlen(keytext) != 16 || !logpath) {
		fprintf(stderr, "usage: fakecooker -k KEY -l LOG [-w WATER] [-r RATE] [-d DROPS] [-o OFFS] [-e N] [-E N] [-F] [-t SECS]\n");
		return 2;
	}
	memcpy(key, keytext, 16);
	if (!(reqlog = fopen(logpath, "w"))) {
		perror(logpath);
		return 2;
	}
	int ls = socket(AF_INET, SOCK_STREAM, 0);
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	memset(&a, 0, sizeof a);
	a.sin_family = AF_INET;
	a.sin_port = htons(PORT);
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (bind(ls, (struct sockaddr *)&a, sizeof a) != 0 || listen(ls, 4) != 0) {
		fprintf(stderr, "fakecooker: 127.0.0.1:%d: %s\n", PORT, strerror(errno));
		return 3;
	}
	signal(SIGPIPE, SIG_IGN);
	alarm((unsigned)secs);          /* never outlive the test */
	printf("ready\n");
	fflush(stdout);
	static struct client cl[MAXCLIENTS];
	for (int i = 0; i < MAXCLIENTS; i++)
		cl[i].fd = -1;
	for (;;) {
		struct pollfd pf[MAXCLIENTS + 1];
		pf[0].fd = ls;
		pf[0].events = POLLIN;
		for (int i = 0; i < MAXCLIENTS; i++) {
			pf[i + 1].fd = cl[i].fd;
			pf[i + 1].events = POLLIN;
		}
		if (poll(pf, MAXCLIENTS + 1, -1) < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		for (int i = 0; i < MAXCLIENTS; i++)
			if (cl[i].fd >= 0 && (pf[i + 1].revents & (POLLIN | POLLHUP | POLLERR))
			    && serve(&cl[i]) != 0) {
				close(cl[i].fd);
				cl[i].fd = -1;
				fprintf(reqlog, "CLOSE\n");
				fflush(reqlog);
			}
		if (pf[0].revents & POLLIN) {
			int fd = accept(ls, NULL, NULL), i;
			for (i = 0; fd >= 0 && i < MAXCLIENTS && cl[i].fd >= 0; i++)
				;
			if (fd >= 0 && i == MAXCLIENTS)
				close(fd);              /* busy: as a cooker might, it hangs up */
			else if (fd >= 0) {
				cl[i].fd = fd;
				cl[i].have = 0;
				fprintf(reqlog, "CONNECT\n");
				fflush(reqlog);
			}
		}
	}
}
