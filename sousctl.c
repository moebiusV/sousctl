/*
 * sousctl ("sue kettle") — Local Tuya controller for Inkbird sous vide.
 *
 * Usage:
 *   sousctl [-v] [-n] [-s] [-c FILE] [-i IP] COMMAND [ARGS] [COMMAND [ARGS]] ...
 *
 * Commands chain SoX-style: each command consumes its own arguments,
 * then the next word is the next command.
 *
 *   sousctl status                          read all data points
 *   sousctl read                            read current temperature
 *   sousctl temp 50C                        set target temperature
 *   sousctl ramp 25C 50C 30:00              ramp over duration
 *   sousctl hold 50C 30:00                  hold temperature
 *   sousctl off                             power off
 *
 * Chaining:
 *   sousctl ramp 25C 50C 30:00 hold 50C 30:00
 *   sousctl -v temp 122F hold 122F 1:00:00
 *
 * Temperature: NUMBER with optional C or F suffix (default: Celsius).
 *   Examples: 50C  122F  37.5
 *
 * Time: M:SS, HH:MM:SS, or bare minutes.
 *   Examples: 5:00  1:30:00  45
 *
 * Reads device credentials from $XDG_CONFIG_HOME/seatuya/seatuya.conf
 * (defaults to ~/.config/seatuya/seatuya.conf), TOML, seatuya.conf(5):
 *
 *   [sousvide]
 *   device_id = "<your device id>"
 *   local_key = "<your local key>"
 *   ip        = "<device IP or hostname>"
 *   version   = "3.5"
 *
 * Copyright (c) 2026 David Walther.  ISC licence: see COPYING.
 */

#include "config.h"   /* first: the feature-test macros configure chose */
#include <seatuya.h>
#include "sousctl_util.h"
#include "sa.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

/* ------------------------------------------------------------------ */
/*  Globals                                                            */
/* ------------------------------------------------------------------ */

static bool verbose = false;
static char override_ip[256] = {0};
static time_t start_time;
static volatile sig_atomic_t g_interrupted = 0;
static volatile sig_atomic_t g_signal = 0;      /* the first one, for the exit status */

static void
vlog(const char *fmt, ...)
{
        if (!verbose) return;
        time_t now = time(NULL);
        struct tm *lt = localtime(&now);
        fprintf(stderr, "[%02d:%02d:%02d] ",
            lt->tm_hour, lt->tm_min, lt->tm_sec);
        va_list ap;
        va_start(ap, fmt);
        vfprintf(stderr, fmt, ap);
        va_end(ap);
}

static void
tprintf(const char *fmt, ...)
{
        time_t now = time(NULL);
        struct tm *lt = localtime(&now);
        fprintf(stdout, "[%02d:%02d:%02d] ",
            lt->tm_hour, lt->tm_min, lt->tm_sec);
        va_list ap;
        va_start(ap, fmt);
        vprintf(fmt, ap);
        va_end(ap);
}

/* ------------------------------------------------------------------ */
/*  Inkbird sous vide DPS mapping                                      */
/* ------------------------------------------------------------------ */

enum inkbird_dps {
        DPS_POWER        = 101,   /* bool: on/off                       */
        DPS_STATUS       = 102,   /* string: "stop"/"working"/"complete" */
        DPS_TARGET_TEMP  = 103,   /* int: target temp * 10 (Celsius)    */
        DPS_CURRENT_TEMP = 104,   /* int: water temp * 10 (Celsius)     */
        DPS_TIMER        = 105,   /* int: timer duration in minutes     */
        DPS_TIME_LEFT    = 106,   /* int: remaining minutes             */
        DPS_FAULT        = 107,   /* int: fault code                    */
        DPS_TEMP_UNIT    = 108,   /* bool: true=C, false=F              */
        DPS_RECIPE       = 109,   /* int: recipe number                  */
        DPS_TEMP_CAL     = 110    /* int: calibration offset * 10       */
};

/* Temperature tolerance for catch-up waiting - 0.5 C.  The Inkbird
   PID typically settles within this band. */
static const int DPS_TOLERANCE     = 5;

/* THE POLLING KNOB (the author, 2026-12-03: "one knob").  Every regular
   read of the cooker waits this long between reads: the wait for the water,
   the checks in a hold, circulate, the steps of a ramp, the windup reset's
   length, and the checks while an E2 is waited out.  Set it to 10, 15, 30
   or 60 and all of them follow.  Not polling, so not this: the retries
   after a write the cooker did not take (1, 2, 4, 8 s), the 2 s checks in
   the 10 s after an E2 restart (the cooker re-faults within 0.4 s), and
   the short settling pauses after power on. */
static const int POLL_INTERVAL_SEC = 20;

/* Windup guards (2026-12-03).  A big load (July: some 40 L) cannot follow a
   ramp: the cooker runs flat out with the water far below its target, its
   PID's integral piles up, and when the water arrives the cooker keeps
   heating -- even after the target is lowered -- until it has overshot.
   Two guards, in Celsius * 10:
     LEAD_MAX   the target is never set more than this above the water, so
                the cooker never sees a large error to wind up on;
     OVERSHOOT_GUARD  in a hold, water this far over the target turns the
                heater off until it is back at the target (which very
                likely also clears the cooker's accumulated integral). */
/* LEAD_MAX (1.0 C) is in sousctl_util.h, with lead_limited */
static const int OVERSHOOT_GUARD   = 5;

/* Unwinding in a heating ramp (the author, 2026-12-03: a target that rose
   with the water did not stop the windup in July, so "the occasional 20
   second reset").  The reset sets the target UNWIND_DROP below the water
   for one poll (POLL_INTERVAL_SEC), so the cooker's controller sees a negative error and lets
   go of what it has piled up; then the ramp resumes.

   While a heating ramp lags (its target held to LEAD_MAX above the water)
   the reset is done when the water comes within DPS_TOLERANCE (0.5 C) of
   the lead-limited target set at the step before, and in any case every
   UNWIND_EVERY seconds (5 minutes: the assistant's choice, details tbd with
   the recorder).  A ramp the water keeps up with never sees a large error,
   and would be reset at every step, so it is not.  On arrival within
   DPS_TOLERANCE of a heating ramp's end it is done once more. */
static const int UNWIND_DROP       = 5;
static const int UNWIND_EVERY      = 300;

/* Fault recovery: probe backoff schedule in seconds, capped at last value.
   E2 (dry-run / low-water) is auto-recoverable with unlimited attempts.
   Non-E2 faults get at most MAX_NON_E2_PROBES attempts then alarm. */
static const int PROBE_BACKOFF[]   = {30, 60, 120};
static const int PROBE_BACKOFF_CAP = 120;
static const int PROBE_WINDOW_SEC  = 10;
static const int MAX_NON_E2_PROBES = 2;

/* DP 107 fault bitfield (confirmed by tuya-local YAML).
   Bit 0: sensor flag — device alive and reporting (always set when
          powered on; does NOT indicate a fault).
   Bit 1: E2 — dry-run / low-water
   Bit 2: E3 — overheat / thermal cutoff
   Bits 3-7: reserved (not observed on ISV-300W)
   Only bits 1-7 indicate faults.  Bit 0 alone (raw 0x01) = normal.
   Transitions seen: 1->3 (fault triggered), 3->1 (fault cleared). */
static const int FAULT_E2_MASK     = 2;
static const int FAULT_ANY_MASK    = 0xfe;


/* Temperature heuristic: if bath temp rises within this many decicelsius
   of the pre-fault temperature while faulted, the stick is probably
   re-immersed — probe immediately. */
static const int REIMMERSE_DELTA   = 30;  /* 3.0 C */

/* sleep SECS seconds; a count below one sleeps not at all (sleep takes
   an unsigned, and every count here is an int) */
static void
snooze(int secs)
{
        if (secs > 0)
                sleep((unsigned)secs);
}

/*
 * The cooker's answer to a round trip RC: the JSON it sent, which belongs
 * to the handle and stays good until the next call on D (seatuya.h), or
 * NULL when RC is not TUYA_OK.
 */
static const char *
answer(tuya_device_t *d, int rc)
{
        const char *j = "";

        if (rc != TUYA_OK) return NULL;
        tuya_status_json(d, &j);        /* "" when there is none */
        return j;
}

/* ask the cooker for its data points: its answer, or NULL */
static const char *
query(tuya_device_t *d)
{
        return answer(d, tuya_refresh(d));
}

/* connected again if the cooker dropped the line (it drops idle ones);
   a line that is up is left as it is */
static void
ensure_connected(tuya_device_t *d)
{
        if (tuya_fd(d) < 0)
                (void)tuya_reconnect(d);
}

