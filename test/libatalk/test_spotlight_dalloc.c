/*
 * Regression tests for malformed Spotlight RPC trees
 *
 * Copyright (C) 2026 Daniel Markstedt <daniel@mindani.net>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <https://www.gnu.org/licenses/>.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#ifdef WITH_SPOTLIGHT
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <talloc.h>

#include <atalk/spotlight.h>

static const char *const payloads[] = {
    /* Top-level element 0 is a boolean. */
    "6d64303331323334000000020a348800"
    "00010100010000013a00333488000001",
    /* Top-level element 0 is a pointer-like uint64_t. */
    "343332313330646d0400000003000000"
    "02000084010000004141414141414141"
    "0100008800000000",
    /* The openQuery parameter dictionary is a uint64_t. */
    "343332313330646d0f0000000b000000"
    "01000002010000000100000202000000"
    "01000002030000000500000707000000"
    "6f70656e517565727957697468506172"
    "616d733a666f72436f6e746578743a00"
    "02000084010000000090785634120000"
    "04000088000000000200000a02000000"
    "0300000a010000000400000c07000000",
    /* The openQuery array is shorter than the requested [0][1] path. */
    "343332313330646d0d00000009000000"
    "01000002010000000100000202000000"
    "01000002030000000500000707000000"
    "6f70656e517565727957697468506172"
    "616d733a666f72436f6e746578743a00"
    "04000088000000000200000a01000000"
    "0300000a010000000400000c07000000",
};

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }

    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }

    return -1;
}

int main(void)
{
    int failures = 0;

    for (size_t i = 0; i < sizeof(payloads) / sizeof(payloads[0]); i++) {
        const char *hex = payloads[i];
        size_t length = strlen(hex) / 2;
        unsigned char bytes[128];
        DALLOC_CTX *query = talloc_zero(NULL, DALLOC_CTX);
        const void *result;

        if (query == NULL || strlen(hex) % 2 != 0 || length > sizeof(bytes)) {
            talloc_free(query);
            return 1;
        }

        for (size_t j = 0; j < length; j++) {
            int hi = hex_digit(hex[2 * j]);
            int lo = hex_digit(hex[2 * j + 1]);

            if (hi < 0 || lo < 0) {
                talloc_free(query);
                return 1;
            }

            bytes[j] = (unsigned char)((hi << 4) | lo);
        }

        if (sl_unpack_len(query, (const char *)bytes, length) != 0) {
            fprintf(stderr, "FAIL: payload %zu did not unpack\n", i + 1);
            failures++;
            talloc_free(query);
            continue;
        }

        if (i < 2) {
            result = dalloc_get(query, "DALLOC_CTX", 0, "DALLOC_CTX", 0,
                                "char *", 0);
        } else {
            result = dalloc_value_for_key(query, "DALLOC_CTX", 0,
                                          "DALLOC_CTX", 1,
                                          "kMDQueryString", "char *");
        }

        if (result != NULL) {
            fprintf(stderr, "FAIL: payload %zu yielded a value\n", i + 1);
            failures++;
        }

        talloc_free(query);
    }

    return failures != 0;
}
#else
int main(void)
{
    return 77;
}
#endif /* WITH_SPOTLIGHT */
