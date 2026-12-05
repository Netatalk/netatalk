/*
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
 *
 * The permission notice below remains in effect for the material to which
 * it applies. It does not separately license the work of later contributors.
 *
 * Copyright (C) 1990,1993 Regents of The University of Michigan.
 * All Rights Reserved. See COPYRIGHT.
 */

/*!
 * @file
 * @brief Split atalkd.conf lines into words and release parsed lines
 */

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "parseline.h"

#define ARGV_CHUNK_SIZE 128
/*!
 * @brief Split an atalkd.conf line into words
 *
 * The input is NUL-terminated. White space separates the words, and a word
 * in double quotes keeps its spaces. Inside quotes, a backslash escapes a
 * quote, a backslash, or a byte written as three octal digits. Outside quotes,
 * backslashes remain literal. Octal zero is invalid because words are
 * NUL-terminated. On success, the array ends with NULL,
 * and the slot after it holds the line buffer. Release the array with
 * atalkd_freeline. On other statuses, *words is NULL.
 *
 * @param[in] line  configuration line
 * @param[out] words  word array on success, NULL otherwise
 * @returns ATALKD_PARSE_OK for a parsed line, ATALKD_PARSE_IGNORED for a
 *          blank line or comment, ATALKD_PARSE_NOMEM on allocation failure,
 *          or ATALKD_PARSE_SYNTAX for an invalid quote or escape
 */
enum atalkd_parse_status atalkd_parseline(const char *line, char ***words)
{
    const char	 *p;
    int		  argc = 0;
    char	 *buffer, *source, *dest;
    char	**argv;
    *words = NULL;
    /* Ignore empty lines and lines with leading hash marks. */
    p = line;

    while (isspace((unsigned char) * p)) {
        p++;
    }

    if (*p == '#' || *p == '\0') {
        return ATALKD_PARSE_IGNORED;
    }

    buffer = (char *) malloc(strlen(p) + 1);

    if (!buffer) {
        return ATALKD_PARSE_NOMEM;
    }

    strcpy(buffer, p);
    source = buffer;
    dest = buffer;
    argv = (char **) malloc(ARGV_CHUNK_SIZE * sizeof(char *));

    if (!argv) {
        free(buffer);
        return ATALKD_PARSE_NOMEM;
    }

    do {
        bool quoted = *source == '"';
        bool closed = false;

        if (quoted) {
            source++;
        }

        argv[argc++] = dest;

        while (*source != '\0') {
            if (quoted && *source == '"') {
                source++;
                closed = true;
                break;
            }

            if (!quoted && isspace((unsigned char) * source)) {
                break;
            }

            if (!quoted || *source != '\\') {
                *dest++ = *source++;
                continue;
            }

            source++;

            if (*source == '"' || *source == '\\') {
                *dest++ = *source++;
            } else if (source[0] >= '0' && source[0] <= '7' &&
                       source[1] >= '0' && source[1] <= '7' &&
                       source[2] >= '0' && source[2] <= '7') {
                unsigned int value = ((unsigned int)(source[0] - '0') << 6) |
                                     ((unsigned int)(source[1] - '0') << 3) |
                                     (unsigned int)(source[2] - '0');

                if (value == 0 || value > UCHAR_MAX) {
                    goto syntax_error;
                }

                *dest++ = (char)value;
                source += 3;
            } else {
                goto syntax_error;
            }
        }

        if (quoted && (!closed || (*source != '\0' &&
                                   !isspace((unsigned char) * source)))) {
            goto syntax_error;
        }

        while (isspace((unsigned char) * source)) {
            source++;
        }

        *dest++ = '\0';

        /* Make room for a NULL pointer and our special pointer (s.b.) */
        if ((argc + 1) % ARGV_CHUNK_SIZE == 0) {
            char **tmp;
            tmp = (char **) realloc(argv, (argc + 1 + ARGV_CHUNK_SIZE) *
                                    sizeof(*argv));

            if (!tmp) {
                free(argv);
                free(buffer);
                return ATALKD_PARSE_NOMEM;
            }

            argv = tmp;
        }
    } while (*source != '\0');

    argv[argc++] = NULL;
    /* We store our buffer pointer in argv, too, so we can free it later.
     * (But don't tell anyone.)
     */
    argv[argc] = buffer;
    *words = argv;
    return ATALKD_PARSE_OK;
syntax_error:
    free(argv);
    free(buffer);
    return ATALKD_PARSE_SYNTAX;
}

/*!
 * @brief Write a byte sequence as one quoted atalkd.conf word
 *
 * Quotes and backslashes are escaped, and control bytes use three octal
 * digits. NUL bytes cannot be represented in a parsed word.
 *
 * @param[in,out] stream  destination stream
 * @param[in] value  byte sequence to write
 * @param[in] length  readable bytes in value
 * @returns 0 on success, or -1 on a write failure or embedded NUL
 */
int atalkd_write_quoted(FILE *stream, const char *value, size_t length)
{
    if (memchr(value, '\0', length) != NULL) {
        errno = EINVAL;
        return -1;
    }

    if (fputc('"', stream) == EOF) {
        return -1;
    }

    for (size_t i = 0; i < length; i++) {
        unsigned char byte = (unsigned char)value[i];

        if (byte == '"' || byte == '\\') {
            if (fputc('\\', stream) == EOF) {
                return -1;
            }
        } else if (byte < 0x20 || byte == 0x7f) {
            if (fprintf(stream, "\\%03o", (unsigned int)byte) < 0) {
                return -1;
            }

            continue;
        }

        if (fputc(byte, stream) == EOF) {
            return -1;
        }
    }

    return fputc('"', stream) == EOF ? -1 : 0;
}

/*!
 * @brief Free a word array from atalkd_parseline and the line buffer stored
 * after its NULL
 *
 * @param[in] argv  word array, or NULL
 */
void atalkd_freeline(char **argv)
{
    char **tmp = argv;

    if (argv) {
        while (*tmp) {
            tmp++;
        }

        free(*++tmp);
        free(argv);
    }
}