static void
print_elapsed(void)
{
        time_t now = time(NULL);
        int elapsed = (int)(now - start_time);
        tprintf("elapsed %d:%02d:%02d\n",
            elapsed / 3600, (elapsed % 3600) / 60, elapsed % 60);
}

/*
 * Verified power-off with reconnect and DP-101 readback.
 * Retries up to 6 times with exponential backoff (1,2,4,8,16,32 s).
 * Returns 0 on confirmed off, -1 if unconfirmed.
 */
static int
verified_off(tuya_device_t *d)
{
        for (int i = 0; i < 6; i++) {
                ensure_connected(d);
                (void)tuya_set_bool(d, DPS_POWER, 0);
                snooze(1);
                ensure_connected(d);
                const char *s = query(d);
                bool on = true;
                if (s && parse_dp_bool(s, "101", &on) == 0 && !on) {
                        tprintf("power off — confirmed\n");
                        return 0;
                }
                /* no giving up on ^C: that is when the off matters most
                   (a second ^C still exits at once) */
                snooze(1 << i);
        }
        tprintf("ALARM: could not confirm power off"
            " — device may still be heating\n");
        return -1;
}

static void
signal_handler(int sig)
{
        if (!g_signal)
                g_signal = sig;
        if (g_interrupted++)
                _exit(1);   /* second ^C: give up immediately */
}

/* ------------------------------------------------------------------ */
/*  Config file reader                                                 */
/* ------------------------------------------------------------------ */

struct config {
        char device_id[128];
        char local_key[128];
        char ip[256];
        char mac[24];
        char version[8];
};

/* SRC into DST of SIZE bytes, whole: false (and nothing copied) when it
   does not fit, since a key, an address or a path cut short is wrong */
static bool
copy_whole(char *dst, size_t size, const char *src)
{
        size_t n = strlen(src);
        if (n >= size)
                return false;
        memcpy(dst, src, n + 1);
        return true;
}

static int
read_config(const char *path, struct config *cfg)
{
        static const char *const keys[] = {
                "device_id", "local_key", "ip", "mac", "version",
        };
        char *dst[] = { cfg->device_id, cfg->local_key, cfg->ip, cfg->mac,
            cfg->version };
        const size_t size[] = { sizeof(cfg->device_id), sizeof(cfg->local_key),
            sizeof(cfg->ip), sizeof(cfg->mac), sizeof(cfg->version) };
        tuya_conf_t *conf;
        const char *v;
        size_t i;

        memset(cfg, 0, sizeof(*cfg));
        copy_whole(cfg->version, sizeof(cfg->version), "3.5");

        /* seatuya.conf(5), read by the parser hbnf generates in libseatuya */
        if (tuya_conf_load(path, &conf) != TUYA_OK) {
                const char *why = "out of memory";

                if (conf != NULL)
                        tuya_conf_error(conf, &why);
                fprintf(stderr, "error: %s\n", why);
                tuya_conf_free(conf);
                return -1;
        }
        for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
                if (tuya_conf_get(conf, "sousvide", keys[i], &v) == TUYA_OK
                    && !copy_whole(dst[i], size[i], v)) {
                        fprintf(stderr, "error: %s: [sousvide] %s is too long"
                            " (at most %zu characters)\n", path, keys[i],
                            size[i] - 1);
                        tuya_conf_free(conf);
                        return -1;
                }
        tuya_conf_free(conf);

        if (!cfg->device_id[0] || !cfg->local_key[0] || !cfg->ip[0]) {
                fprintf(stderr, "error: missing device_id, local_key, or ip"
                    " in [sousvide] of %s\n", path);
                return -1;
        }

        return 0;
}

/* ------------------------------------------------------------------ */
/*  Helpers                                                            */
/* ------------------------------------------------------------------ */

static const char *
progname(const char *argv0)
{
        const char *p = strrchr(argv0, '/');
        return p ? p + 1 : argv0;
}




/*
 * Resolve a MAC address to an IP using the system ARP table.
 * Tries /proc/net/arp (Linux native), then `arp -a` (BSDs/macOS),
 * then powershell.exe arp -a (WSL2).  On WSL2, /proc/net/arp only
 * shows virtual interfaces, not the Windows host's LAN.
 */
static bool
scan_arp_tables(struct config *cfg, const char *mac_norm)
{
        FILE *fp;
        char line[512];

        /* 1. /proc/net/arp — Linux native, and WSL2 virtual iface */
        fp = fopen("/proc/net/arp", "r");
        if (fp) {
                if (!fgets(line, sizeof(line), fp))   /* the header */
                        line[0] = '\0';                 /* empty: no entries */
                while (fgets(line, sizeof(line), fp)) {
                        if (arp_line_match(line, mac_norm, cfg->ip,
                            sizeof(cfg->ip))) {
                                vlog("MAC %s -> %s (/proc/net/arp)\n",
                                    cfg->mac, cfg->ip);
                                fclose(fp);
                                return true;
                        }
                }
                fclose(fp);
        }

        /* 2. `arp -a` — macOS, FreeBSD, OpenBSD, NetBSD, native Linux */
        fp = popen("arp -a 2>/dev/null", "r");
        if (fp) {
                while (fgets(line, sizeof(line), fp)) {
                        if (arp_line_match(line, mac_norm, cfg->ip,
                            sizeof(cfg->ip))) {
                                vlog("MAC %s -> %s (arp -a)\n",
                                    cfg->mac, cfg->ip);
                                pclose(fp);
                                return true;
                        }
                }
                pclose(fp);
        }

        /* 3. WSL2: powershell.exe arp -a for Windows host's LAN */
#ifdef __linux__
        {
                /* Detect WSL by checking for /proc/sys/fs/binfmt_misc/WSLInterop */
                bool is_wsl = (access("/proc/sys/fs/binfmt_misc/WSLInterop",
                    F_OK) == 0);
                if (is_wsl) {
                        fp = popen(
                            "powershell.exe -c \"arp -a\" 2>/dev/null", "r");
                        if (fp) {
                                while (fgets(line, sizeof(line), fp)) {
                                        if (arp_line_match(line, mac_norm,
                                            cfg->ip, sizeof(cfg->ip))) {
                                                vlog("MAC %s -> %s (Win32 ARP)\n",
                                                    cfg->mac, cfg->ip);
                                                pclose(fp);
                                                return true;
                                        }
                                }
                                pclose(fp);
                        }
                }
        }
#endif

        return false;
}

/*
 * Wake the neighbours: one UDP datagram to every address of the /24 that
 * holds the configured ip so that a cooker with a new DHCP lease shows up
 * in the ARP tables.  Portable across Linux, BSDs, and macOS (no shell seq).
 */
static void
probe_subnet(const struct config *cfg)
{
        char prefix[48];
        size_t n = 0, dots = 0, len = strlen(cfg->ip);

        for (size_t k = 0; k < len && n + 1 < sizeof(prefix); k++) {
                char c = cfg->ip[k];
                if (c == '.' && ++dots == 3) break;
                if (c != '.' && (c < '0' || c > '9')) return;
                prefix[n++] = c;
        }
        if (dots != 3 || n == 0) return;
        prefix[n] = '\0';

        int fd = socket(AF_INET, SOCK_DGRAM, 0);
        if (fd < 0) {
                vlog("subnet probe socket failed\n");
                return;
        }
        int fl = fcntl(fd, F_GETFL);
        if (fl >= 0)
                (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);

        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(9);

        sa_t addr = { 0 };
        for (int host = 1; host <= 254; host++) {
                sa_copys(&addr, prefix);
                sa_catc(&addr, '.');
                sa_catu(&addr, (unsigned long long)host);
                if (addr.s && inet_pton(AF_INET, addr.s, &sa.sin_addr) == 1)
                        (void)sendto(fd, "", 1, 0,
                            (const struct sockaddr *)&sa, sizeof(sa));
        }
        sa_free(&addr);
        close(fd);
        struct timespec ts = { 0, 300000000L };
        nanosleep(&ts, NULL);
}

/*
 * Resolve a MAC address to an IP: the ARP tables first; if the cooker is
 * not in them, wake the neighbours and read them once more.  Returns false
 * when the MAC is not found, and the address in the file stays.
 */
static bool
resolve_mac(struct config *cfg)
{
        char mac_norm[32];

        if (!cfg->mac[0])
                return false;

        mac_normalise(cfg->mac, mac_norm, sizeof(mac_norm));

        if (scan_arp_tables(cfg, mac_norm))
                return true;

        vlog("MAC %s not in the ARP tables, probing %s's subnet\n",
            cfg->mac, cfg->ip);
        probe_subnet(cfg);
        return scan_arp_tables(cfg, mac_norm);
}

