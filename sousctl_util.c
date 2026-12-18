/*
 * sousctl_util.c -- the parts of sousctl that need no cooker (see
 * sousctl_util.h).  Moved out of sousctl.c unchanged on 2026-12-03.
 *
 * Copyright (c) 2026 David Walther.  ISC licence: see COPYING.
 */
#include "config.h"   /* first: the feature-test macros configure chose */
#include "sousctl_util.h"
#include "sa.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void
copy_trunc(char *dst, size_t dstsz, const char *src)
{
        size_t n;

        if (!dst || dstsz == 0)
                return;
        if (!src) {
                dst[0] = '\0';
                return;
        }
        n = strlen(src);
        if (n >= dstsz)
                n = dstsz - 1;
        memcpy(dst, src, n);
        dst[n] = '\0';
}

const char *
fault_bits_str(int code, char *buf, size_t bufsz)
{
        static const char *labels[8] = {
                "powered-on",
                "E2 dry-run/low-water",
                "E3 overheat",
                "E4", "E5", "E6", "E7", "E8",
        };
        sa_t a = { 0 };

        if (!buf || bufsz == 0)
                return buf;
        if (code == 0) {
                copy_trunc(buf, bufsz, "no response (raw 0x00)");
                return buf;
        }
        sa_cats(&a, "raw 0x");
        sa_catx2(&a, (unsigned)code & 0xffu);
        sa_cats(&a, " =");
        for (int b = 0; b < 8; b++) {
                if (code & (1 << b)) {
                        sa_cats(&a, " [bit ");
                        sa_catu(&a, (unsigned long long)b);
                        sa_cats(&a, ": ");
                        sa_cats(&a, labels[b]);
                        sa_catc(&a, ']');
                }
        }
        copy_trunc(buf, bufsz, a.s);
        sa_free(&a);
        return buf;
}

double c_to_f(double c) { return c * 9.0 / 5.0 + 32.0; }

double f_to_c(double f) { return (f - 32.0) * 5.0 / 9.0; }

/*
 * Normalise a MAC address string to a compact hex form for comparison.
 * "00:11:22:33:44:55" and "00-33-7A-78-47-28" both become
 * "001122334455".
 */
void
mac_normalise(const char *raw, char *out, size_t outsz)
{
        size_t n = 0;
        if (outsz == 0)
                return;
        for (const char *p = raw; *p && n < outsz - 1; p++)
                if (*p != ':' && *p != '-' && *p != ' ' && *p != '\t')
                        out[n++] = (char)tolower((unsigned char)*p);
        out[n] = '\0';
}

/*
 * Match a line of `arp -a` output against a normalised MAC.
 * Format varies by OS:
 *   macOS/BSDs: ? (192.168.1.50) at 00:11:22:33:44:55 on en0 ...
 *   Windows:    192.168.1.50        00-11-22-33-44-55     dynamic
 * Also handles the /proc/net/arp format for Linux native.
 */
/* a dotted IPv4 address, four numbers 0 to 255 */
static bool
is_ipv4(const char *s)
{
        int a, b, c, d, n = -1;
        if (s[0] < '0' || s[0] > '9')
                return false;
        if (sscanf(s, "%3d.%3d.%3d.%3d%n", &a, &b, &c, &d, &n) != 4 || n < 0 || s[n])
                return false;
        return a < 256 && b >= 0 && b < 256 && c >= 0 && c < 256 && d >= 0 && d < 256;
}

bool
arp_line_match(const char *line, const char *mac_norm, char *ip_out, size_t ipsz)
{
        char ip[64] = {0}, hw[64] = {0}, hw_norm[48] = {0};
        int n;

        /* /proc/net/arp format: IP hw_type flags HW_addr mask device */
        n = sscanf(line, "%63s %*s %*s %63s", ip, hw);
        if (n == 2 && is_ipv4(ip) && hw[0]) {
                mac_normalise(hw, hw_norm, sizeof(hw_norm));
                if (strcmp(mac_norm, hw_norm) == 0) {
                        copy_trunc(ip_out, ipsz, ip);
                        return true;
                }
        }

        /* Windows `arp -a` format: IP  HW-addr  type */
        n = sscanf(line, "%63s %63s %*s", ip, hw);
        if (n == 2 && strchr(hw, '-') && is_ipv4(ip)) {
                mac_normalise(hw, hw_norm, sizeof(hw_norm));
                if (strcmp(mac_norm, hw_norm) == 0) {
                        copy_trunc(ip_out, ipsz, ip);
                        return true;
                }
        }

        /* macOS/BSD `arp -a` format: ? (ip) at hw on if */
        ip[0] = '\0';
        {
                const char *lp = strchr(line, '(');
                if (lp) {
                        lp++;
                        const char *rp = strchr(lp, ')');
                        if (rp && rp > lp) {
                                size_t len = (size_t)(rp - lp);
                                if (len < sizeof(ip)) {
                                        memcpy(ip, lp, len);
                                        ip[len] = '\0';
                                }
                        }
                }
                if (is_ipv4(ip)) {
                        const char *at = strstr(line, " at ");
                        if (at) {
                                at += 4;
                                sscanf(at, "%63s", hw);
                                mac_normalise(hw, hw_norm, sizeof(hw_norm));
                                if (strcmp(mac_norm, hw_norm) == 0) {
                                        copy_trunc(ip_out, ipsz, ip);
                                        return true;
                                }
                        }
                }
        }

        return false;
}

