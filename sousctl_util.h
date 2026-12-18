/*
 * sousctl_util.h -- the parts of sousctl that need no cooker: parsers of
 * temperatures, times and replies, the fault bits, the ARP lookup's line
 * matcher, the windup lead, the lock's name (sousctl_util.c).  Moved out of
 * sousctl.c unchanged on 2026-12-03, so that tests/test_util.c can reach
 * them.
 *
 * Copyright (c) 2026 David Walther.  ISC licence: see COPYING.
 */
#ifndef SOUSCTL_UTIL_H
#define SOUSCTL_UTIL_H

#include <stdbool.h>
#include <stddef.h>

/* the target is never set more than this above the water (tenths of a degree C) */
enum { LEAD_MAX = 10 };      /* 1.0 C, the author, 2026-12-03 (was 2.0) */

/* The cooker's ranges, from its model (seatuya's db/inkbird_sousvide_cooker.device):
   dp 103, the target, 0 to 960 tenths of a degree C; dp 105, the timer, 0 to 5999
   minutes.  parse_temp and parse_duration refuse what is outside them. */
enum { TEMP_MAX = 960, DURATION_MAX_MIN = 5999 };

const char * fault_bits_str(int code, char *buf, size_t bufsz);
double c_to_f(double);
double f_to_c(double);
void mac_normalise(const char *raw, char *out, size_t outsz);
bool arp_line_match(const char *line, const char *mac_norm, char *ip_out, size_t ipsz);
int parse_temp(const char *s, bool *ok);
int parse_duration(const char *s, bool *ok);
int parse_dp_bool(const char *json, const char *dp, bool *out);
int parse_dp_int(const char *json, const char *dp, int *out);
int parse_dp104(const char *json);
const char * parse_dp102(const char *json, char *buf, size_t bufsz);
int parse_dp107(const char *json);
int lead_limited(int want, int actual);
void lock_path(const char *device_id, char *path, size_t size);

#endif /* SOUSCTL_UTIL_H */
