---
type: C Source File
title: "etc/atalkd/parseline.c"
description: "Split atalkd.conf lines into words and release parsed lines."
resource: "https://github.com/Netatalk/netatalk/blob/main/etc/atalkd/parseline.c"
tags: ["etc/atalkd"]
status: stable
generated: { by: process:okf-from-doxygen/1, at: 2026-12-05T13:17:17+01:00 }
---

Part of the [etc/atalkd](../atalkd.md) subsystem. Built from the commit recorded in [build](../../../build.md).

# Includes

* [parseline.h](parseline.h.md)
* System headers: `ctype.h`, `errno.h`, `limits.h`, `stdbool.h`, `stdio.h`, `stdlib.h`, `string.h`

# Functions

### atalkd_parseline

```c
enum atalkd_parse_status atalkd_parseline(const char *line, char ***words)
```

Defined at lines 57 to 177.

Split an atalkd.conf line into words.

The input is NUL-terminated. White space separates the words, and a word in double quotes keeps its spaces. Inside quotes, a backslash escapes a quote, a backslash, or a byte written as three octal digits. Outside quotes, backslashes remain literal. Octal zero is invalid because words are NUL-terminated. On success, the array ends with NULL, and the slot after it holds the line buffer. Release the array with atalkd_freeline. On other statuses, *words is NULL.

Parameters:
* `line`: configuration line
* `words`: word array on success, NULL otherwise

Returns: ATALKD_PARSE_OK for a parsed line, ATALKD_PARSE_IGNORED for a blank line or comment, ATALKD_PARSE_NOMEM on allocation failure, or ATALKD_PARSE_SYNTAX for an invalid quote or escape

Called by: [readconf](config.c.md#readconf), [writeconf](config.c.md#writeconf)

### atalkd_write_quoted

```c
int atalkd_write_quoted(FILE *stream, const char *value, size_t length)
```

Defined at lines 190 to 222.

Write a byte sequence as one quoted atalkd.conf word.

Quotes and backslashes are escaped, and control bytes use three octal digits. NUL bytes cannot be represented in a parsed word.

Parameters:
* `stream`: destination stream
* `value`: byte sequence to write
* `length`: readable bytes in value

Returns: 0 on success, or -1 on a write failure or embedded NUL

Called by: [writeconf](config.c.md#writeconf)

### atalkd_freeline

```c
void atalkd_freeline(char **argv)
```

Defined at lines 230 to 242.

Free a word array from atalkd_parseline and the line buffer stored after its NULL.

Parameters:
* `argv`: word array, or NULL

Called by: [readconf](config.c.md#readconf), [writeconf](config.c.md#writeconf)

# Macros

* Undocumented: `ARGV_CHUNK_SIZE`