int
parse_temp(const char *s, bool *ok)
{
        char unit = 0;
        double val;
        *ok = false;
        if (!s || !*s) return 0;
        char tail[8] = {0};
        if (sscanf(s, "%lf%7s", &val, tail) < 1) return 0;
        if (tail[0]) {
                unit = (char)toupper((unsigned char)tail[0]);
                if (tail[1]) return 0;
        }
        if (unit == 'F')
                val = f_to_c(val);
        else if (unit != 0 && unit != 'C')
                return 0;
        /* the cooker's range; NaN and infinities fail these too */
        if (!(val >= 0.0 && val <= TEMP_MAX / 10.0))
                return 0;
        *ok = true;
        return (int)round(val * 10.0);
}

int
parse_duration(const char *s, bool *ok)
{
        long f[3];
        int nf = 0;
        const char *p = s;
        *ok = false;
        if (!s || !*s) return 0;
        /* one to three fields of digits, separated by colons, and nothing else */
        for (;;) {
                long v = 0;
                int digits = 0;
                while (*p >= '0' && *p <= '9' && digits < 7) {
                        v = v * 10 + (*p++ - '0');
                        digits++;
                }
                if (digits == 0 || (*p >= '0' && *p <= '9'))
                        return 0;
                f[nf++] = v;
                if (*p == '\0')
                        break;
                if (*p != ':' || nf == 3)
                        return 0;
                p++;
        }
        long secs;
        if (nf == 3) {                          /* H:MM:SS */
                if (f[1] >= 60 || f[2] >= 60) return 0;
                secs = f[0] * 3600 + f[1] * 60 + f[2];
        } else if (nf == 2) {                   /* M:SS */
                if (f[1] >= 60) return 0;
                secs = f[0] * 60 + f[1];
        } else                                  /* minutes */
                secs = f[0] * 60;
        if (secs > DURATION_MAX_MIN * 60L)
                return 0;
        *ok = true;
        return (int)secs;
}

/* Locate `"<dp>" : <value>` in JSON and return a pointer to the value token. */
static const char *
find_dp_colon(const char *json, const char *dp)
{
        size_t dplen;
        const char *p;

        if (!json || !dp)
                return NULL;
        dplen = strlen(dp);
        for (p = strchr(json, '"'); p; p = strchr(p + 1, '"')) {
                if (strncmp(p + 1, dp, dplen) != 0 || p[1 + dplen] != '"')
                        continue;
                p += dplen + 2;
                while (*p == ' ' || *p == '\t')
                        p++;
                if (*p != ':')
                        continue;
                p++;
                while (*p == ' ' || *p == '\t')
                        p++;
                return p;
        }
        return NULL;
}

/* The boolean value of DP in a status JSON string: 0, or -1 when absent or not bool. */
int
parse_dp_bool(const char *json, const char *dp, bool *out)
{
        const char *p = find_dp_colon(json, dp);

        if (!p || !out)
                return -1;
        if (strncmp(p, "true", 4) == 0 && !isalnum((unsigned char)p[4]) && p[4] != '_') {
                *out = true;
                return 0;
        }
        if (strncmp(p, "false", 5) == 0 && !isalnum((unsigned char)p[5]) && p[5] != '_') {
                *out = false;
                return 0;
        }
        return -1;
}

/* The integer value of DP in a status JSON string: 0, or -1 when absent. */
int
parse_dp_int(const char *json, const char *dp, int *out)
{
        const char *p = find_dp_colon(json, dp);

        if (!p || !out)
                return -1;
        if (*p != '-' && (*p < '0' || *p > '9'))
                return -1;
        *out = (int)strtol(p, NULL, 10);
        return 0;
}

/*
 * Extract DP 104 (current water temperature) from a status JSON string.
 * Returns Celsius * 10 on success, or -1 if the value is not found.
 */
int
parse_dp104(const char *json)
{
        int v;
        return parse_dp_int(json, "104", &v) == 0 ? v : -1;
}

/*
 * Extract DP 102 (status string) from a status JSON string.
 * Writes up to bufsz-1 chars into buf, returns buf on success or NULL.
 */
const char *
parse_dp102(const char *json, char *buf, size_t bufsz)
{
        const char *p = strstr(json, "\"102\"");
        if (!p) return NULL;
        p = strchr(p, ':');
        if (!p) return NULL;
        p++;                                    /* past the colon */
        while (*p == ' ')
                p++;
        if (*p != '"') return NULL;
        p++;
        const char *end = strchr(p, '"');
        if (!end) return NULL;
        size_t len = (size_t)(end - p);
        if (len >= bufsz) len = bufsz - 1;
        memcpy(buf, p, len);
        buf[len] = '\0';
        return buf;
}

/*
 * Extract DP 107 (fault bitfield) from a status JSON string.
 * Returns the raw fault code, or 0 if not found.
 */
int
parse_dp107(const char *json)
{
        int v;
        return parse_dp_int(json, "107", &v) == 0 ? v : 0;
}

/* WANT, or no more than LEAD_MAX above the water when it is below that
   (ACTUAL < 0: not known, so WANT) */
int
lead_limited(int want, int actual)
{
        if (actual >= 0 && want > actual + LEAD_MAX)
                return actual + LEAD_MAX;
        return want;
}

void
lock_path(const char *device_id, char *path, size_t size)
{
        const char *rt = getenv("XDG_RUNTIME_DIR");
        sa_t a = { 0 };

        if (!path || size == 0)
                return;
        if (rt && rt[0] == '/') {
                sa_cats(&a, rt);
                sa_cats(&a, "/sousctl-");
        } else {
                sa_cats(&a, "/tmp/sousctl-");
                sa_catu(&a, (unsigned long)getuid());
                sa_catc(&a, '-');
        }
        for (size_t k = 0; device_id[k] && k < 128; k++)
                sa_catc(&a, isalnum((unsigned char)device_id[k])
                    ? device_id[k] : '_');
        sa_cats(&a, ".lock");
        copy_trunc(path, size, a.s);
        sa_free(&a);
}
