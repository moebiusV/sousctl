/*
 * sousctl-diag -- diagnostic harness for sousctl + seatuya.
 *
 * Run this on the box under test and hand the ENTIRE output back to an
 * assistant.  It is written so a less-capable model has every fact it
 * needs to localise a fault: build/link info, the exact API in use, the
 * full wire trace (hex), every dp with its catalogue role, and the
 * decoded fault bits -- with plain-language notes on what each section
 * means and what "good" looks like.
 *
 * Build:
 *   cc -std=gnu17 -I. sousctl-diag.c libseatuya_catalog.a libseatuya.a -lm \
 *        -o sousctl-diag
 *
 * Usage:
 *   sousctl-diag                                    # offline self-test
 *   sousctl-diag <ip> <id> <key> [ver]              # live diagnostic
 *   sousctl-diag -o <file> <ip> <id> <key> [ver]    # live, tee to file
 *
 * All output goes to stdout; stderr is used only for fatal startup errors
 * (can't open -o file).  When -o is given, output is written to both the
 * terminal and the file — no need for script(1).
 */
#include "config.h"  /* first: the feature-test macros configure chose */
#include "seatuya.h"
#include "seatuya_class.h"      /* catalogue-driven role decoding */
#include "seatuya_overlay.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const tuya_cat_device_t tuya_cat_dev_inkbird_sousvide_cooker;

#define LINE "------------------------------------------------------------\n"

static FILE *logfile = NULL;

#define pr(...) do { \
	printf(__VA_ARGS__); \
	if (logfile) fprintf(logfile, __VA_ARGS__); \
} while(0)

static void section(const char *t) { pr("\n" LINE "== %s\n" LINE, t); }

/* ---- 1. build / environment ------------------------------------- */
static void diag_build(void)
{
	section("BUILD / ENVIRONMENT  (what was compiled)");
	pr("compiler   : %s\n",
#if defined(__clang__)
	       "clang " __clang_version__
#elif defined(__GNUC__)
	       "gcc " __VERSION__
#else
	       "unknown"
#endif
	);
	pr("C standard : %ld\n", __STDC_VERSION__);
	pr("platform   : "
#if defined(__linux__)
	       "linux"
#elif defined(__APPLE__)
	       "macos"
#elif defined(__FreeBSD__)
	       "freebsd"
#elif defined(_WIN32)
	       "windows"
#else
	       "other"
#endif
	       "\n");
	pr("overlay entries linked : %d\n", tuya_overlay_count());
	pr("note: if 'overlay entries linked' is 0 the overlay table was\n"
	       "      not linked; protocol/poll autodetection will be off.\n");
}

/* ---- 2. API surface in use -------------------------------------- */
static void diag_api(void)
{
	section("API IN USE  (native)");
	pr("sousctl is a native user of libseatuya: it binds a tuya_obj\n");
	pr("to the ISV-300W catalogue entry and reads/writes by ROLE\n");
	pr("(tuya_open/tuya_refresh/tuya_obj_get_*/tuya_climate_*).\n");
	pr("If a linker error names one of those, libseatuya.a or the\n");
	pr("catalogue archive was not linked.\n");
}

/* ---- 3. catalogue / roles for the ISV-300W ---------------------- */
static void diag_catalogue(void)
{
	const tuya_cat_device_t *c = &tuya_cat_dev_inkbird_sousvide_cooker;
	int i;
	section("CATALOGUE  (device data the class layer resolves)");
	pr("config stem : %s\n", c->config);
	pr("quirk       : %s\n", c->quirk ? "installed" : "none (generic)");
	pr("dp roles:\n");
	for (i = 0; i < (int)c->n_dps; i++) {
		const char *nm = tuya_cat_str(c, c->dps[i].name);
		pr("  dp %-4u  %s\n", c->dps[i].id, nm ? nm : "?");
	}
	pr("note: sousctl hard-codes dp numbers (103=setpoint, 104=temp,\n");
	pr("      107=fault).  They must match the rows above.\n");
}

/* ---- 4. offline self-test (no device) --------------------------- */
static void diag_selftest(void)
{
	tuya_obj_t *o;
	uint16_t dp; int32_t raw; int rc;
	section("OFFLINE SELF-TEST  (no device needed)");
	o = tuya_obj_new(NULL, &tuya_cat_dev_inkbird_sousvide_cooker);
	pr("class inferred          : %s (expect ClimateDevice)\n",
	       tuya_class_name(tuya_obj_class(o)));
	rc = tuya_climate_encode_temp(o, 55.0, &dp, &raw);
	pr("encode 55.0C            : rc=%d dp=%u raw=%d (expect 0/103/550)\n",
	       rc, dp, raw);
	pr("role temperature -> dp  : %d (expect 103)\n",
	       tuya_obj_role_dp(o, "temperature"));
	pr("role fault_code present : %s\n",
	       tuya_obj_has_role(o, "fault_code") ? "yes" : "no");
	/* decode a sample fault WITHOUT a device, proving the bit meanings
	 * (which are NOT in tuya-local's model -- they are seatuya's amend,
	 * db/amend/inkbird_sousvide_cooker.device) reached the
	 * catalogue.  0x03 = power-on + E2; 0x04 = E3. */
	{
		const char *nm[8]; int nf = tuya_bitfield_decode(
		    &tuya_cat_dev_inkbird_sousvide_cooker, "fault_code", 0x03, nm, 8), i;
		if (nf > 0) {
			pr("fault 0x03 decodes to  :");
			for (i = 0; i < nf; i++) pr(" [%s]", nm[i]);
			pr("\n   (expect E1 power-available + E2 water-level probe)\n");
		} else {
			pr("fault decode           : EMPTY -- the amend in\n"
			       "   db/amend/ did not reach the catalogue; E2/E3 names\n"
			       "   are missing.  Rebuild the catalogue.\n");
		}
	}
	tuya_obj_free(o);
	pr("note: if any 'expect' mismatches, the catalogue for this\n");
	pr("      device is wrong or stale -- regenerate it.\n");
}