/*
 * Set the target (DP 103) and read it back.  A device that is busy, or that
 * serves another connection, may drop the command without a word; then it
 * keeps heating to its OLD target.  So the target is re-sent (reconnecting,
 * with backoff) until the device reports it.  If it never does, the cooker
 * is powered off and sousctl exits: heating to an unknown target is the
 * one thing it must not leave behind.
 */
static const int SET_TEMP_ATTEMPTS = 5;

static void
set_temp(tuya_device_t *d, int target_c_x10)
{
        double c = target_c_x10 / 10.0;
        int got = -1;

        vlog("target %.1f C / %.1f F\n", c, c_to_f(c));
        for (int attempt = 0; attempt < SET_TEMP_ATTEMPTS; attempt++) {
                if (attempt > 0) {
                        vlog("  target not taken (device has %.1f C),"
                            " retry %d\n", got / 10.0, attempt);
                        snooze(1u << (attempt - 1));
                        ensure_connected(d);
                }
                const char *resp = answer(d, tuya_set_int(d, DPS_TARGET_TEMP,
                    target_c_x10));
                if (resp) {
                        if (verbose) tprintf("  %s\n", resp);
                }
                /* read back; the device may report a moment late */
                for (int look = 0; look < 2; look++) {
                        if (look > 0)
                                snooze(1);
                        const char *s = query(d);
                        int v;
                        if (s && parse_dp_int(s, "103", &v) == 0)
                                got = v;
                        if (got == target_c_x10) {
                                vlog("target %.1f C / %.1f F — confirmed\n",
                                    c, c_to_f(c));
                                return;
                        }
                }
        }
        if (got >= 0)
                tprintf("ALARM: the cooker did not take target %.1f C"
                    " (it still has %.1f C) — powering off\n",
                    c, got / 10.0);
        else
                tprintf("ALARM: could not confirm target %.1f C"
                    " (no status from the cooker) — powering off\n", c);
        verified_off(d);
        print_elapsed();
        exit(1);
}

/* ------------------------------------------------------------------ */
/*  Temperature helpers                                                 */
/* ------------------------------------------------------------------ */




/* A cooker that stops answering is given COOKER_GONE_SEC (5 minutes);
   then sousctl raises the alarm, tries to power it off, and exits 1, rather
   than wait for water it can no longer read (it did, for ever, until
   2026-12-03).  Every regular read in a loop goes through poll_status. */
static const int COOKER_GONE_SEC = 300;
static time_t g_last_answer;

/* The guard against a crash of sousctl itself in a ramp (POLICIES 2).  A
   hold sets the cooker's own timer (DP 105) to its length, so the cooker
   ends it if sousctl dies; a ramp has no length the cooker could be told,
   since it waits for water that lags.  So the timer is a dead man's
   switch: while a ramp runs, poll_status sets it to GUARD_MIN minutes at
   least every GUARD_REFRESH_SEC, and a sousctl that dies leaves the cooker
   heating for GUARD_MIN minutes at most, its target never more than
   LEAD_MAX above the water.  The cooker's timer counts down while it
   works (seen 2026-12-11: 600 set, 556 left 44 minutes after the water
   arrived).  A hold, which sets the timer to its own length, and
   circulate disarm it; a pause after a ramp keeps it, and polls. */
static const int GUARD_MIN         = 10;

/* -s: straight to the target, no ramp (the author, 2026-12-11: "start
   sousctl right away, set it to 27C ... no ramp").  The target is set at
   once to what was asked; LEAD_MAX does not hold it down to the water. */
static bool g_straight;

static int
lead(int want, int actual)
{
        return g_straight ? want : lead_limited(want, actual);
}
static const int GUARD_REFRESH_SEC = 60;
static bool   g_guard;
static time_t g_guard_set;

static void
guard_arm(void)
{
        g_guard = true;
        g_guard_set = 0;                /* the next poll sets the timer */
}

static const char *
poll_status(tuya_device_t *d)
{
        time_t now = time(NULL);
        /* before the query: the answer lives in the handle, which a write
           would overwrite */
        if (g_guard && now - g_guard_set >= GUARD_REFRESH_SEC) {
                if (tuya_set_int(d, DPS_TIMER, GUARD_MIN) == TUYA_OK)
                        g_guard_set = now;
                else
                        vlog("warning: guard timer refresh failed, will retry\n");
        }
        const char *resp = query(d);
        if (resp || !g_last_answer) {
                g_last_answer = now;
                return resp;
        }
        if (now - g_last_answer >= COOKER_GONE_SEC && !g_interrupted) {
                int m = (int)(now - g_last_answer);
                tprintf("ALARM: the cooker has not answered for %d:%02d"
                    " — powering off\n", m / 60, m % 60);
                verified_off(d);
                print_elapsed();
                exit(1);
        }
        return NULL;
}

/*
 * Read current water temperature (DP 104) from the device.
 * Returns Celsius * 10 on success, or -1 on error.
 */
static int
read_current_temp(tuya_device_t *d)
{
        const char *resp = poll_status(d);
        if (!resp) return -1;
        int val = parse_dp104(resp);
        return val;
}

/*
 * Fault recovery state machine.
 *
 * RUNNING -> FAULTED (107 != 0) -> PROBING -> RUNNING (or ALARM).
 *
 * E2 (dry-run / low-water, bit 1) gets unlimited probe attempts with
 * backoff 30 -> 60 -> 120 s cap.  Non-E2 faults get at most 2 probes.
 *
 * During FAULTED, polls at 5 s.  If bath temperature rises to within
 * 3 C of the pre-fault reading, probes immediately (the stick is
 * probably re-immersed).  Each probe sends CONTROL_NEW 101=true and
 * observes for 10 s: 107==0 and 102=="working" sustained = success.
 *
 * On success, re-asserts the target setpoint (DP 103) in case the
 * firmware cleared it.  Returns normally so the caller resumes its
 * ramp/hold loop.  On ALARM, exits the process.
 */
static void
recover_from_fault(tuya_device_t *d, int target_c_x10, int initial_fault)
{
        int pre_fault_temp = target_c_x10;  /* best guess at time of fault */
        int fault_code = initial_fault;
        bool is_e2;
        int max_probes, probe_count = 0, backoff_idx = 0;
        int nlevels = (int)(sizeof(PROBE_BACKOFF) / sizeof(PROBE_BACKOFF[0]));

        /* Read fault code to classify */
        {
                const char *resp = poll_status(d);
                if (resp) {
                        int f = parse_dp107(resp);
                        if (f & FAULT_ANY_MASK)
                                fault_code = f;
                        /* Snapshot current temp for heuristic */
                        int cur = parse_dp104(resp);
                        if (cur >= 0) pre_fault_temp = cur;
                }
        }

        is_e2     = (fault_code & FAULT_E2_MASK) != 0;
        max_probes = is_e2 ? 9999 : MAX_NON_E2_PROBES;

        {
                char fb[256];
                tprintf("  ! device faulted: %s — %s\n",
                    fault_bits_str(fault_code, fb, sizeof(fb)),
                    is_e2 ? "refill water and device will recover"
                          : "check device, limited retries");
        }

        /* Turn off to silence beeping */
        (void)tuya_set_bool(d, DPS_POWER, 0);   /* the reply is not needed */

        while (probe_count < max_probes) {
                int delay = (backoff_idx < nlevels)
                    ? PROBE_BACKOFF[backoff_idx] : PROBE_BACKOFF_CAP;

                /* Wait with temperature heuristic */
                {
                        int elapsed = 0;
                        while (elapsed < delay) {
                                snooze(POLL_INTERVAL_SEC);
                                if (g_interrupted) goto shutdown;
                                elapsed += POLL_INTERVAL_SEC;
                                ensure_connected(d);
                                const char *resp = poll_status(d);
                                if (!resp) continue;
                                int cur = parse_dp104(resp);
                                if (cur >= 0
                                    && (pre_fault_temp - cur)
                                        <= REIMMERSE_DELTA) {
                                        tprintf("  temp recovering (%.1f C)"
                                            " — probing early\n",
                                            cur / 10.0);
                                        break;
                                }
                        }
                }

                /* Probe */
                probe_count++;
                vlog("probe %d/%d: restarting\n", probe_count, max_probes);
                ensure_connected(d);
                (void)tuya_set_bool(d, DPS_POWER, 1);   /* the reply is not needed */

                /* Observe for PROBE_WINDOW_SEC */
                bool ok = true;
                int polls_ok = 0;
                for (int w = 0; w < PROBE_WINDOW_SEC; w += 2) {
                        snooze(2);
                        if (g_interrupted) goto shutdown;
                        const char *resp = poll_status(d);
                        if (!resp) continue;
                        polls_ok++;
                        int  f107 = parse_dp107(resp);
                        char stat[32] = {0};
                        bool power_on = false;
                        bool have_power = (parse_dp_bool(resp, "101", &power_on) == 0);
                        parse_dp102(resp, stat, sizeof(stat));
                        /* ISV-300W: after recovery, 107=1 (not 0) is
                           the normal running state.  Check that all fault
                           bits cleared and power remained on. */
                        if ((f107 & FAULT_ANY_MASK) != 0 || (have_power && !power_on)) {
                                tprintf("  re-faulted after %d s"
                                    " (107=0x%02x, st=%s, pwr=%s)\n",
                                    w + 2, f107, stat[0] ? stat : "?",
                                    have_power ? (power_on ? "on" : "off") : "?");
                                (void)tuya_set_bool(d, DPS_POWER, 0);   /* the reply is not needed */
                                ok = false;
                                break;
                        }
                }

                if (ok && polls_ok > 0) {
                        tprintf("  probe successful — resuming\n");
                        /* Re-assert target setpoint in case firmware
                           cleared it across the fault */
                        set_temp(d, target_c_x10);
                        return;
                }
                if (polls_ok == 0) {
                        tprintf("  no response during probe window — retrying\n");
                        (void)tuya_set_bool(d, DPS_POWER, 0);
                }

                /* Advance backoff */
                if (backoff_idx < nlevels - 1) backoff_idx++;
        }

        /* ALARM: max probes exhausted (non-E2 path only) */
        {
                char fb[256];
                tprintf("ALARM: %s — max %d probes failed,"
                    " device left off."
                    "  Check device and restart manually.\n",
                    fault_bits_str(fault_code, fb, sizeof(fb)),
                    MAX_NON_E2_PROBES);
        }
        print_elapsed();
        exit(1);

shutdown:
        return;
}

