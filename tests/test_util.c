/*
 * test_util.c -- the parts of sousctl that need no cooker (sousctl_util.c).
 *
 * ck() pins what sousctl does today.  xf() states what it SHOULD do where
 * it does not yet: an expected failure, listed as XFAIL; when a fix makes
 * one pass it is reported as XPASS and the test fails, so that the fix
 * moves it to ck() in the same commit.
 *
 * Copyright (c) 2026 David Walther.  ISC licence: see COPYING.
 */
#include "config.h"   /* first: the feature-test macros configure chose */
#include "sousctl_util.h"
#include "sa.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int n, bad, xfail;

static void
ck(const char *what, int ok)
{
	n++;
	if (ok)
		printf("  ok    %s\n", what);
	else {
		printf("  FAIL  %s\n", what);
		bad++;
	}
}

static void
xf(const char *what, int ok)
{
	n++;
	if (ok) {
		printf("  XPASS %s (fixed: move it to ck)\n", what);
		bad++;
	} else {
		printf("  xfail %s\n", what);
		xfail++;
	}
}

static int
temp_is(const char *s, int want)
{
	bool ok;
	int v = parse_temp(s, &ok);
	return ok && v == want;
}

static int
temp_refused(const char *s)
{
	bool ok;
	parse_temp(s, &ok);
	return !ok;
}

static int
dur_is(const char *s, int want)
{
	bool ok;
	int v = parse_duration(s, &ok);
	return ok && v == want;
}

static int
dur_refused(const char *s)
{
	bool ok;
	parse_duration(s, &ok);
	return !ok;
}

/* fault_bits_str into the first 64 bytes of a bigger array: nothing beyond them touched */
static int
fault_fits(int code, char *out)
{
	char buf[256];
	memset(buf, '#', sizeof buf);
	fault_bits_str(code, buf, 64);
	for (size_t i = 64; i < sizeof buf; i++)
		if (buf[i] != '#')
			return 0;
	if (!memchr(buf, '\0', 64))
		return 0;
	if (out)
		strcpy(out, buf);
	return 1;
}

static int
arp_finds(const char *line, const char *want_ip)
{
	char ip[64] = { 0 };
	return arp_line_match(line, "001122334455", ip, sizeof ip) && strcmp(ip, want_ip) == 0;
}

