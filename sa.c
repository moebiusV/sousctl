/*
 * sa.c -- djb-style counted strings that grow (stralloc).  See sa.h.
 *
 * Copyright (c) 2026 David Walther.  ISC licence: see COPYING.
 */
#include "config.h"   /* first: the feature-test macros configure chose */
#include "sa.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

bool
sa_ready(sa_t *a, size_t more)
{
        if (!a || more >= SIZE_MAX / 2 - a->len)
                return false;
        size_t need = a->len + more + 1;
        if (need <= a->cap)
                return true;
        size_t cap = a->cap ? a->cap : 64;
        while (cap < need)
                cap *= 2;
        char *p = realloc(a->s, cap);
        if (!p)
                return false;
        a->s = p;
        a->cap = cap;
        return true;
}

bool
sa_catb(sa_t *a, const char *p, size_t n)
{
        if (!sa_ready(a, n))
                return false;
        if (n)
                memcpy(a->s + a->len, p, n);
        a->len += n;
        a->s[a->len] = '\0';
        return true;
}

bool
sa_cats(sa_t *a, const char *p)
{
        return p ? sa_catb(a, p, strlen(p)) : false;
}

bool
sa_catc(sa_t *a, char c)
{
        return sa_catb(a, &c, 1);
}

bool
sa_copyb(sa_t *a, const char *p, size_t n)
{
        if (!a)
                return false;
        a->len = 0;
        return sa_catb(a, p, n);
}

bool
sa_copys(sa_t *a, const char *p)
{
        if (!a)
                return false;
        a->len = 0;
        return sa_cats(a, p);
}

bool
sa_catu(sa_t *a, unsigned long long v)
{
        char d[32];
        size_t n = 0;

        do {
                d[n++] = (char)('0' + v % 10);
                v /= 10;
        } while (v != 0);
        while (n > 0)
                if (!sa_catc(a, d[--n]))
                        return false;
        return true;
}

bool
sa_cati(sa_t *a, long long v)
{
        unsigned long long uv;

        if (v < 0) {
                if (!sa_catc(a, '-'))
                        return false;
                uv = (unsigned long long)(-(v + 1)) + 1u;
        } else {
                uv = (unsigned long long)v;
        }
        return sa_catu(a, uv);
}

bool
sa_catx2(sa_t *a, unsigned v)
{
        static const char H[] = "0123456789abcdef";
        char b[2] = { H[(v >> 4) & 0xf], H[v & 0xf] };
        return sa_catb(a, b, sizeof b);
}

void
sa_free(sa_t *a)
{
        if (!a)
                return;
        free(a->s);
        a->s = NULL;
        a->len = a->cap = 0;
}
