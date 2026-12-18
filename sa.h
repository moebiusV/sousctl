/*
 * sa.h -- djb-style counted strings that grow (stralloc).
 *
 * Copyright (c) 2026 David Walther.  ISC licence: see COPYING.
 */
#ifndef SA_H
#define SA_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
        char *s;
        size_t len, cap;
} sa_t;

bool sa_ready(sa_t *a, size_t more);
bool sa_catb(sa_t *a, const char *p, size_t n);
bool sa_cats(sa_t *a, const char *p);
bool sa_catc(sa_t *a, char c);
bool sa_copyb(sa_t *a, const char *p, size_t n);
bool sa_copys(sa_t *a, const char *p);
bool sa_catu(sa_t *a, unsigned long long v);
bool sa_cati(sa_t *a, long long v);
bool sa_catx2(sa_t *a, unsigned v);
void sa_free(sa_t *a);

#endif /* SA_H */
