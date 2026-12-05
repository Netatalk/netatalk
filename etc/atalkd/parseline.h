/*!
 * @file
 * @brief Status and ownership interface for atalkd.conf line parsing
 */

#ifndef ATALKD_PARSELINE_H
#define ATALKD_PARSELINE_H

#include <stddef.h>
#include <stdio.h>

enum atalkd_parse_status {
    ATALKD_PARSE_IGNORED,
    ATALKD_PARSE_OK,
    ATALKD_PARSE_NOMEM,
    ATALKD_PARSE_SYNTAX
};

enum atalkd_parse_status atalkd_parseline(const char *line, char ***words);
void atalkd_freeline(char **argv);
int atalkd_write_quoted(FILE *stream, const char *value, size_t length);

#endif /* ATALKD_PARSELINE_H */