/*
 * Poll the device until current temperature reaches target (Celsius * 10)
 * within DPS_TOLERANCE.  Polls every POLL_INTERVAL_SEC seconds.
 * Monitors for device faults (low water, etc.) and auto-recovers.
 * No timeout -- if the heater is slow, we wait.  SIGINT to abort.
 */

/* the reset: the target under the water for one poll, then RESUME */
static void
unwind_windup(tuya_device_t *d, int water, int resume)
{
        int low = water - UNWIND_DROP;
        if (low < 0) low = 0;
        tprintf("  water %.1f C: target %.1f C for %d s, to clear the"
            " cooker's windup\n", water / 10.0, low / 10.0, POLL_INTERVAL_SEC);
        set_temp(d, low);
        snooze(POLL_INTERVAL_SEC);
        if (g_interrupted) return;
        set_temp(d, resume);
}

static void
wait_for_temp(tuya_device_t *d, int target_c_x10, bool unwind)
{
        int first = 1;
        time_t last_unwind = time(NULL);
        int last_set = -1;     /* not known: a ramp may have left a lead-limited one */
        /* Let device stabilise after power-on / set_temp before
           polling — avoids false E2 trigger on transitional 107. */
        snooze(5);
        for (;;) {
                /* every way round the loop passes here: a cooker that
                   cannot be reached, or an E2 recovery, must not hold ^C */
                if (g_interrupted) return;
                ensure_connected(d);
                const char *resp = poll_status(d);
                if (!resp) {
                        vlog("error reading status, retrying...\n");
                        snooze(POLL_INTERVAL_SEC);
                        continue;
                }
                int current = parse_dp104(resp);
                int dp107   = parse_dp107(resp);
                char status[32];
                parse_dp102(resp, status, sizeof(status));

                if ((dp107 & FAULT_ANY_MASK) != 0) {
                        recover_from_fault(d, target_c_x10, dp107);
                        first = 1;
                        continue;
                }

                if (current < 0) {
                        vlog("error reading temp, retrying...\n");
                        snooze(POLL_INTERVAL_SEC);
                        if (g_interrupted) return;
                        continue;
                }
                if (unwind && current >= target_c_x10 - DPS_TOLERANCE) {
                        unwind_windup(d, current, target_c_x10);
                        vlog("reached %.1f C, unwound\n", current / 10.0);
                        return;
                }
                if (unwind && time(NULL) - last_unwind >= UNWIND_EVERY
                    && lead(target_c_x10, current) < target_c_x10) {
                        unwind_windup(d, current,
                            lead(target_c_x10, current));
                        if (g_interrupted) return;
                        last_unwind = time(NULL);
                        last_set = -1;
                        continue;
                }
                if (!unwind && abs(current - target_c_x10) <= DPS_TOLERANCE) {
                        if (last_set != target_c_x10)
                                set_temp(d, target_c_x10);
                        vlog("reached %.1f C\n", current / 10.0);
                        return;
                }
                if (first) {
                        vlog("waiting for water to reach %.1f C...\n",
                            target_c_x10 / 10.0);
                        first = 0;
                }
                {
                        int want = lead(target_c_x10, current);
                        if (want != last_set) {
                                if (want != target_c_x10)
                                        vlog("  lead limited: target %.1f C"
                                            " (water %.1f C)\n",
                                            want / 10.0, current / 10.0);
                                set_temp(d, want);
                                last_set = want;
                        }
                }
                vlog("current %.1f C, target %.1f C (delta %.1f)\n",
                    current / 10.0, target_c_x10 / 10.0,
                    (target_c_x10 - current) / 10.0);
                snooze(POLL_INTERVAL_SEC);
                if (g_interrupted) return;
        }
}

/* ------------------------------------------------------------------ */
/*  Status / read                                                      */
/* ------------------------------------------------------------------ */

static void
cmd_status(tuya_device_t *d)
{
        const char *resp = query(d);
        if (!resp) {
                fprintf(stderr, "error: no response from device\n");
                return;
        }
        tprintf("ISV-300W status:\n  %s\n\n", resp);

        const char *dps = strstr(resp, "\"dps\"");
        if (!dps) return;

        int power = 0, target = 0, current = 0, timer = 0, remain = 0;
        int fault = 0, unit = 0, recipe = 0, cal = 0;
        bool bpower = false, bunit = false;
        char status[32] = {0};

        if (parse_dp_bool(dps, "101", &bpower) == 0) power = bpower ? 1 : 0;
        parse_dp102(dps, status, sizeof(status));
        (void)parse_dp_int(dps, "103", &target);
        (void)parse_dp_int(dps, "104", &current);
        (void)parse_dp_int(dps, "105", &timer);
        (void)parse_dp_int(dps, "106", &remain);
        (void)parse_dp_int(dps, "107", &fault);
        if (parse_dp_bool(dps, "108", &bunit) == 0) unit = bunit ? 1 : 0;
        (void)parse_dp_int(dps, "109", &recipe);
        (void)parse_dp_int(dps, "110", &cal);

        tprintf("  Power:          %s\n", power ? "ON" : "OFF");
        tprintf("  Status:         %s%s\n", status[0] ? status : "?",
                strcmp(status, "complete") == 0 ? " (cooking done)" :
                strcmp(status, "working") == 0 ? " (heating)" :
                strcmp(status, "stop") == 0 ? " (idle)" : "");
        tprintf("  Current:        %.1f C / %.1f F\n",
            current / 10.0, c_to_f(current / 10.0));
        tprintf("  Target:         %.1f C / %.1f F\n",
            target / 10.0, c_to_f(target / 10.0));
        tprintf("  Timer:          %d min (remaining: %d)\n", timer, remain);
        tprintf("  Unit:           %s\n", unit ? "Celsius" : "Fahrenheit");
        { char fb[256]; fault_bits_str(fault, fb, sizeof(fb));
          tprintf("  Fault:          %s\n", fb); }
        tprintf("  Recipe:         %d\n", recipe);
        tprintf("  Calibration:    %.1f C\n", cal / 10.0);
}

static void
cmd_read(tuya_device_t *d)
{
        const char *resp = query(d);
        if (!resp) {
                fprintf(stderr, "error: no response from device\n");
                return;
        }
        int val = parse_dp104(resp);
        if (val >= 0) {
                tprintf("%.1f C / %.1f F — success.\n",
                    val / 10.0, c_to_f(val / 10.0));
                if (verbose) tprintf("  %s\n", resp);
        } else {
                tprintf("read — FAILED.\n");
                tprintf("  %s\n", resp);
        }
}

/* ------------------------------------------------------------------ */
/*  Ramp / hold                                                        */
/* ------------------------------------------------------------------ */

