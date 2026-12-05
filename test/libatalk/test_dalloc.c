/*
 * Regression tests for typed dalloc path traversal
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
#include <talloc.h>

#include <atalk/dalloc.h>

static int failures;

static void check(int passed, const char *case_name)
{
    if (!passed) {
        fprintf(stderr, "FAIL: %s\n", case_name);
        failures++;
    }
}

int main(void)
{
    DALLOC_CTX *root = talloc_zero(NULL, DALLOC_CTX);
    DALLOC_CTX *array;
    DALLOC_CTX *args;
    DALLOC_CTX *dict;
    DALLOC_CTX *filemeta;
    uint64_t number = 42;
    const uint64_t *value;
    char *key;

    if (root == NULL) {
        return 1;
    }

    /* The first child has the same small size as the malformed bool RPC. */
    check(dalloc_add_copy(root, &(uint8_t) {
        1
    }, uint8_t) == 0,
    "add scalar first child");
    check(dalloc_get(root, "DALLOC_CTX", 0, "uint64_t", 0) == NULL,
          "get rejects scalar first path component");
    check(dalloc_value_for_key(root, "DALLOC_CTX", 0, "key", "uint64_t") == NULL,
          "lookup rejects scalar first path component");
    /* A misleading talloc name alone does not make a small object a context. */
    uint8_t *small = talloc(root, uint8_t);

    if (small == NULL) {
        talloc_free(root);
        return 1;
    }

    talloc_set_name_const(small, "DALLOC_CTX");
    check(dalloc_add(root, small, DALLOC_CTX) == 0, "add undersized context");
    check(dalloc_get(root, "DALLOC_CTX", 1, "uint64_t", 0) == NULL,
          "get rejects undersized context");
    check(dalloc_value_for_key(root, "DALLOC_CTX", 1,
                               "key", "uint64_t") == NULL,
          "lookup rejects undersized context");
    array = talloc_zero(root, DALLOC_CTX);
    args = talloc_zero(array, DALLOC_CTX);
    dict = talloc_zero(array, DALLOC_CTX);
    filemeta = talloc_zero(array, DALLOC_CTX);

    if (array == NULL || args == NULL || dict == NULL || filemeta == NULL) {
        talloc_free(root);
        return 1;
    }

    talloc_set_name_const(array, "sl_array_t");
    talloc_set_name_const(dict, "sl_dict_t");
    talloc_set_name_const(filemeta, "sl_filemeta_t");
    check(dalloc_add(root, array, DALLOC_CTX) == 0, "add Spotlight array");
    check(dalloc_add(array, args, DALLOC_CTX) == 0, "add argument array");
    check(dalloc_add_copy(args, &number, uint64_t) == 0, "add argument value");
    check(dalloc_add(array, dict, DALLOC_CTX) == 0, "add dictionary");
    key = dalloc_strdup(dict, "key");

    if (key == NULL) {
        talloc_free(root);
        return 1;
    }

    check(dalloc_add(dict, key, char *) == 0, "add dictionary key");
    check(dalloc_add_copy(dict, &number, uint64_t) == 0,
          "add dictionary value");
    check(dalloc_add(array, filemeta, DALLOC_CTX) == 0,
          "add Spotlight file metadata");
    check(dalloc_add_copy(filemeta, &number, uint64_t) == 0,
          "add file metadata value");
    value = dalloc_get(root, "DALLOC_CTX", 2, "DALLOC_CTX", 0,
                       "uint64_t", 0);
    check(value != NULL
          && *value == number, "get descends through array and context");
    value = dalloc_get(root, "DALLOC_CTX", 2, "DALLOC_CTX", 2,
                       "uint64_t", 0);
    check(value != NULL && *value == number, "get descends through file metadata");
    value = dalloc_value_for_key(root, "DALLOC_CTX", 2, "DALLOC_CTX", 1,
                                 "key", "uint64_t");
    check(value != NULL && *value == number, "lookup descends through dictionary");
    /* A scalar with pointer-like contents must never be treated as a context. */
    check(dalloc_add_copy(array, &(uint64_t) {
        UINT64_C(0x4141414141414141)
    },
    uint64_t) == 0, "add pointer-like scalar");
    check(dalloc_get(root, "DALLOC_CTX", 2, "DALLOC_CTX", 3,
                     "uint64_t", 0) == NULL, "get rejects nested scalar");
    check(dalloc_value_for_key(root, "DALLOC_CTX", 2, "DALLOC_CTX", 3,
                               "key", "uint64_t") == NULL,
          "lookup rejects nested scalar");
    check(dalloc_get(root, "DALLOC_CTX", -1, "uint64_t", 0) == NULL,
          "get rejects negative path index");
    check(dalloc_get(root, "DALLOC_CTX", 3, "uint64_t", 0) == NULL,
          "get rejects out-of-range path index");
    check(dalloc_get(args, "uint64_t", -1) == NULL,
          "get rejects negative final index");
    check(dalloc_get(args, "uint64_t", 1) == NULL,
          "get rejects out-of-range final index");
    check(dalloc_value_for_key(root, "DALLOC_CTX", -1,
                               "key", "uint64_t") == NULL,
          "lookup rejects negative path index");
    check(dalloc_value_for_key(root, "DALLOC_CTX", 3,
                               "key", "uint64_t") == NULL,
          "lookup rejects out-of-range path index");
    check(dalloc_value_for_key(root, "DALLOC_CTX", 2, "DALLOC_CTX", 4,
                               "key", "uint64_t") == NULL,
          "lookup rejects short nested array");
    check(dalloc_value_for_key(dict, "missing", "uint64_t") == NULL,
          "lookup rejects missing key");
    check(dalloc_value_for_key(dict, "key", "char *") == NULL,
          "lookup rejects wrong value type");
    check(dalloc_get(args, "char *", 0) == NULL,
          "get rejects wrong final type");
    talloc_free(root);
    return failures != 0;
}
#else
int main(void)
{
    return 77;
}
#endif /* WITH_SPOTLIGHT */
