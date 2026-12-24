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
 * @brief Tests of markline(), the line reader of papd's job input
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "etc/papd/file.h"

/*!
 * @brief Read a job's last line, which has no line end and fills its buffer
 *        after one consumed byte
 *
 * @returns EXIT_SUCCESS when the line starts at the buffer's data, else
 *          EXIT_FAILURE
 */
int main(void)
{
    struct papfile pf = { 0 };
    char *start = NULL;
    int linelength = 0;
    int crlflength = 0;
    int result;
    int at_data;
    int passed;

    if ((pf.pf_buf = malloc(8)) == NULL) {
        perror("malloc");
        return EXIT_FAILURE;
    }

    pf.pf_bufsize = 8;
    pf.pf_data = pf.pf_buf + 1;
    pf.pf_datalen = 7;
    memcpy(pf.pf_data, "abcdefg", 7);
    pf.pf_state = PF_EOF;
    result = markline(&pf, &start, &linelength, &crlflength);
    at_data = start == pf.pf_data;
    passed = result == 1 && at_data && linelength == 7 && crlflength == 1
             && memcmp(pf.pf_data, "abcdefg\n", 8) == 0;
    free(pf.pf_buf);

    if (!passed) {
        fprintf(stderr, "markline answered %d, line %d+%d, start %s\n",
                result, linelength, crlflength,
                at_data ? "at the data" : "elsewhere");
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