struct phase {
        int    start, end;       /* Celsius * 10 */
        int    duration_secs;
        bool   is_hold;
        bool   is_pause;
        bool   is_temp;
        bool   is_circulate;
        /* the steps that are not a schedule: they too run in their place */
        bool   is_peek, is_status, is_read, is_off;
};

/* circulate: the cooker on, its target here, under any liquid water, so it
   stirs and does not heat (seen 2026-12-03: on with a target of 10.0 C in
   water at 18.3 C, the water moved and only cooled; seatuya2's
   db/amend/inkbird_sousvide_cooker.device).  Celsius * 10. */
static const int CIRCULATE_TARGET = 0;

static void
set_timer_best_effort(tuya_device_t *d, int mins)
{
        if (tuya_set_int(d, DPS_TIMER, mins) == TUYA_OK)
                return;
        ensure_connected(d);
        if (tuya_set_int(d, DPS_TIMER, mins) != TUYA_OK)
                tprintf("warning: could not set cooker timer to %d min\n", mins);
}

static int
run_ramp(tuya_device_t *d, struct phase *phases, int nphases, int number)
{
        for (int pi = 0; pi < nphases; pi++) {
                struct phase *ph = &phases[pi];
                /* a ramp moves its target once a poll (2026-12-03: every
                   20 s, so that a target LEAD_MAX above the water is not
                   reached long before the next step) */
                int steps    = ph->duration_secs / POLL_INTERVAL_SEC;
                int remainder = ph->duration_secs % POLL_INTERVAL_SEC;
                time_t phase_start = time(NULL);

                if (ph->is_temp) {
                        vlog("phase %d: temp %.1f C\n",
                            pi + number, ph->start / 10.0);
                        set_temp(d, ph->start);
                        wait_for_temp(d, ph->start, false);
                        if (g_interrupted) break;
                        tprintf("temp %.1f C\n", ph->start / 10.0);
                        continue;
                }

                if (ph->is_circulate) {
                        int el = 0, first = -1, last = -1;
                        vlog("phase %d: circulate %d:%02d\n", pi + number,
                            ph->duration_secs / 60, ph->duration_secs % 60);
                        g_guard = false;
                        set_temp(d, CIRCULATE_TARGET);
                        {       /* the cooker's own timer, as for a hold */
                                int tm = ph->duration_secs / 60;
                                if (tm < 1) tm = 1;
                                set_timer_best_effort(d, tm);
                        }
                        first = read_current_temp(d);
                        if (first >= 0)
                                tprintf("circulate %d:%02d, no heat"
                                    " (water %.1f C)\n",
                                    ph->duration_secs / 60,
                                    ph->duration_secs % 60, first / 10.0);
                        else
                                tprintf("circulate %d:%02d, no heat\n",
                                    ph->duration_secs / 60,
                                    ph->duration_secs % 60);
                        last = first;
                        while (el < ph->duration_secs) {
                                int chunk = POLL_INTERVAL_SEC;
                                if (el + chunk > ph->duration_secs)
                                        chunk = ph->duration_secs - el;
                                snooze(chunk);
                                if (g_interrupted) break;
                                el += chunk;
                                ensure_connected(d);
                                const char *resp = poll_status(d);
                                if (!resp) continue;
                                int actual = parse_dp104(resp);
                                int dp107  = parse_dp107(resp);
                                if ((dp107 & FAULT_ANY_MASK) != 0) {
                                        recover_from_fault(d, CIRCULATE_TARGET, dp107);
                                        continue;
                                }
                                if (actual >= 0) {
                                        last = actual;
                                        vlog("  [%d:%02d] water %.1f C\n",
                                            el / 60, el % 60, actual / 10.0);
                                }
                        }
                        if (g_interrupted) break;
                        if (first >= 0 && last >= 0)
                                tprintf("  water %.1f -> %.1f C\n",
                                    first / 10.0, last / 10.0);
                        continue;
                }

                if (ph->is_pause) {
                        vlog("phase %d: pause %d:%02d\n",
                            pi + number, ph->duration_secs / 60,
                            ph->duration_secs % 60);
                        tprintf("pause %d:%02d\n",
                            ph->duration_secs / 60, ph->duration_secs % 60);
                        if (g_guard) {  /* after a ramp: keep the timer fresh */
                                for (int el = 0; el < ph->duration_secs
                                    && !g_interrupted;) {
                                        int chunk = POLL_INTERVAL_SEC;
                                        if (el + chunk > ph->duration_secs)
                                                chunk = ph->duration_secs - el;
                                        snooze(chunk);
                                        el += chunk;
                                        if (g_interrupted) break;
                                        ensure_connected(d);
                                        (void)poll_status(d);
                                }
                        } else
                                snooze(ph->duration_secs);
                        if (g_interrupted) break;
                        continue;
                }

                if (steps < 1 && remainder == 0)
                        steps = 1;

                double step_d = (steps > 0)
                    ? (double)(ph->end - ph->start) / (double)steps : 0.0;

                if (ph->is_hold) {
                        vlog("phase %d: hold %.1f C for %d:%02d\n",
                            pi + number, ph->start / 10.0,
                            ph->duration_secs / 60, ph->duration_secs % 60);

                        g_guard = false;        /* the hold's own timer follows */
                        set_temp(d, ph->start);
                        /* Safety: engage device built-in timer so the cooker
                           auto-off if sousctl crashes mid-hold. DP 105 in
                           minutes, max 5999 per tuya-local YAML spec. */
                        {
                                int tm = ph->duration_secs / 60;
                                if (tm < 1) tm = 1;
                                vlog("  device timer set to %d min\n", tm);
                                set_timer_best_effort(d, tm);
                        }
                        wait_for_temp(d, ph->start, false);
                        if (g_interrupted) break;
                        {
                                int cur = read_current_temp(d);
                                tprintf("hold %.1f C for %d:%02d"
                                    " (currently %.1f C)\n",
                                    ph->start / 10.0,
                                    ph->duration_secs / 60,
                                    ph->duration_secs % 60,
                                    cur >= 0 ? cur / 10.0
                                             : ph->start / 10.0);
                        }

                        int hold_elapsed = 0;
                        int cold_since = -1;
                        int cold_max_delta = 0;
                        int guard_off = 0;  /* heater off for overshoot */

                        while (hold_elapsed < ph->duration_secs) {
                                int chunk = POLL_INTERVAL_SEC;
                                if (hold_elapsed + chunk > ph->duration_secs)
                                        chunk = ph->duration_secs - hold_elapsed;
                                snooze(chunk);
                                if (g_interrupted) break;
                                hold_elapsed += chunk;

                                ensure_connected(d);
                                const char *resp = poll_status(d);
                                if (!resp) continue;
                                int actual = parse_dp104(resp);
                                int dp107  = parse_dp107(resp);
                                char status[32];
                                parse_dp102(resp, status, sizeof(status));

                                if ((dp107 & FAULT_ANY_MASK) != 0) {
                                        recover_from_fault(d, ph->start, dp107);
                                        cold_since = -1;
                                        cold_max_delta = 0;
                                        continue;
                                }

                                if (actual < 0) continue;

                                /* overshoot guard: heater off while the
                                   water is over, on again at the target */
                                if (!guard_off
                                    && actual > ph->start + OVERSHOOT_GUARD) {
                                        tprintf("  ! %.1f C, %.1f C over"
                                            " target: heater off until it"
                                            " falls back\n", actual / 10.0,
                                            (actual - ph->start) / 10.0);
                                        if (verified_off(d) == 0)
                                                guard_off = 1;
                                        continue;
                                }
                                if (guard_off) {
                                        if (actual > ph->start)
                                                continue;
                                        int left = (ph->duration_secs
                                            - hold_elapsed) / 60;
                                        if (left < 1) left = 1;
                                        tprintf("  back to %.1f C: heater"
                                            " on\n", actual / 10.0);
                                        if (tuya_set_bool(d, DPS_POWER, 1) != TUYA_OK) {
                                                ensure_connected(d);
                                                (void)tuya_set_bool(d, DPS_POWER, 1);
                                        }
                                        set_temp(d, ph->start);
                                        set_timer_best_effort(d, left);
                                        guard_off = 0;
                                        continue;
                                }

                                int delta = ph->start - actual;
                                if (delta > 20) {
                                        if (cold_since < 0) {
                                                cold_since = hold_elapsed;
                                                cold_max_delta = delta;
                                                tprintf("  ! dropped to %.1f C"
                                                    " (%.1f C below target)\n",
                                                    actual / 10.0, delta / 10.0);
                                        } else if (delta > cold_max_delta) {
                                                cold_max_delta = delta;
                                        }
                                } else if (cold_since >= 0
                                    && delta <= DPS_TOLERANCE) {
                                        int dur = hold_elapsed - cold_since;
                                        tprintf("  recovered after %d:%02d"
                                            " (max deviation %.1f C)\n",
                                            dur / 60, dur % 60,
                                            cold_max_delta / 10.0);
                                        cold_since = -1;
                                        cold_max_delta = 0;
                                }
                        }
                        /* a following phase needs the heater the guard
                           switched off; at the end of the chain it is
                           switched off anyway */
                        if (guard_off && !g_interrupted) {
                                if (tuya_set_bool(d, DPS_POWER, 1) != TUYA_OK) {
                                        ensure_connected(d);
                                        (void)tuya_set_bool(d, DPS_POWER, 1);
                                }
                        }
                } else {
                        vlog("phase %d: ramp %.1f -> %.1f C over %d:%02d"
                            " (%d steps)\n",
                            pi + number, ph->start / 10.0, ph->end / 10.0,
                            ph->duration_secs / 60, ph->duration_secs % 60,
                            steps);
                        tprintf("ramp %.1f -> %.1f C over %d:%02d"
                            " (%d steps of %.2f C)\n",
                            ph->start / 10.0, ph->end / 10.0,
                            ph->duration_secs / 60, ph->duration_secs % 60,
                            steps, step_d / 10.0);

                        guard_arm();
                        int prev_set = lead(ph->start,
                            read_current_temp(d));
                        bool prev_lag = prev_set < ph->start; /* the target held down */
                        set_temp(d, prev_set);
                        bool heating = ph->end > ph->start;
                        time_t last_unwind = time(NULL);

                        for (int i = 1; i <= steps; i++) {
                                int target = ph->start
                                    + (int)round(step_d * i);
                                int lo = (ph->start < ph->end)
                                    ? ph->start : ph->end;
                                int hi = (ph->start < ph->end)
                                    ? ph->end   : ph->start;
                                if (target < lo) target = lo;
                                if (target > hi) target = hi;

                                vlog("[%d:%02d] ", i * POLL_INTERVAL_SEC / 60,
                                    i * POLL_INTERVAL_SEC % 60);
                                snooze(POLL_INTERVAL_SEC);
                                if (g_interrupted) break;
                                ensure_connected(d);
                                const char *sresp = poll_status(d);
                                int actual = sresp ? parse_dp104(sresp) : -1;
                                int dp107 = sresp ? parse_dp107(sresp) : 0;
                                if (sresp && (dp107 & FAULT_ANY_MASK) != 0) {
                                        /* fault: the cooker has turned
                                           itself off; do not write targets
                                           to it, recover as a hold does
                                           (it sets this step's target on
                                           success) */
                                        recover_from_fault(d, target, dp107);
                                        if (g_interrupted) break;
                                        prev_set = target;
                                        prev_lag = false;
                                        last_unwind = time(NULL);
                                        continue;
                                }
                                int set = lead(target, actual);
                                set_temp(d, set);
                                /* the reset; the water is from before this
                                   step's target, so "near" compares it with
                                   the target that stood until now */
                                if (heating && actual >= 0 && set < target
                                    && ((prev_lag && prev_set - actual
                                           <= DPS_TOLERANCE)
                                        || time(NULL) - last_unwind
                                           >= UNWIND_EVERY)) {
                                        unwind_windup(d, actual, set);
                                        if (g_interrupted) break;
                                        last_unwind = time(NULL);
                                }
                                prev_set = set;
                                prev_lag = set < target;
                                if (actual >= 0) {
                                        vlog("target %.1f C,"
                                            " actual %.1f C%s\n",
                                            target / 10.0, actual / 10.0,
                                            set != target
                                                ? " (lead limited)"
                                                : (abs(actual - target)
                                                > DPS_TOLERANCE)
                                                ? " (catching up)" : "");
                                }
                        }

                        if (remainder > 0) {
                                tprintf("[holding %d sec] ", remainder);
                                snooze(remainder);
                                if (g_interrupted) break;
                        }

                        /* Catch-up at phase boundary:
                           block until water reaches end temp before
                           transitioning to the next phase. */
                        wait_for_temp(d, ph->end, ph->end > ph->start);
                        if (g_interrupted) break;
                }

                /* Report overtime if the phase took significantly
                   longer than planned. */
                time_t phase_end = time(NULL);
                int elapsed = (int)(phase_end - phase_start);
                if (elapsed > ph->duration_secs + 60) {
                        int overtime = elapsed - ph->duration_secs;
                        tprintf("  phase took %d:%02d"
                            " (planned %d:%02d, +%d:%02d overtime)\n",
                            elapsed / 60, elapsed % 60,
                            ph->duration_secs / 60, ph->duration_secs % 60,
                            overtime / 60, overtime % 60);
                }
                if (g_interrupted) break;
        }
        return 0;
}