int
main(void)
{
	char buf[256], path[512];
	bool ok;
	int v;

	printf("temperatures\n");
	ck("50C", temp_is("50C", 500));
	ck("50c", temp_is("50c", 500));
	ck("122F", temp_is("122F", 500));
	ck("37.5, Celsius by default", temp_is("37.5", 375));
	ck("68F rounds to 20.0", temp_is("68F", 200));
	ck("50Q refused", temp_refused("50Q"));
	ck("50CC refused", temp_refused("50CC"));
	ck("empty refused", temp_refused(""));
	ck("a word refused", temp_refused("warm"));
	ck("99C refused (the cooker's target is 0 to 96.0 C)", temp_refused("99C"));
	ck("96.0C, the most", temp_is("96.0C", 960));
	ck("96.1C refused", temp_refused("96.1C"));
	ck("204.8F, the most in Fahrenheit", temp_is("204.8F", 960));
	ck("0C, the least", temp_is("0C", 0));
	ck("-5C refused", temp_refused("-5C"));
	ck("nan refused", temp_refused("nan"));
	ck("inf refused", temp_refused("inf"));
	ck("1e9 refused", temp_refused("1e9"));

	printf("times\n");
	ck("45: minutes", dur_is("45", 2700));
	ck("5:00: M:SS", dur_is("5:00", 300));
	ck("1:30:00: H:MM:SS", dur_is("1:30:00", 5400));
	ck("0:30", dur_is("0:30", 30));
	ck("5:60 refused", dur_refused("5:60"));
	ck("1:60:00 refused", dur_refused("1:60:00"));
	ck("xx refused", dur_refused("xx"));
	ck("empty refused", dur_refused(""));
	ck("45x refused", dur_refused("45x"));
	ck("5:00abc refused", dur_refused("5:00abc"));
	ck("999999:00:00 refused (overflows an int)", dur_refused("999999:00:00"));
	ck("100:00:00 refused (the cooker's timer is at most 5999 minutes)", dur_refused("100:00:00"));
	ck("99:59:00, the most", dur_is("99:59:00", 5999 * 60));
	ck("5999 minutes, the most", dur_is("5999", 5999 * 60));
	ck("6000 refused", dur_refused("6000"));
	ck("-5 refused", dur_refused("-5"));
	ck("+5 refused", dur_refused("+5"));
	ck("1:2:3:4 refused", dur_refused("1:2:3:4"));
	ck(":30 refused", dur_refused(":30"));
	ck("5: refused", dur_refused("5:"));
	ck("05:00 (a leading zero)", dur_is("05:00", 300));

	printf("fault bits of dp 107\n");
	ck("0: no response", fault_fits(0, buf) && strcmp(buf, "no response (raw 0x00)") == 0);
	ck("1: powered on", fault_fits(1, buf) && strcmp(buf, "raw 0x01 = [bit 0: powered-on]") == 0);
	ck("3: E2", fault_fits(3, buf) && strstr(buf, "[bit 1: E2 dry-run/low-water]") != NULL);
	ck("0x0f stays inside a 64-byte buffer", fault_fits(0x0f, buf));
	ck("  and begins as it would", strncmp(buf, "raw 0x0f = [bit 0: powered-on] [bit 1: E2", 41) == 0);
	ck("0xff stays inside a 64-byte buffer", fault_fits(0xff, NULL));
	ck("0xff whole in 256 bytes", fault_bits_str(0xff, path, sizeof path) && strstr(path, "[bit 7: E8]") != NULL);

	printf("MAC addresses and ARP tables\n");
	memset(buf, 0, sizeof buf);
	mac_normalise("00:11:22:33:44:55", buf, sizeof buf);
	ck("00:11:22:33:44:55 into a zeroed buffer", strcmp(buf, "001122334455") == 0);
	memset(buf, 0, sizeof buf);
	mac_normalise("00-11-22-33-44-55", buf, sizeof buf);
	ck("00-11-22-33-44-55", strcmp(buf, "001122334455") == 0);
	memset(buf, 'x', sizeof buf);
	buf[sizeof buf - 1] = 0;
	mac_normalise("AA:BB:CC:DD:EE:FF", buf, sizeof buf);
	ck("into a buffer that was not zeroed", strcmp(buf, "aabbccddeeff") == 0);
	mac_normalise("00:11:22:33:44:55", buf, 5);
	ck("cut to the buffer", strcmp(buf, "0011") == 0);
	ck("/proc/net/arp", arp_finds("192.168.1.50     0x1         0x2         00:11:22:33:44:55     *        eth0", "192.168.1.50"));
	ck("Windows arp -a", arp_finds("  192.168.1.50          00-11-22-33-44-55     dynamic", "192.168.1.50"));
	ck("BSD arp -a", arp_finds("? (192.168.1.50) at 00:11:22:33:44:55 on en0 ifscope [ethernet]", "192.168.1.50"));
	ck("another MAC: no", !arp_finds("192.168.1.51     0x1         0x2         00:11:22:33:44:56     *        eth0", "x"));
	ck("macOS arp -a, a host name in front", arp_finds("router.lan (192.168.1.50) at 00:11:22:33:44:55 on en0 ifscope [ethernet]", "192.168.1.50"));
	ck("Windows, an address with a bad number: no", !arp_finds("  192.168.1.500         00-11-22-33-44-55     dynamic", "x"));
	ck("a header line: no", !arp_finds("IP address       HW type     Flags       HW address            Mask     Device", "x"));

	printf("replies\n");
	const char *j = "{\"dps\":{\"101\":true,\"102\":\"working\",\"103\":500,\"104\":487,\"107\":3,\"108\":false}}";
	bool bv = false;
	ck("dp 103", parse_dp_int(j, "103", &v) == 0 && v == 500);
	ck("dp 101 bool true (108=false follows)", parse_dp_bool(j, "101", &bv) == 0 && bv);
	ck("dp 108 bool false", parse_dp_bool(j, "108", &bv) == 0 && !bv);
	ck("dp 101 after space", parse_dp_bool("{\"101\": false}", "101", &bv) == 0 && !bv);
	ck("dp 101 absent", parse_dp_bool(j, "105", &bv) == -1);
	ck("dp 103 (int): not a bool", parse_dp_bool(j, "103", &bv) == -1);
	ck("dp 101 truex: not a bool", parse_dp_bool("{\"101\":truex}", "101", &bv) == -1);
	ck("dp 101 (a boolean): not an integer", parse_dp_int(j, "101", &v) == -1);
	ck("dp 105 absent", parse_dp_int(j, "105", &v) == -1);
	ck("dp 104", parse_dp104(j) == 487);
	ck("dp 104 absent: -1", parse_dp104("{\"dps\":{}}") == -1);
	ck("dp 107", parse_dp107(j) == 3);
	ck("dp 107 absent: 0", parse_dp107("{\"dps\":{}}") == 0);
	ck("dp 102, the status", parse_dp102(j, buf, sizeof buf) && strcmp(buf, "working") == 0);
	ck("dp 102 after a space", parse_dp102("{\"102\": \"stop\"}", buf, sizeof buf) && strcmp(buf, "stop") == 0);
	ck("dp 102 cut to the buffer", parse_dp102(j, buf, 4) && strcmp(buf, "wor") == 0);
	ck("dp 102 absent: NULL", parse_dp102("{\"dps\":{}}", buf, sizeof buf) == NULL);
	ck("dp 102 null: NULL", parse_dp102("{\"102\":null}", buf, sizeof buf) == NULL);

	printf("the windup lead\n");
	ck("far below: water + 1.0", lead_limited(500, 400) == 410);
	ck("just over the lead: water + 1.0", lead_limited(500, 489) == 499);
	ck("close: the target", lead_limited(500, 490) == 500);
	ck("above: the target", lead_limited(500, 520) == 500);
	ck("water unknown: the target", lead_limited(500, -1) == 500);

	printf("units\n");
	ck("100 C is 212 F", fabs(c_to_f(100) - 212) < 1e-9);
	ck("212 F is 100 C", fabs(f_to_c(212) - 100) < 1e-9);

	printf("the lock's name\n");
	setenv("XDG_RUNTIME_DIR", "/run/user/1000", 1);
	lock_path("ab-c.1", path, sizeof path);
	ck("in $XDG_RUNTIME_DIR, the id made safe", strcmp(path, "/run/user/1000/sousctl-ab_c_1.lock") == 0);
	setenv("XDG_RUNTIME_DIR", "relative", 1);
	lock_path("abc", path, sizeof path);
	snprintf(buf, sizeof buf, "/tmp/sousctl-%lu-abc.lock", (unsigned long)getuid());
	ck("a relative $XDG_RUNTIME_DIR: /tmp, with the uid", strcmp(path, buf) == 0);
	unsetenv("XDG_RUNTIME_DIR");
	lock_path("abc", path, sizeof path);
	ck("none: /tmp, with the uid", strcmp(path, buf) == 0);

	printf("stralloc\n");
	{
		sa_t a = { 0 };
		ck("sa_copys", sa_copys(&a, "hello") && a.len == 5 && strcmp(a.s, "hello") == 0);
		ck("sa_catb", sa_catb(&a, " world!", 6) && strcmp(a.s, "hello world") == 0);
		ck("sa_catc", sa_catc(&a, ':') && strcmp(a.s, "hello world:") == 0);
		ck("sa_catu", sa_catu(&a, 42) && strcmp(a.s, "hello world:42") == 0);
		ck("sa_cati negative", sa_cati(&a, -7) && strcmp(a.s, "hello world:42-7") == 0);
		ck("sa_catx2", sa_catc(&a, ':') && sa_catx2(&a, 0x0f) && strcmp(a.s, "hello world:42-7:0f") == 0);
		ck("sa_cats grow past 64",
		   sa_cats(&a, "01234567890123456789012345678901234567890123456789")
		   && a.cap >= 128 && a.len == 69);
		sa_free(&a);
		ck("sa_free zeroes fields", a.s == NULL && a.len == 0 && a.cap == 0);
	}

	(void)ok;
	(void)xf;                       /* none expected now; kept for the next */
	printf("%d checks, %d failures, %d expected failures\n", n, bad, xfail);
	return bad != 0;
}
