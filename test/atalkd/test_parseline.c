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
 */

/*!
 * @file
 * @brief Regression tests for atalkd.conf line parsing
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "../../etc/atalkd/parseline.h"

static int failures;

static void check_line(const char *line, const char *const *expected,
                       size_t expected_count)
{
    char **words = NULL;
    enum atalkd_parse_status status = atalkd_parseline(line, &words);

    if (status != ATALKD_PARSE_OK || words == NULL) {
        fprintf(stderr, "FAIL: parser rejected %s\n", line);
        failures++;
        atalkd_freeline(words);
        return;
    }

    for (size_t i = 0; i < expected_count; i++) {
        if (words[i] == NULL || strcmp(words[i], expected[i]) != 0) {
            fprintf(stderr, "FAIL: word %zu in %s\n", i, line);
            failures++;
            atalkd_freeline(words);
            return;
        }
    }

    if (words[expected_count] != NULL) {
        fprintf(stderr, "FAIL: extra words in %s\n", line);
        failures++;
    }

    atalkd_freeline(words);
}

static void check_ignored(const char *line)
{
    char **words = NULL;
    enum atalkd_parse_status status = atalkd_parseline(line, &words);

    if (status != ATALKD_PARSE_IGNORED || words != NULL) {
        fprintf(stderr, "FAIL: parser accepted %s\n", line);
        failures++;
        atalkd_freeline(words);
    }
}

static void check_invalid(const char *line)
{
    char **words = NULL;
    enum atalkd_parse_status status = atalkd_parseline(line, &words);

    if (status != ATALKD_PARSE_SYNTAX || words != NULL) {
        fprintf(stderr, "FAIL: parser accepted malformed line %s\n", line);
        failures++;
        atalkd_freeline(words);
    }
}

static void check_round_trip(const char *zone)
{
    const char *expected[] = { "eth0", "-zone", zone };
    char line[256];
    FILE *stream = tmpfile();

    if (stream == NULL) {
        fprintf(stderr, "FAIL: could not open temporary stream\n");
        failures++;
        return;
    }

    if (fputs("eth0 -zone ", stream) == EOF ||
            atalkd_write_quoted(stream, zone, strlen(zone)) < 0 ||
            fputc('\n', stream) == EOF) {
        fprintf(stderr, "FAIL: could not write zone\n");
        failures++;
        fclose(stream);
        return;
    }

    rewind(stream);

    if (fgets(line, sizeof(line), stream) == NULL) {
        fprintf(stderr, "FAIL: could not read written zone\n");
        failures++;
    } else {
        check_line(line, expected, 3);
    }

    fclose(stream);
}

static void check_unwritable_zone(void)
{
    const char zone[] = { 'a', '\0', 'b' };
    FILE *stream = tmpfile();

    if (stream == NULL) {
        fprintf(stderr, "FAIL: could not open temporary stream\n");
        failures++;
        return;
    }

    errno = 0;

    if (atalkd_write_quoted(stream, zone, sizeof(zone)) != -1 ||
            errno != EINVAL) {
        fprintf(stderr, "FAIL: writer accepted an embedded NUL\n");
        failures++;
    }

    fclose(stream);
}

int main(void)
{
    const char *interface[] = { "eth0" };
    const char *quoted[] = { "eth0", "-zone", "Research Systems" };
    const char *escaped[] = { "eth0", "-zone", "A\"B\\C\031" };
    const char *literal[] = { "eth0", "-zone", "A\\B" };
    const char *options[] = { "eth0", "-phase", "2" };
    const char *many_words[400];
    char many[802];
    check_ignored("");
    check_ignored(" \t");
    check_ignored("  # comment\n");
    check_line("eth0", interface, 1);
    check_line("eth0 -zone \"Research Systems\"", quoted, 3);
    check_line("eth0 -zone \"A\\\"B\\\\C\\031\"", escaped, 3);
    check_line("eth0 -zone A\\B", literal, 3);
    check_line("eth0 -phase 2\n", options, 3);
    check_invalid("eth0 -zone \"unterminated");
    check_invalid("eth0 -zone \"bad\\");
    check_invalid("eth0 -zone \"bad\\q\"");
    check_invalid("eth0 -zone \"bad\\12\"");
    check_invalid("eth0 -zone \"bad\\000\"");
    check_invalid("eth0 -zone \"bad\\400\"");
    check_invalid("eth0 -zone \"ok\"tail");
    check_round_trip("Research Systems");
    check_round_trip("A\"B\\C");
    check_round_trip("control \031 and \177");
    check_round_trip("line\nbreak");
    check_round_trip("caf\303\251");
    check_unwritable_zone();

    for (size_t i = 0; i < 400; i++) {
        many[2 * i] = 'a';
        many[2 * i + 1] = ' ';
        many_words[i] = "a";
    }

    many[800] = '\n';
    many[801] = '\0';
    check_line(many, many_words, 400);
    return failures ? 1 : 0;
}