/* ------------------------------------------------------------------ */
/*  One sousctl per cooker                                             */
/* ------------------------------------------------------------------ */

/*
 * The cooker answers a second connection too (tested 2026-12-03), so a
 * second sousctl (or one left running from an earlier session) would be
 * obeyed as well and fight over the target.  A lock file per device, held until exit, keeps a second
 * one out: $XDG_RUNTIME_DIR/sousctl-DEVICE.lock, or /tmp/sousctl-UID-DEVICE.lock
 * when XDG_RUNTIME_DIR is unset or relative.
 *
 * Returns 0 when this process holds the lock; otherwise prints why and
 * returns -1 (or, when QUIET_IF_BUSY, only a warning, and returns 1).
 */
static int lock_fd = -1;


/*
 * For peek: is another sousctl holding this device's lock?  Its pid goes in
 * PID.  The lock is looked at, never kept.
 */
static bool
lock_busy(const char *device_id, char *pid, size_t size)
{
        char path[600];
        ssize_t n;
        bool busy;
        int fd;

        if (lock_fd >= 0)
                return false;   /* ours */
        lock_path(device_id, path, sizeof(path));
        if ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0)
                return false;   /* no lock file: nobody */
        busy = flock(fd, LOCK_SH | LOCK_NB) != 0;
        n = pread(fd, pid, size - 1, 0);
        pid[n > 0 ? n : 0] = '\0';
        pid[strcspn(pid, "\n")] = '\0';
        close(fd);              /* drops the shared lock if we got it */
        return busy;
}

static int
take_lock(const char *device_id, bool quiet_if_busy)
{
        char path[600], buf[32];
        ssize_t n;

        if (lock_fd >= 0)
                return 0;
        lock_path(device_id, path, sizeof(path));

        int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd < 0) {
                fprintf(stderr, "error: cannot open lock %s: %s\n", path,
                    strerror(errno));
                return -1;
        }
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
                n = pread(fd, buf, sizeof(buf) - 1, 0);
                buf[n > 0 ? n : 0] = '\0';
                buf[strcspn(buf, "\n")] = '\0';
                close(fd);
                if (quiet_if_busy) {
                        fprintf(stderr, "warning: another sousctl (pid %s)"
                            " is controlling this cooker; it may ignore this"
                            " command — stop that one with kill -INT %s,"
                            " which powers off\n", buf, buf);
                        return 1;
                }
                fprintf(stderr, "error: another sousctl (pid %s) is"
                    " controlling this cooker.  Two at once make it ignore"
                    " commands; stop that one first (kill -INT %s powers"
                    " off) or use it.\n", buf, buf);
                return -1;
        }
        if (ftruncate(fd, 0) == 0) {
                sa_t pidbuf = { 0 };
                sa_cati(&pidbuf, (long long)getpid());
                sa_catc(&pidbuf, '\n');
                if (!pidbuf.s || pwrite(fd, pidbuf.s, pidbuf.len, 0)
                    != (ssize_t)pidbuf.len)
                        vlog("could not write pid to %s\n", path);
                sa_free(&pidbuf);
        }
        lock_fd = fd;   /* held until exit */
        return 0;
}

/* ------------------------------------------------------------------ */
/*  Usage                                                              */
/* ------------------------------------------------------------------ */

