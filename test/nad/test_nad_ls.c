/*
 * Copyright (C) 2026 Andy Lemin (andylemin)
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

/*!
 * @file
 * @brief Tests of nad ls's type and creator columns, and of its columns for
 *        metadata without Finder info, built with a signed plain char
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static int outside;

/*!
 * @brief isalnum(), counting each argument that is neither EOF nor an
 *        unsigned char
 */
static int contract_isalnum(int c)
{
    if (c != EOF && (c < 0 || c > UCHAR_MAX)) {
        outside++;
        return 0;
    }

    return isalnum(c);
}

#undef isalnum //NOSONAR c:S959: a macro in glibc's <ctype.h>
#define isalnum(c) contract_isalnum(c)
#define ad_close nad_ls_test_ad_close
#define ad_entry nad_ls_test_ad_entry
#define ad_getattr nad_ls_test_ad_getattr
#define ad_init nad_ls_test_ad_init
#define ad_metadata nad_ls_test_ad_metadata
#define closevol nad_ls_test_closevol
#define openvol_optional nad_ls_test_openvol_optional
#define set_signal nad_ls_test_set_signal
#include "../../bin/nad/nad_ls.c"
#undef isalnum
#undef ad_close
#undef ad_entry
#undef ad_getattr
#undef ad_init
#undef ad_metadata
#undef closevol
#undef openvol_optional
#undef set_signal

/* Finder info whose type starts with a byte above 0x7f */
static char finder_info[ADEDLEN_FINDERI] = "\xc4" "ABCNADT";
static int without_finder_info;

/* Stand-ins for the metadata calls of print_flags() */
void nad_ls_test_ad_init(struct adouble *ad, const struct vol *vol)
{
    (void)vol;
    memset(ad, 0, sizeof(*ad));
}

int nad_ls_test_ad_metadata(const char *name, int flags, struct adouble *ad)
{
    (void)name;
    (void)flags;
    (void)ad;
    return 0;
}

void *nad_ls_test_ad_entry(const struct adouble *ad, int eid)
{
    (void)ad;
    return eid == ADEID_FINDERI && !without_finder_info ? finder_info : NULL;
}

int nad_ls_test_ad_getattr(const struct adouble *ad, uint16_t *attr)
{
    (void)ad;
    *attr = 0;
    return 0;
}

int nad_ls_test_ad_close(struct adouble *ad, int flags)
{
    (void)ad;
    (void)flags;
    return 0;
}

/* Stand-ins for nad_util.c's signal flag and the volume and signal helpers
 * that nad_ls() uses */
volatile sig_atomic_t alarmed;

int nad_ls_test_openvol_optional(AFPObj *obj, const char *path,
                                 afpvol_t *vol)
{
    (void)obj;
    (void)path;
    (void)vol;
    return -1;
}

void nad_ls_test_closevol(afpvol_t *vol)
{
    (void)vol;
}

void nad_ls_test_set_signal(void)
{
    /* The test sends nad ls no signal */
}

/*!
 * @brief Print the columns of a file whose type starts with a byte above
 *        0x7f, and of a file whose metadata holds no Finder info
 *
 * @returns EXIT_SUCCESS when every type and creator byte reaches isalnum()
 *          as an unsigned char, else EXIT_FAILURE
 */
int main(void)
{
    static struct vol volume;
    afpvol_t vol = { .vol = &volume };
    struct stat st = { .st_mode = S_IFREG | 0644 };
    char path[] = "file";
    print_flags(path, &vol, &st);
    putchar('\n');
    without_finder_info = 1;
    print_flags(path, &vol, &st);
    putchar('\n');

    if (outside != 0) {
        fprintf(stderr, "isalnum() got %d negative argument(s)\n", outside);
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