/* ---- 5. live diagnostic ----------------------------------------- */
static void trace_frame(void *ctx, int tx, const unsigned char *b, int n)
{
	int i; (void)ctx;
	pr("  [%s %4d bytes]", tx ? "TX" : "RX", n);
	for (i = 0; i < n; i++) {
		if (i % 16 == 0) pr("\n    ");
		pr("%02x ", b[i]);
	}
	pr("\n");
}

static void diag_live(const char *ip, const char *id, const char *key,
                      const char *ver)
{
	tuya_device_t *d;
	tuya_obj_t *o;
	const char *js;
	const char *faults[16];
	int nf, i, on;

	section("LIVE DIAGNOSTIC  (connecting to the device)");
	pr("target ip=%s ver=%s\n", ip, ver);

	/* raw new-API path so we can trace the handshake */
	{
		enum tuya_protocol p;
		if (tuya_protocol_parse(ver, &p) != TUYA_OK) p = TUYA_PROTO_V35;
		if (tuya_new(&d, p) != TUYA_OK) { pr("FAIL: tuya_new\n"); return; }
		tuya_overlay_apply(d, "ljrmmds82n6kln4u", "inkbird_sousvide_cooker");
		tuya_set_credentials(d, id, key);
		tuya_set_timeout(d, 4000);
		tuya_set_trace(d, trace_frame, NULL);
		pr("connecting (frames traced below)...\n");
		if (tuya_connect(d, ip, 6668) != TUYA_OK) {
			pr("FAIL: connect: %s\n", tuya_errstr(tuya_errno(d)));
			pr("note: a connect timeout with NO frames above means the\n");
			pr("      ip/port is wrong or the device is unreachable.  A\n");
			pr("      timeout AFTER a TX means the key or protocol is\n");
			pr("      wrong (device ignored us).\n");
			tuya_free(d);
			return;
		}
		pr("connected, protocol=%s\n", tuya_protocol_name(tuya_protocol(d)));
	}

	o = tuya_obj_new(d, &tuya_cat_dev_inkbird_sousvide_cooker);
	if (tuya_refresh(d) != TUYA_OK)
		pr("WARN: refresh failed: %s\n", tuya_errstr(tuya_errno(d)));

	js = tuya_status_json(d);
	pr("\nstatus json: %s\n", js ? js : "(none)");

	section("DECODED STATE  (role -> value via the catalogue)");
	pr("current temp : %.1f C\n", tuya_climate_get_temp(o));
	pr("setpoint     : %.1f C\n", tuya_obj_get_num(o, "temperature"));
	on = tuya_switchable_is_on(o);
	pr("element      : %s\n", on == 1 ? "on" : on == 0 ? "off" : "unknown");
	nf = tuya_obj_flags(o, "fault_code", faults, 16);
	pr("faults       : ");
	if (nf <= 0) pr("none\n");
	else { for (i = 0; i < nf; i++) pr("%s%s", faults[i], i+1<nf?", ":"\n"); }
	pr("note: E2/low-water shows here as a named bit; 'sensor' alone\n");
	pr("      (raw 1) is normal running, not a fault.\n");

	tuya_obj_free(o);
	tuya_free(d);
}

int main(int argc, char **argv)
{
	int argi = 1, has_device = 0;
	const char *ip = NULL, *id = NULL, *key = NULL, *ver = "3.5";

	/* -o <file> before positional args: tee output to a file */
	if (argc >= 3 && strcmp(argv[1], "-o") == 0) {
		logfile = fopen(argv[2], "w");
		if (!logfile) { fprintf(stderr, "sousctl-diag: cannot open %s\n", argv[2]); return 1; }
		argi = 3;
	}

	pr("sousctl-diag: seatuya diagnostic report\n");
	pr("(hand this ENTIRE output to your assistant)\n");

	/* positional args: ip device-id local-key [version] */
	if (argc - argi >= 3) {
		ip  = argv[argi];
		id  = argv[argi+1];
		key = argv[argi+2];
		if (argc - argi >= 4) ver = argv[argi+3];
		has_device = 1;
	}

	diag_build();
	diag_api();
	diag_catalogue();
	diag_selftest();

	if (has_device)
		diag_live(ip, id, key, ver);
	else {
		section("LIVE DIAGNOSTIC");
		pr("skipped (no device args).  For a live run:\n");
		pr("  sousctl-diag [-o <file>] <ip> <device-id> <local-key> [version]\n");
	}

	pr("\n" LINE "== END OF REPORT\n" LINE);
	if (logfile) { fclose(logfile); logfile = NULL; }
	return 0;
}