static void
usage(const char *prog)
{
        fprintf(stderr,
"Usage: %s [-v] [-n] [-c FILE] COMMAND [ARGS] [COMMAND [ARGS]] ...\n"
"\n"
"Local Tuya controller for Inkbird sous vide cookers.\n"
"Reads credentials from [sousvide] in $XDG_CONFIG_HOME/seatuya/seatuya.conf.\n"
"\n"
"Commands (chain SoX-style):\n"
"  status                display all data points\n"
"  peek                  status without the lock: works while another\n"
"                        sousctl runs, which may miss a command meanwhile\n"
"  read                  read current temperature\n"
"  temp TEMP             set target temperature\n"
"  ramp START END TIME   linear temperature ramp\n"
"  hold TEMP TIME        hold at temperature\n"
"  pause TIME            pause (device keeps running)\n"
"  circulate TIME        stir without heating: on, the target at 0 C\n"
"  off                   power off\n"
"\n"
"Temperature: NUMBER with optional C or F suffix (default: Celsius).\n"
"  Examples:  50C   122F   37.5\n"
"\n"
"Time: M:SS, HH:MM:SS, or bare minutes.\n"
"  Examples:  5:00   1:30:00   45\n"
"\n"
"Examples:\n"
"  %s -v ramp 25C 50C 30:00 hold 50C 30:00\n"
"  %s temp 55C hold 55C 1:00:00\n"
"  %s -n ramp 20C 85C 60:00\n"
"\n"
"The chain is checked whole, then runs in the order written.  A chain\n"
"with ramp, hold, pause or circulate ends with the cooker off; so does\n"
"^C or kill.\n"
"\n"
"Ramp durations are minimums: if the water hasn't reached the target\n"
"by the end of a phase, sousctl waits until it catches up before\n"
"starting the next phase.  During holds, large temperature drops\n"
"(e.g., from adding cold water) are detected and reported.\n"
"\n"
"Global options:\n"
"  -c FILE    config file path\n"
"  -i IP      override device IP address\n"
"  -n         dry run (print schedule, no device connection)\n"
"  -s         straight to each target: no lead limit, no windup reset\n"
"  -v         verbose (timestamped log to stderr)\n",
            prog, prog, prog, prog);
}

/* ------------------------------------------------------------------ */
/*  Main                                                               */
/* ------------------------------------------------------------------ */

/* Format decicelsius (e.g. 550 -> "55.0") cleanly without stdio. */
static void
sa_cat_tenths(sa_t *a, int tenths)
{
        unsigned long long mag;

        if (tenths < 0) {
                sa_catc(a, '-');
                mag = (unsigned long long)(-(long long)tenths);
        } else {
                mag = (unsigned long long)tenths;
        }
        sa_catu(a, mag / 10);
        sa_catc(a, '.');
        sa_catu(a, mag % 10);
}

static int
sousctl_run(int argc, char **argv, sa_t *config_path)
{
        start_time = time(NULL);
        const char *prog = progname(argv[0]);
        int opt, i;
        sa_t config_dir = { 0 };
        bool dry_run = false, config_from_cli = false;

        {
                const char *xdg = getenv("XDG_CONFIG_HOME");
                if (xdg && xdg[0] == '/') { /* XDG: a relative path is ignored */
                        sa_cats(&config_dir, xdg);
                        sa_cats(&config_dir, "/seatuya");
                } else {
                        const char *home = getenv("HOME");
                        sa_cats(&config_dir, home ? home : ".");
                        sa_cats(&config_dir, "/.config/seatuya");
                }
                sa_copys(config_path, config_dir.s);
                sa_cats(config_path, "/seatuya.conf");
        }

        while ((opt = getopt(argc, argv, "+c:i:nshv")) != -1) {
                switch (opt) {
                case 'c':
                        if (!sa_copys(config_path, optarg)) {
                                fprintf(stderr, "error: out of memory\n");
                                sa_free(&config_dir);
                                return 1;
                        }
                        config_from_cli = true;
                        break;
                case 'i':
                        if (!copy_whole(override_ip, sizeof(override_ip),
                            optarg)) {
                                fprintf(stderr, "error: -i: the address is"
                                    " too long\n");
                                sa_free(&config_dir);
                                return 1;
                        }
                        break;
                case 'n': dry_run = true; break;
                case 's': g_straight = true; break;
                case 'v': verbose = true; break;
                default:
                        usage(prog);
                        sa_free(&config_dir);
                        return (opt == 'h') ? 0 : 1;
                }
        }

        if (optind >= argc) {
                usage(prog);
                sa_free(&config_dir);
                return 1;
        }

        if (!config_from_cli && access(config_path->s, F_OK) != 0) {
                sa_t old = { 0 };
                sa_copys(&old, config_dir.s);
                sa_cats(&old, "/config");
                if (old.s && access(old.s, F_OK) == 0)
                        fprintf(stderr, "note: %s is no longer read; its"
                            " settings go in %s, see seatuya.conf(5)\n",
                            old.s, config_path->s);
                sa_free(&old);
        }
        sa_free(&config_dir);

        struct config cfg;
        bool mac_unresolved = false;
        if (read_config(config_path->s, &cfg) != 0) return 1;
        char file_ip[sizeof(cfg.ip)];       /* what the config file says */
        copy_whole(file_ip, sizeof(file_ip), cfg.ip);

        /* ^C, kill, and a closed terminal or ssh session (SIGHUP) all end
           the chain the same way: the loops stop and the cooker is powered
           off.  A closed pipe on stdout must not kill us before that. */
        {
                struct sigaction sa;
                memset(&sa, 0, sizeof(sa));
                sa.sa_handler = signal_handler;
                sigemptyset(&sa.sa_mask);
                sa.sa_flags = 0;
                sigaction(SIGINT, &sa, NULL);
                sigaction(SIGTERM, &sa, NULL);
                sigaction(SIGHUP, &sa, NULL);
        }
        signal(SIGPIPE, SIG_IGN);
        if (override_ip[0]) {
                copy_whole(cfg.ip, sizeof(cfg.ip), override_ip);   /* same size */
        } else if (cfg.mac[0]) {
                mac_unresolved = !resolve_mac(&cfg);
        }

        /* The chain, read and checked whole before anything is sent: a bad
           step anywhere stops it with the cooker untouched (the author,
           2026-12-03: "run strictly in order").  Then every step runs in
           the order written, on one connection. */
        struct phase *phases = NULL;
        int nphases = 0, nalloc = 0;

        i = optind;
        while (i < argc) {
                const char *cmd = argv[i++];
                struct phase ph;
                bool ok;
                memset(&ph, 0, sizeof(ph));

                if (strcmp(cmd, "peek") == 0)
                        ph.is_peek = true;
                else if (strcmp(cmd, "status") == 0)
                        ph.is_status = true;
                else if (strcmp(cmd, "read") == 0)
                        ph.is_read = true;
                else if (strcmp(cmd, "off") == 0)
                        ph.is_off = true;
                else if (strcmp(cmd, "temp") == 0) {
                        if (i >= argc) {
                                fprintf(stderr, "error: temp needs TEMP\n");
                                free(phases); return 1;
                        }
                        ph.start = ph.end = parse_temp(argv[i++], &ok);
                        if (!ok) {
                                fprintf(stderr, "error: bad temp '%s' (0 to 96.0 C, 32 to 204.8 F)\n",
                                    argv[i - 1]);
                                free(phases); return 1;
                        }
                        ph.is_temp = true;
                } else if (strcmp(cmd, "ramp") == 0 || strcmp(cmd, "hold") == 0) {
                        bool is_hold = (strcmp(cmd, "hold") == 0);
                        int needed = is_hold ? 2 : 3;
                        if (i + needed > argc) {
                                fprintf(stderr, "error: %s needs %d arg(s)\n",
                                    cmd, needed);
                                free(phases); return 1;
                        }
                        ph.start = parse_temp(argv[i++], &ok);
                        if (ok && !is_hold)
                                ph.end = parse_temp(argv[i++], &ok);
                        else
                                ph.end = ph.start;
                        if (!ok) {
                                fprintf(stderr, "error: bad temp '%s' (0 to 96.0 C, 32 to 204.8 F)\n",
                                    argv[i - 1]);
                                free(phases); return 1;
                        }
                        ph.is_hold = (ph.start == ph.end);
                        ph.duration_secs = parse_duration(argv[i++], &ok);
                        if (!ok || ph.duration_secs < 1) {
                                fprintf(stderr, "error: bad duration '%s' (1 second to 99:59:00, 5999 minutes)\n",
                                    argv[i - 1]);
                                free(phases); return 1;
                        }
                } else if (strcmp(cmd, "pause") == 0
                    || strcmp(cmd, "circulate") == 0) {
                        if (i >= argc) {
                                fprintf(stderr, "error: %s needs TIME\n", cmd);
                                free(phases); return 1;
                        }
                        if (strcmp(cmd, "pause") == 0)
                                ph.is_pause = true;
                        else
                                ph.is_circulate = true;
                        ph.duration_secs = parse_duration(argv[i++], &ok);
                        if (!ok || ph.duration_secs < 1) {
                                fprintf(stderr, "error: bad duration '%s' (1 second to 99:59:00, 5999 minutes)\n",
                                    argv[i - 1]);
                                free(phases); return 1;
                        }
                } else {
                        fprintf(stderr, "error: unknown command '%s'\n", cmd);
                        usage(prog); free(phases); return 1;
                }

                if (nphases >= nalloc) {
                        nalloc = nalloc ? nalloc * 2 : 4;
                        struct phase *np = realloc(phases,
                            (size_t)nalloc * sizeof(*phases));
                        if (!np) {
                                fprintf(stderr, "error: out of memory\n");
                                free(phases); return 1;
                        }
                        phases = np;
                }
                phases[nphases++] = ph;
        }

        /* A chain with a schedule (ramp, hold, pause, circulate) ends with
           the cooker off; one without (status, a lone temp...) leaves it as
           it is.  Only peek needs no lock; a chain of off and peek only
           warns when another sousctl holds the cooker. */
        bool sched = false, lock = false, quiet = true;
        for (int k = 0; k < nphases; k++) {
                struct phase *ph = &phases[k];
                bool immediate = ph->is_peek || ph->is_status || ph->is_read
                    || ph->is_off || ph->is_temp;
                if (!immediate)
                        sched = true;
                if (!ph->is_peek)
                        lock = true;
                if (!ph->is_peek && !ph->is_off)
                        quiet = false;
        }
        bool ends_off = nphases > 0 && phases[nphases - 1].is_off;

        if (dry_run) {
                if (sched)
                        tprintf("[dry run]\n");
                for (int k = 0; k < nphases; k++) {
                        struct phase *ph = &phases[k];
                        const char *pre = sched ? "  " : "[dry run] ";
                        if (ph->is_peek || ph->is_status || ph->is_read
                            || ph->is_off) {
                                tprintf("%s%s\n", pre, ph->is_peek ? "peek"
                                    : ph->is_status ? "status"
                                    : ph->is_read ? "read" : "off");
                                continue;
                        }
                        if (ph->is_temp) {
                                tprintf(sched ? "  temp  %.1f C\n"
                                    : "[dry run] temp %.1f C\n",
                                    ph->start / 10.0);
                                continue;
                        }
                        if (ph->is_circulate) {
                                tprintf("  circulate %d:%02d"
                                    " (target %.1f C: no heat)\n",
                                    ph->duration_secs / 60,
                                    ph->duration_secs % 60,
                                    CIRCULATE_TARGET / 10.0);
                                continue;
                        }
                        if (ph->is_pause) {
                                tprintf("  pause %d:%02d\n",
                                    ph->duration_secs / 60,
                                    ph->duration_secs % 60);
                                continue;
                        }
                        const char *label =
                            ph->is_hold ? "hold" : "ramp";
                        int secs = ph->duration_secs % 60;
                        sa_t line = { 0 };
                        sa_cats(&line, "  ");
                        sa_cats(&line, label);
                        sa_cats(&line, "  ");
                        sa_cat_tenths(&line, ph->start);
                        sa_cats(&line, " C");
                        if (!ph->is_hold) {
                                sa_cats(&line, " -> ");
                                sa_cat_tenths(&line, ph->end);
                                sa_cats(&line, " C");
                        }
                        sa_cats(&line, "  ");
                        sa_catu(&line, (unsigned long long)(ph->duration_secs / 60));
                        sa_catc(&line, ':');
                        sa_catc(&line, (char)('0' + secs / 10));
                        sa_catc(&line, (char)('0' + secs % 10));
                        sa_catc(&line, '\n');
                        tprintf("%s", line.s);
                        sa_free(&line);
                }
                if (sched && !ends_off)
                        tprintf("  off (implicit)\n");
                if (!sched)
                        print_elapsed();
                free(phases);
                return 0;
        }

        /* peek is deliberately past the lock: the cooker serves one
           connection well, so the sousctl holding it may miss a command
           while this reads */
        if (!lock) {
                char pid[32];
                if (lock_busy(cfg.device_id, pid, sizeof(pid)))
                        fprintf(stderr, "note: sousctl (pid %s) is"
                            " controlling this cooker; peeking anyway\n", pid);
        }

        if (lock && take_lock(cfg.device_id, quiet) < 0) {
                free(phases); return 1;
        }
        tuya_device_t *d = NULL;
        int opened = tuya_open(&d, cfg.device_id,
            cfg.ip, cfg.local_key, cfg.version);
        if (opened != TUYA_OK && !override_ip[0] && cfg.mac[0]) {
                /* The cooker may have a new DHCP lease: sweep the subnet
                   to refill the ARP tables, look the MAC up again, and
                   try once more if the address changed. */
                char old_ip[sizeof(cfg.ip)];
                copy_whole(old_ip, sizeof(old_ip), cfg.ip);
                fprintf(stderr, "note: connect to %s failed; looking for"
                    " MAC %s on the subnet\n", old_ip, cfg.mac);
                probe_subnet(&cfg);
                char mac_norm[32];
                mac_normalise(cfg.mac, mac_norm, sizeof(mac_norm));
                if (scan_arp_tables(&cfg, mac_norm)) {
                        mac_unresolved = false;
                        if (strcmp(old_ip, cfg.ip) != 0) {
                                fprintf(stderr, "note: the cooker is now at"
                                    " %s (was %s)\n", cfg.ip, old_ip);
                                opened = tuya_open(&d, cfg.device_id,
                                    cfg.ip, cfg.local_key, cfg.version);
                        }
                }
        }
        if (opened != TUYA_OK) {
                fprintf(stderr, "error: connect to %s failed\n", cfg.ip);
                if (mac_unresolved)
                        fprintf(stderr, "note: MAC %s was not found on the"
                            " network, so %s is the address from the config"
                            " file, which may be stale; is the cooker on?\n",
                            cfg.mac, cfg.ip);
                free(phases); return 1;
        }
        vlog("connected to %s (v%s)\n", cfg.ip, cfg.version);
        if (!override_ip[0] && strcmp(file_ip, cfg.ip) != 0) {
                fprintf(stderr, "note: IP changed from %s to %s\n",
                    file_ip, cfg.ip);
                if (tuya_conf_set(config_path->s, "sousvide", "ip", cfg.ip)
                    == TUYA_OK)
                        fprintf(stderr, "note: %s updated\n", config_path->s);
                else
                        fprintf(stderr, "warning: could not update ip in"
                            " %s; set it by hand\n", config_path->s);
        }

        bool powered = false;   /* turned on by this run, not since off */
        int r = 0;
        for (int k = 0; k < nphases && !g_interrupted; k++) {
                struct phase *ph = &phases[k];
                if (k > 0)
                        ensure_connected(d);   /* the cooker drops idle connections */

                if (ph->is_peek || ph->is_status) {
                        cmd_status(d);
                        continue;
                }
                if (ph->is_read) {
                        cmd_read(d);
                        continue;
                }
                if (ph->is_off) {
                        verified_off(d);
                        powered = false;
                        continue;
                }

                /* everything but pause needs the cooker on */
                if (!ph->is_pause && !powered) {
                        /* circulating must never heat: the target goes
                           under the water before the power comes on */
                        if (ph->is_circulate)
                                (void)tuya_set_int(d,
                                    DPS_TARGET_TEMP, CIRCULATE_TARGET);
                        const char *s = answer(d, tuya_set_bool(d, DPS_POWER, 1));
                        if (s) {
                                if (verbose) tprintf("  %s\n", s);
                        }
                        powered = true;
                        if (sched) {
                                bool on = false;
                                snooze(2);
                                s = query(d);
                                if (s) {
                                        (void)parse_dp_bool(s, "101", &on);
                                        if (verbose) tprintf("  %s\n", s);
                                }
                                tprintf("power %s\n",
                                    on ? "on" : "OFF — check device");
                        }
                }

                if (ph->is_temp && !sched) {
                        /* a temp outside a schedule: set, and wait for the
                           water only when more follows */
                        set_temp(d, ph->start);
                        tprintf("temp %.1f C\n", ph->start / 10.0);
                        if (k + 1 < nphases)
                                wait_for_temp(d, ph->start, false);
                        continue;
                }
                r = run_ramp(d, ph, 1, k + 1);
        }

        /* the end: a schedule, or an interruption after this run turned the
           cooker on, leaves it off, confirmed */
        if ((sched && !ends_off) || (g_interrupted && powered)) {
                if (sched)
                        tprintf("\ndone.\n");
                verified_off(d);
        } else if (sched)
                tprintf("\ndone.\n");
        print_elapsed();
        tuya_disconnect(d);
        tuya_free(d);
        free(phases);
        /* interrupted: 128 + the signal, as a shell reports it */
        return g_signal ? 128 + g_signal : r;
}

int
main(int argc, char **argv)
{
        sa_t config_path = { 0 };
        int rc = sousctl_run(argc, argv, &config_path);
        sa_free(&config_path);
        return rc;
}
