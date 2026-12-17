/*
 * Copyright (C) 2012 Frank Lahm <franklahm@gmail.com>
 * Copyright (C) 2023-2026 Daniel Markstedt <daniel@mindani.net>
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
 * @brief Reading afp.conf and extmap.conf: server options, volume definitions,
 * and the extension map
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <inttypes.h>
#include <stdbool.h>

#if HAVE_LANGINFO_H
#include <langinfo.h>
#endif
#include <libgen.h>

#if HAVE_LOCALE_H
#include <locale.h>
#endif

#include <netdb.h>
#include <netinet/in.h>
#include <pwd.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#include <atalk/bstrlib_compat.h>

#ifdef HAVE_INIPARSER_INIPARSER_H
#include <iniparser/iniparser.h>
#else
#include <iniparser.h>
#endif

#include <atalk/afp.h>
#include <atalk/util.h>
#include <atalk/logger.h>
#include <atalk/ea.h>
#include <atalk/globals.h>
#include <atalk/iniparser_util.h>
#include <atalk/errchk.h>
#include <atalk/unix.h>
#include <atalk/cnid.h>
#include <atalk/cnid_private.h>
#include <atalk/dsi.h>
#include <atalk/asp.h>
#include <atalk/uuid.h>
#include <atalk/netatalk_conf.h>

#define VOLPASSLEN  8
#ifndef UUID_PRINTABLE_STRING_LENGTH
#define UUID_PRINTABLE_STRING_LENGTH 37
#endif

#define IS_VAR(a, b) (strncmp((a), (b), 2) == 0)

/**************************************************************
 * Locals
 **************************************************************/

/*! whether there's generic user home share in config ("~" or "~/path", but not "~user") */
static int have_uservol = 0;
static struct vol *Volumes = NULL;
static uint16_t lastvid = 0;

/*!
 * @brief Test seam: set the volume-id counter
 *
 * Saturating it (UINT16_MAX) makes the next creatvol() take the
 * vid-overflow failure path.  Lives here because the static it mutates
 * does; declared in the test-local subtests_conf.h, not the public API.
 *
 * @param[in] vid  new counter value (unload_volumes() resets it to 0)
 */
void conf_testutil_set_lastvid(uint16_t vid)
{
    lastvid = vid;
}

static FILE *state_file_read(const char *path);

/*!
 * @brief Set the 16-byte server signature
 *
 * The signature option gives up to 16 bytes; else afp_signature.conf holds a
 * line per host name, and a host without one gets 16 random bytes appended.
 *
 * @param[in,out] options  server options with the signature option, the host
 *                         name, and the file path
 * @returns true for a signature that lasts beyond this run
 */
static bool set_signature(struct afp_options *options)
{
    const bool user_state = (options->flags & OPTION_USER_STATE) != 0;
    bool kept = true;
    int fd;
    struct stat tmpstat;
    const char *servername_conf;
    int header = 0;
    char buf[1024], *p;
    FILE *fp = NULL;
    size_t len;
    char *server_tmp;
    server_tmp = options->hostname;
    len = strlen(options->signatureopt);

    if (len == 0) {
        goto server_signature_auto;   /* default */
    } else if (len < 3) {
        LOG(log_warning, logtype_afpd, "WARNING: signature string %s is very short !",
            options->signatureopt);
        goto server_signature_user;
    } else if (len > 16) {
        LOG(log_warning, logtype_afpd, "WARNING: signature string %s is very long !",
            options->signatureopt);
        len = 16;
        goto server_signature_user;
    } else {
        LOG(log_info, logtype_afpd, "signature string is %s.", options->signatureopt);
        goto server_signature_user;
    }

server_signature_user:
    /* Signature is defined in afp.conf */
    memset(options->signature, 0, 16);
    memcpy(options->signature, options->signatureopt, len);
    goto server_signature_done;
server_signature_auto:

    /* Signature type is auto, using afp_signature.conf */
    /* conf file exists? */
    if (!stat(options->sigconffile, &tmpstat)) {
        /* read open? */
        if ((fp = user_state ? state_file_read(options->sigconffile)
                  : fopen(options->sigconffile, "r")) != NULL) {
            /* scan in the conf file */
            while (fgets(buf, sizeof(buf), fp) != NULL) {
                const char *line_end = buf + strlen(buf);
                p = buf;

                while (p < line_end && isblank((unsigned char) * p)) { //NOSONAR csecurity:S9340: an unsigned char is in the ctype range
                    p++;
                }

                if (p == line_end || (*p == '#') || (*p == '\n')) {
                    /* invalid line */
                    continue;
                }

                if (*p == '"') {
                    p++;

                    if ((servername_conf = strtok(p, "\"")) == NULL) {
                        /* syntax error: invalid quoted servername */
                        continue;
                    }
                } else {
                    if ((servername_conf = strtok(p, " \t")) == NULL) {
                        /* syntax error: invalid servername */
                        continue;
                    }
                }

                p = strchr(p, '\0');

                if (p == line_end) {
                    /* no separator before the end of the line */
                    continue;
                }

                p++;

                if (*p == '\0') {
                    /* syntax error: missing signature */
                    continue;
                }

                if (strcmp(server_tmp, servername_conf)) {
                    /* another servername */
                    continue;
                }

                while (p < line_end && isblank((unsigned char) * p)) {
                    p++;
                }

                if (p == line_end) {
                    /* syntax error: missing signature */
                    continue;
                }

                if (16 == sscanf(p,
                                 "%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX%2hhX",
                                 &options->signature[0], &options->signature[1],
                                 &options->signature[2], &options->signature[3],
                                 &options->signature[4], &options->signature[5],
                                 &options->signature[6], &options->signature[7],
                                 &options->signature[8], &options->signature[9],
                                 &options->signature[10], &options->signature[11],
                                 &options->signature[12], &options->signature[13],
                                 &options->signature[14], &options->signature[15]
                                )) {
                    fclose(fp);
                    /* found in conf file */
                    goto server_signature_done;
                }
            }

            /* root adds no line to a user's file */
            if (user_state) {
                fclose(fp);
                fp = NULL;
                goto server_signature_random;
            }

            /* append because not found */
            if ((fp = freopen(options->sigconffile, "a+", fp)) != NULL) {
                fseek(fp, 0L, SEEK_END);

                /* size = 0 */
                if (ftell(fp) == 0) {
                    header = 1;
                    goto server_signature_random;
                } else {
                    int last_char;
                    fseek(fp, -1L, SEEK_END);
                    last_char = fgetc(fp);

                    /* Seek between reading and writing on an update stream. */
                    if (fseek(fp, 0L, SEEK_END) != 0) {
                        LOG(log_error, logtype_afpd,
                            "ERROR: Cannot seek in %s (%s). "
                            "Using one-time signature.",
                            options->sigconffile, strerror(errno));
                        fclose(fp);
                        fp = NULL;
                        goto server_signature_random;
                    }

                    if (last_char != '\n') {
                        /* last char is \n? */
                        fputc('\n', fp);
                    }

                    goto server_signature_random;
                }
            } else {
                LOG(log_error, logtype_afpd,
                    "ERROR: Cannot write in %s (%s). Using one-time signature.",
                    options->sigconffile, strerror(errno));
                goto server_signature_random;
            }
        } else {
            LOG(log_error, logtype_afpd,
                "ERROR: Cannot read %s (%s). Using one-time signature.",
                options->sigconffile, strerror(errno));
            goto server_signature_random;
        }
    } else if (!user_state) {
        /* conf file don't exist; root makes no file of a user's */
        if ((fd = creat(options->sigconffile, 0644)) < 0) {
            LOG(log_error, logtype_afpd,
                "ERROR: Cannot create %s (%s). Using one-time signature.",
                options->sigconffile, strerror(errno));
            goto server_signature_random;
        }

        if ((fp = fdopen(fd, "w")) == NULL) {
            LOG(log_error, logtype_afpd,
                "ERROR: Cannot fdopen %s (%s). Using one-time signature.",
                options->sigconffile, strerror(errno));
            close(fd);
            goto server_signature_random;
        }

        header = 1;
        goto server_signature_random;
    }

server_signature_random:
    /* generate signature from random number */
    randombytes(options->signature, 16);
    kept = false;

    if (fp && header) {
        /* conf file is created or size=0 */
        fprintf(fp, "# DON'T TOUCH NOR COPY THOUGHTLESSLY!\n");
        fprintf(fp, "# This file is auto-generated by afpd.\n");
        fprintf(fp, "# \n");
        fprintf(fp,
                "# ServerSignature is unique identifier used to prevent logging on to\n");
        fprintf(fp, "# the same server twice.\n");
        fprintf(fp, "# \n");
        fprintf(fp,
                "# If setting \"signature = xxxxx\" in afp.conf, this file is not used.\n\n");
    }

    if (fp) {
        fprintf(fp, "\"%s\"\t", server_tmp);

        for (int i = 0; i < 16; i++) {
            fprintf(fp, "%02X", (options->signature)[i]);
        }

        fprintf(fp, "%s", "\n");
        kept = fclose(fp) == 0;
    }

server_signature_done:
    /* retrun */
    LOG(log_info, logtype_afpd,
        "signature is %02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X",
        (options->signature)[0], (options->signature)[1],
        (options->signature)[2], (options->signature)[3],
        (options->signature)[4], (options->signature)[5],
        (options->signature)[6], (options->signature)[7],
        (options->signature)[8], (options->signature)[9],
        (options->signature)[10], (options->signature)[11],
        (options->signature)[12], (options->signature)[13],
        (options->signature)[14], (options->signature)[15]);
    return kept;
}

/*!
 * @brief The UUID a volume name implies with the server's signature
 *
 * Two 64-bit FNV-1a passes over the signature and the name fill the 16
 * bytes, which take the version 8 and variant bits of RFC 9562.
 *
 * @param[in] signature  the server's 16-byte signature
 * @param[in] volname    local name of the volume
 * @returns the UUID string, which the caller frees, or NULL without memory
 */
static char *derive_vol_uuid(const unsigned char *signature,
                             const char *volname)
{
    atalk_uuid_t id;
    uint64_t hash = 0xcbf29ce484222325ULL;

    for (int half = 0; half < 2; half++) {
        for (int i = 0; i < 16; i++) {
            hash = (hash ^ signature[i]) * 0x100000001b3ULL;
        }

        for (const unsigned char *c = (const unsigned char *)volname; *c; c++) {
            hash = (hash ^ *c) * 0x100000001b3ULL;
        }

        /* the second pass starts where the first ended */
        hash = (hash ^ 0xff) * 0x100000001b3ULL;

        for (int i = 0; i < 8; i++) {
            id[half * 8 + i] = (unsigned char)(hash >> (56 - 8 * i));
        }
    }

    id[6] = (id[6] & 0x0f) | 0x80;
    id[8] = (id[8] & 0x3f) | 0x80;
    return strdup(uuid_bin2string(id));
}

/*!
 * @brief Test seam for derive_vol_uuid(), whose result must never change
 *
 * Declared in the test-local subtests_conf.h, not the public API.
 *
 * @param[in] signature  a 16-byte server signature
 * @param[in] volname    local name of the volume
 * @returns the UUID string, which the caller frees, or NULL without memory
 */
char *conf_testutil_derive_vol_uuid(const unsigned char *signature,
                                    const char *volname)
{
    return derive_vol_uuid(signature, volname);
}

/*!
 * @brief Open a state file to read, without following a link
 *
 * @param[in] path  the state file
 * @returns the stream, or NULL with errno set, ENOENT for no file
 */
static FILE *state_file_read(const char *path)
{
    struct stat st;
    FILE *fp;
    int err;
    const int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

    if (fd < 0) {
        /* the errno of an O_NOFOLLOW open of a link varies by platform */
        err = errno;
        errno = lstat(path, &st) == 0 && S_ISLNK(st.st_mode) ? ELOOP : err;
        return NULL;
    }

    if (fstat(fd, &st) != 0) {
        err = errno;
    } else if (!S_ISREG(st.st_mode) || (st.st_nlink != 1 && st.st_uid != 0)) {
        err = EINVAL;
    } else if ((fp = fdopen(fd, "r")) != NULL) {
        return fp;
    } else {
        err = errno;
    }

    close(fd);
    errno = err;
    return NULL;
}

/*!
 * @brief Whether text starts with a UUID of 8-4-4-4-12 hex digits
 *
 * @param[in] s  text of at least 36 characters
 * @returns true for such a UUID
 */
static bool uuid_text_valid(const char *s)
{
    for (int i = 0; i < 36; i++) {
        const bool dash = i == 8 || i == 13 || i == 18 || i == 23;

        if (dash ? s[i] != '-' : !isxdigit((unsigned char)s[i])) {
            return false;
        }
    }

    return true;
}

/*!
 * @brief Find a volume's UUID in the volume UUID file
 *
 * Each line holds the volume name and then the UUID, either in double quotes.
 * The first line that names the volume decides.
 *
 * @param[in]  text       the file's text
 * @param[in]  len        its length
 * @param[in]  volname    local name of the volume
 * @param[out] malformed  set when that line's UUID is no 8-4-4-4-12 hex digits
 * @returns the UUID in upper case, which the caller frees, or NULL
 */
static char *uuid_file_find(const char *text, size_t len, const char *volname,
                            bool *malformed)
{
    char buf[1024], uuid[UUID_PRINTABLE_STRING_LENGTH], *p;
    char *volname_conf;
    const char *next = text;
    const char *const end = text + len;
    *malformed = false;

    /* each line as fgets() into buf takes it: through its newline, or the
     * buffer's size less one; illumos' fmemopen() rereads its start */
    while (next < end) {
        const char *nl = memchr(next, '\n', (size_t)(end - next));
        size_t n = nl != NULL ? (size_t)(nl - next) + 1 : (size_t)(end - next);

        if (n > sizeof(buf) - 1) {
            n = sizeof(buf) - 1;
        }

        memcpy(buf, next, n);
        buf[n] = '\0';
        next += n;
        /* strtok replaces a separator with NUL; keep the original end. */
        const char *line_end = buf + strlen(buf);
        p = buf;

        while (p && isblank((unsigned char) * p)) {
            p++;
        }

        if (!p || (*p == '#') || (*p == '\n')) {
            /* invalid line */
            continue;
        }

        if (*p == '"') {
            p++;
            volname_conf = strtok(p, "\"");

            if (volname_conf == NULL) {
                /* syntax error */
                continue;
            }
        } else {
            volname_conf = strtok(p, " \t");

            if (volname_conf == NULL) {
                /* syntax error: invalid name */
                continue;
            }
        }

        p = strchr(p, '\0');

        if (p == line_end) {
            /* The name had no separator; there is no UUID to read. */
            continue;
        }

        p++;

        if (*p == '\0') {
            /* syntax error */
            continue;
        }

        if (strcmp(volname, volname_conf) != 0) {
            /* another volume name */
            continue;
        }

        while (p && isblank((unsigned char) * p)) {
            p++;
        }

        const size_t quoted = *p == '"';
        p += quoted;

        if (strnlen(p, 36) < 36 || !uuid_text_valid(p)
                || (quoted && p[36] != '"')
                || (p[36 + quoted] != '\0' && !isspace((unsigned char)p[36 + quoted]))) {
            *malformed = true;
            return NULL;
        }

        for (int i = 0; i < 36; i++) {
            uuid[i] = (char)toupper((unsigned char)p[i]);
        }

        uuid[36] = '\0';
        LOG(log_debug, logtype_afpd, "get_uuid('%s'): UUID: '%s'", volname, uuid);
        return strdup(uuid);
    }

    return NULL;
}

/*!
 * @brief Whether only root may add an entry to the UUID file's directory
 *
 * @param[in] obj  AFP object with the UUID file path
 * @returns true for such a directory
 */
static bool uuid_dir_closed(const AFPObj *obj)
{
    char dir[MAXPATHLEN];
    struct stat st;
    snprintf(dir, sizeof(dir), "%s", obj->options.uuidconf);
    const int fd = open(dirname(dir), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const bool closed = fd >= 0 && fstat(fd, &st) == 0
                        && cnid_dir_closed(fd, &st);

    if (fd >= 0) {
        close(fd);
    }

    return closed;
}

/*!
 * @brief Keep the volume UUID file writable by root alone
 *
 * An earlier release's sessions wrote it with their umask.
 *
 * @param[in] obj  AFP object with the UUID file path
 */
void uuid_file_prepare(const AFPObj *obj)
{
    struct stat st;
    const int fd = open(obj->options.uuidconf, O_RDONLY | O_NOFOLLOW
                        | O_NONBLOCK | O_CLOEXEC);

    if (fd < 0) {
        return;
    }

    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == 0
            && (st.st_mode & 022) != 0) {
        const mode_t mode = st.st_mode & 07755;

        if (st.st_nlink != 1 && !uuid_dir_closed(obj)) {
            LOG(log_warning, logtype_afpd,
                "%s: mode %04o and %ju names; left as it is: put a copy in its "
                "place (cp -p, then mv)", obj->options.uuidconf,
                (unsigned int)(st.st_mode & 07777), (uintmax_t)st.st_nlink);
        } else if (fchmod(fd, mode) == 0) {
            LOG(log_note, logtype_afpd,
                "%s: mode %04o changed to %04o: only root writes it",
                obj->options.uuidconf, (unsigned int)(st.st_mode & 07777),
                (unsigned int)mode);
        } else {
            LOG(log_error, logtype_afpd,
                "%s: mode %04o lets others write it, and its change to %04o "
                "failed: %s; chmod go-w it", obj->options.uuidconf,
                (unsigned int)(st.st_mode & 07777), (unsigned int)mode,
                strerror(errno));
        }
    }

    close(fd);
}

/* the volume UUID file as the last parse read it, which sessions inherit at
 * their fork; its error, 0 for none */
static char *uuid_text;
static size_t uuid_text_len;
static int uuid_text_err;
/* whether the last parse's signature outlives this run, as its UUIDs must */
static bool signature_kept;

/*!
 * @brief Read the volume UUID file into memory, at each parse
 *
 * @param[in] obj  AFP object with the UUID file path
 */
static void uuid_file_load(const AFPObj *obj)
{
    char buf[4096];
    size_t n;
    FILE *fp = state_file_read(obj->options.uuidconf);
    const int err = fp == NULL && errno != ENOENT ? errno : 0;
    free(uuid_text);
    uuid_text = NULL;
    uuid_text_len = 0;
    uuid_text_err = err;

    if (err != 0) {
        LOG(log_error, logtype_afpd, "get_uuid: %s: %s%s",
            obj->options.uuidconf, strerror(err), err == EACCES
            ? "; each directory above it must let the server search it"
            : err == EINVAL || err == ELOOP
            ? "; it is a link, or a user's file with a second name: put a "
            "copy of it in its place" : "");
        return;
    }

    while (fp != NULL && (n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        char *grown = realloc(uuid_text, uuid_text_len + n + 1);

        if (grown == NULL) {
            uuid_text_err = ENOMEM;
            break;
        }

        uuid_text = grown;
        memcpy(uuid_text + uuid_text_len, buf, n);
        uuid_text_len += n;
        uuid_text[uuid_text_len] = '\0'; //NOSONAR csecurity:S9340: the realloc() above leaves room for uuid_text_len + 1 bytes
    }

    if (fp != NULL) {
        if (ferror(fp) && uuid_text_err == 0) {
            uuid_text_err = EIO;
        }

        fclose(fp);
    }

    if (uuid_text_err != 0) {
        LOG(log_error, logtype_afpd,
            "get_uuid: %s: %s; volumes without 'volume uuid' are refused "
            "until a reload reads it whole", obj->options.uuidconf,
            strerror(uuid_text_err));
    }
}

/*!
 * @brief Return a volume's UUID: its line in the UUID file, else a derived one
 *
 * The call returns the UUID in upper case.
 *
 * @param[in] obj      AFP object with the server's signature
 * @param[in] volname  local name of the volume
 * @param[in] tell     log a missing UUID, and a derived one with the line that
 *                     keeps it: the master's load, not each session's
 * @returns the UUID string, which the caller frees, or NULL, logged when tell
 *          is set or by the parse for a file it could not read
 */
static char *get_vol_uuid(const AFPObj *obj, const char *volname, bool tell)
{
    char *found = NULL;
    bool malformed = false;

    if (uuid_text_err != 0) {
        return NULL;
    }

    if (uuid_text_len > 0) {
        found = uuid_file_find(uuid_text, uuid_text_len, volname, &malformed);
    }

    if (malformed) {
        if (tell) {
            LOG(log_error, logtype_afpd,
                "volume '%s': no UUID: its line in %s holds no 8-4-4-4-12 hex "
                "digits: correct the line", volname, obj->options.uuidconf);
        }

        return NULL;
    }

    if (found == NULL && !signature_kept) {
        if (tell) {
            LOG(log_error, logtype_afpd,
                "volume '%s': no UUID: %s has no line for it, and the "
                "signature lasts this run only: set 'volume uuid'", volname,
                obj->options.uuidconf);
        }

        return NULL;
    }

    if (found != NULL) {
        return found;
    }

    char *derived = derive_vol_uuid(obj->options.signature, volname);

    if (tell && derived != NULL) {
        LOG(log_note, logtype_afpd,
            "volume '%s': UUID %s, from the signature; to keep it, add to "
            "%s: \"%s\" %s", volname, derived, obj->options.uuidconf, volname,
            derived);
    }

    return derived;
}

/*!
 * @brief Test seam: set the signature again, from a test's own signature file
 *
 * Declared in the test-local subtests_conf.h, not the public API.
 *
 * @param[in,out] options  server options with the signature option, the host
 *                         name, and the file path
 * @returns true for a signature that lasts beyond this run
 */
bool conf_testutil_set_signature(struct afp_options *options)
{
    signature_kept = set_signature(options);
    return signature_kept;
}

/*!
 * @brief Test seam: read the volume UUID file again, from a test's own file
 *
 * Declared in the test-local subtests_conf.h, not the public API.
 *
 * @param[in] obj  AFP object with the UUID file path
 */
void conf_testutil_uuid_reload(const AFPObj *obj)
{
    uuid_file_load(obj);
}

#define EABUFSZ 4

/*!
 * @brief Whether an EA call's error says the filesystem has no EAs
 *
 * illumos and Solaris answer EINVAL.
 *
 * @param[in] err  errno of the call
 * @returns true for such an error
 */
static bool ea_unsupported(int err)
{
    return err == ENOTSUP || err == EOPNOTSUPP || err == ENOSYS
           || err == EINVAL;
}

/*!
 * @brief Tell whether the filesystem of a volume supports extended attributes
 *
 * The marker attribute org.netatalk.has-Extended-Attributes on the volume
 * root answers at once; the masters set it on every configured volume.
 *
 * @param[in] vol  volume
 * @returns 1 with support, 0 without
 */
static int do_check_ea_support(const struct vol *vol)
{
    int haseas;
    const char *eaname = "org.netatalk.has-Extended-Attributes";
    const char *eacontent = "yes";
    char buf[EABUFSZ];

    if (sys_lgetxattr(vol->v_path, eaname, buf, EABUFSZ) != -1) {
        return 1;
    }

    /* the read tells no support even on a root the user cannot write */
    if (ea_unsupported(errno)) {
        LOG(log_warning, logtype_afpd,
            "volume \"%s\" does not support Extended Attributes: %s",
            vol->v_localname, strerror(errno));
        return 0;
    }

    if (vol->v_flags & AFPVOL_RO) {
        LOG(log_debug, logtype_afpd,
            "read-only volume '%s', can't test for EA support, assuming yes",
            vol->v_localname);
        return 1;
    }

    if ((sys_setxattr(vol->v_path, eaname, eacontent, strlen(eacontent) + 1,
                      0)) == 0) {
        haseas = 1;
    } else if (ea_unsupported(errno)) {
        LOG(log_warning, logtype_afpd,
            "volume \"%s\" does not support Extended Attributes: %s",
            vol->v_localname, strerror(errno));
        haseas = 0;
    } else {
        LOG(log_info, logtype_afpd,
            "volume \"%s\": can't test for EA support (%s), assuming yes",
            vol->v_localname, strerror(errno));
        haseas = 1;
    }

    return haseas;
}

/*!
 * @brief Pick the EA backend and the AppleDouble version of a volume by its EA
 * support
 *
 * With ea = auto the volume gets sys or ad. With AppleDouble in extended
 * attributes and no support, the volume falls back to AppleDouble v2 files.
 *
 * @param[in,out] vol  volume
 */
static void check_ea_support(struct vol *vol)
{
    int haseas;
    haseas = do_check_ea_support(vol);

    if (vol->v_vfs_ea == AFPVOL_EA_AUTO) {
        if (haseas) {
            vol->v_vfs_ea = AFPVOL_EA_SYS;
        } else {
            vol->v_vfs_ea = AFPVOL_EA_AD;
        }
    }

    if (vol->v_adouble == AD_VERSION_EA) {
        if (!haseas) {
            vol->v_adouble = AD_VERSION2;
        }
    }
}

/*!
 * @brief Check whether a volume supports ACLs
 *
 * @param[in] vol  volume
 *
 * @returns        0 if not, 1 if yes
 */
static int check_vol_acl_support(const struct vol *vol)
{
    int ret = 0;
#ifdef HAVE_NFSV4_ACLS
    ace_t *aces = NULL;
    ret = 1;

    if (get_nfsv4_acl(vol->v_path, &aces) == -1) {
        ret = 0;
    }

#endif
#ifdef HAVE_POSIX_ACLS
    acl_t acl = NULL;
    ret = 1;

    if ((acl = acl_get_file(vol->v_path, ACL_TYPE_ACCESS)) == NULL) {
        ret = 0;
    }

#endif
#ifdef HAVE_NFSV4_ACLS

    if (aces) {
        free(aces);
    }

#endif
#ifdef HAVE_POSIX_ACLS

    if (acl) {
        acl_free(acl);
    }

#endif /* HAVE_POSIX_ACLS */
    LOG(log_info, logtype_afpd, "Volume \"%s\" ACL support: %s",
        vol->v_path, ret ? "yes" : "no");
    return ret;
}

/*!
 * @brief Expand the variables of an afp.conf value
 *
 * The variables are:
 * @code
 * $b   basename of path
 * $c   client address with port, or net.node over AppleTalk
 * $d   volume path on the server
 * $f   full name, the gecos field up to its first comma
 * $g   primary group of the user
 * $h   host name
 * $i   client address without port, or the network number over AppleTalk
 * $s   server name, or the host name without one
 * $u   user name, after the NT domain separator when one is set
 * $v   volume name, or the basename of path without one
 * $$   a dollar sign
 * @endcode
 *
 * A volume path expands with a NULL path and volname, and a volume name
 * with the path. Only $c checks for an AFP session, and outside one it
 * expands to nothing. The $f and $g variables stay as typed without a user
 * entry, and $u stays as typed without a login. A variable that lacks its
 * value, such as $b without a path, expands to nothing. An unknown variable
 * stays as typed.
 *
 * The $f variable cuts the gecos field of pwd at its first comma, in place.
 * The result stops at destlen bytes.
 *
 * @param[in]     obj      AFP object with the session, the user, and the
 *                         options
 * @param[out]    dest     buffer of destlen + 1 bytes, or NULL to allocate one
 * @param[in]     destlen  length limit of the result
 * @param[in]     src      value with variables
 * @param[in]     pwd      user entry, or NULL
 * @param[in]     path     volume path, or NULL
 * @param[in]     volname  volume name, or NULL
 * @returns dest or the new buffer, which the caller frees, or NULL for a NULL
 *          src or a failed calloc
 */
static char *volxlate(const AFPObj *obj,
                      char *dest,
                      size_t destlen,
                      const char *src,
                      const struct passwd *pwd,
                      const char *path,
                      const char *volname)
{
    char *p, *r;
    const char *q;
    int len;
    char *ret;
    int xlatevolname = 0;

    if (path && !volname)
        /* cf above */
    {
        xlatevolname = 1;
    }

    if (!src) {
        return NULL;
    }

    if (!dest) {
        dest = calloc(destlen + 1, 1);
    }

    ret = dest;

    if (!ret) {
        return NULL;
    }

    strlcpy(dest, src, destlen + 1);

    if ((p = strchr(src, '$')) == NULL) { /* nothing to do */
        return ret;
    }

    /* first part of the path. just forward to the next variable. */
    len = MIN((size_t)(p - src), destlen);

    if (len > 0) {
        destlen -= len;
        dest += len;
    }

    while (p && destlen > 0) {
        /* now figure out what the variable is */
        q = NULL;

        if (IS_VAR(p, "$b")) {
            if (path) {
                if ((q = strrchr(path, '/')) == NULL) {
                    q = path;
                } else if (*(q + 1) != '\0') {
                    q++;
                }
            }
        } else if (IS_VAR(p, "$c")) {
            if (IS_AFP_SESSION(obj)) {
#ifndef NO_DDP

                if (obj->proto == AFPPROTO_ASP) {
                    ASP asp = obj->handle;
                    len = snprintf(dest, destlen, "%u.%u", ntohs(asp->asp_sat.sat_addr.s_net),
                                   asp->asp_sat.sat_addr.s_node);

                    if (len < 0 || (size_t)len >= destlen) {
                        break;
                    }

                    dest += len;
                    destlen -= len;
                }

#endif

                if (obj->proto == AFPPROTO_DSI) {
                    DSI *dsi = obj->dsi;
                    len = snprintf(dest, destlen, "%s:%u",
                                   getip_string((struct sockaddr *)&dsi->client),
                                   getip_port((struct sockaddr *)&dsi->client));

                    if (len < 0 || (size_t)len >= destlen) {
                        break;
                    }

                    dest += len;
                    destlen -= len;
                }
            }
        } else if (IS_VAR(p, "$d")) {
            q = path;
        } else if (pwd && IS_VAR(p, "$f")) {
            if ((r = strchr(pwd->pw_gecos, ','))) {
                *r = '\0';
            }

            q = pwd->pw_gecos;
        } else if (pwd && IS_VAR(p, "$g")) {
            struct group *grp = getgrgid(pwd->pw_gid);

            if (grp) {
                q = grp->gr_name;
            }
        } else if (IS_VAR(p, "$h")) {
            q = obj->options.hostname;
        } else if (IS_VAR(p, "$i")) {
#ifndef NO_DDP

            if (obj->proto == AFPPROTO_ASP) {
                ASP asp = obj->handle;
                len = snprintf(dest, destlen, "%u", ntohs(asp->asp_sat.sat_addr.s_net));

                if (len < 0 || (size_t)len >= destlen) {
                    break;
                }

                dest += len;
                destlen -= len;
            }

#endif

            if (obj->proto == AFPPROTO_DSI) {
                DSI *dsi = obj->dsi;
                q = getip_string((struct sockaddr *)&dsi->client);
            }
        } else if (IS_VAR(p, "$s")) {
            if (obj->options.servername) {
                q = obj->options.servername;
            } else {
                q = obj->options.hostname;
            }
        } else if (obj->username[0] && IS_VAR(p, "$u")) {
            char *sep = NULL;

            if (obj->options.ntseparator
                    && (sep = strchr(obj->username, obj->options.ntseparator[0])) != NULL) {
                q = sep + 1;
            } else {
                q = obj->username;
            }
        } else if (IS_VAR(p, "$v")) {
            if (volname) {
                q = volname;
            } else if (path) {
                if ((q = strrchr(path, '/')) == NULL) {
                    q = path;
                } else if (*(q + 1) != '\0') {
                    q++;
                }
            }
        } else if (IS_VAR(p, "$$")) {
            q = "$";
        } else {
            q = p;
        }

        /* copy the stuff over. if we don't understand something that we
         * should, just skip it over. */
        if (q) {
            len = MIN(p == q ? 2 : strlen(q), destlen);
            strncpy(dest, q, len);
            dest += len;
            destlen -= len;
        }

        /* stuff up to next $ */
        src = p + 2;
        p = strchr(src, '$');
        len = p ? MIN((size_t)(p - src), destlen) : destlen;

        if (len > 0) {
            strncpy(dest, src, len);
            dest += len;
            destlen -= len;
        }
    }

    return ret;
}

/*!
 * @brief Whether a backslash escapes the next character in a hook
 *
 * @param[in] p      position in the configured command
 * @param[in] quote  enclosing quote, or NUL outside quotes
 * @returns true for an escape pair consumed together by both hook passes
 */
static bool shellcmd_escape_pair(const char *p, char quote)
{
    return *p == '\\' && p[1] && quote != '\''
           && (!quote || strchr("$`\"\\", p[1]) != NULL);
}

/*!
 * @brief Expand hook variables as literal shell words
 *
 * Unlike path/name expansion, hook expansion must preserve the boundary
 * between configuration syntax and account/session data. Close any enclosing
 * quote, insert a shell_quote() word, and reopen the quote. Never truncate a
 * quoted command: that could remove the quoting that makes it safe.
 *
 * This handles simple command lists and pipelines, not a shell grammar.
 * With variables present, reject constructs whose quoting needs a shell
 * parser (subshells, substitutions, here-documents, comments and extensions).
 * Put those constructs in a separate script and pass the variables to it.
 *
 * @param[in] obj      session and server options
 * @param[in] src      configured shell command
 * @param[in] pwd      session user's account entry, or NULL
 * @param[in] path     volume path
 * @param[in] volname  volume name
 * @returns allocated command, or NULL on unsupported syntax/allocation failure
 */
static char *shellcmd_xlate(const AFPObj *obj, const char *src,
                            const struct passwd *pwd, const char *path,
                            const char *volname)
{
    bool variables = false;
    char quote = '\0';
    bstring command;
    char *result = NULL;

    for (const char *p = src; *p; p++) {
        if (shellcmd_escape_pair(p, quote)) {
            p++;
            continue;
        }

        if (*p == '$' && p[1] && strchr("bcdfghisuv$", p[1])) {
            if (p[1] != '$') {
                variables = true;
            }

            p++;
            continue;
        }

        if (*p == '\'' || *p == '"') {
            if (!quote) {
                quote = *p;
            } else if (quote == *p) {
                quote = '\0';
            }
        }
    }

    /* Deliberately conservative, even inside quotes. Removing a shell line
     * continuation could otherwise assemble a forbidden token across lines. */
    if (variables && (strpbrk(src, "`(){}#") || strstr(src, "<<")
                      || strstr(src, "$[")
                      || strstr(src, "$'") || strstr(src, "$\"")
                      || strstr(src, "\\\n"))) {
        goto invalid;
    }

    if ((command = bfromcstr("")) == NULL) {
        return NULL;
    }

    quote = '\0';

    /* Shell-only hooks use this pass too: raw volxlate() would expand escaped
     * dollars. Preserve their shell syntax and historical $$ translation. */
    for (const char *p = src; *p; p++) {
        if (shellcmd_escape_pair(p, quote)) {
            if (bconchar(command, *p) != BSTR_OK
                    || bconchar(command, p[1]) != BSTR_OK) {
                goto cleanup;
            }

            p++;
            continue;
        }

        if (variables && *p == '\\' && quote != '\'' && !p[1]) {
            goto cleanup;
        }

        if (*p == '$' && p[1] && strchr("bcdfghisuv$", p[1])) {
            if (p[1] == '$') {
                /* A literal dollar must not introduce syntax next to a word
                 * inserted below (notably the shell's $'...' extension). */
                if ((variables && quote != '\'' && bconchar(command, '\\') != BSTR_OK)
                        || bconchar(command, '$') != BSTR_OK) {
                    goto cleanup;
                }

                p++;
                continue;
            }

            char token[3] = {'$', p[1], '\0'};
            char *value = volxlate(obj, NULL, MAXPATHLEN, token, pwd, path,
                                   volname);
            char *word = NULL;

            if (value && strlen(value) < MAXPATHLEN) {
                word = shell_quote(value);
            }

            free(value);

            if (!word) {
                goto cleanup;
            }

            int status = BSTR_OK;

            if (quote) {
                status = bconchar(command, quote);
            }

            if (status == BSTR_OK) {
                status = bcatcstr(command, word);
            }

            free(word);

            if (status != BSTR_OK
                    || (quote && bconchar(command, quote) != BSTR_OK)) {
                goto cleanup;
            }

            p++;
            continue;
        }

        if (*p == '\'' || *p == '"') {
            if (!quote) {
                quote = *p;
            } else if (quote == *p) {
                quote = '\0';
            }
        }

        if (bconchar(command, *p) != BSTR_OK) {
            goto cleanup;
        }
    }

    const char *data = bdata(command);

    if ((!variables || !quote) && data != NULL) {
        result = strdup(data);
    }

cleanup:
    bdestroy(command);

    if (result) {
        return result;
    }

invalid:
    LOG(log_error, logtype_afpd,
        "Cannot expand shell hook: unsupported syntax, overlong variable, "
        "or allocation failure; use a script with variable arguments");
    return NULL;
}

/*!
 * @brief Test seam for shell-hook expansion, outside the installed public API
 *
 * @param[in] obj      session and server options
 * @param[in] src      configured shell command
 * @param[in] pwd      session user's account entry, or NULL
 * @param[in] path     volume path
 * @param[in] volname  volume name
 * @returns allocated command, or NULL if expansion fails
 */
char *conf_testutil_expand_hook(const AFPObj *obj, const char *src,
                                const struct passwd *pwd, const char *path,
                                const char *volname)
{
    return shellcmd_xlate(obj, src, pwd, path, volname);
}

/*!
 * @brief check user access list for volume
 *
 * This function wants a string consisting of names seperated by comma
 * or space. Names may be quoted within a pair of quotes. Groups are
 * denoted by a leading @ symbol.
 *
 * Example:
 * @code
 * user1 user2, user3, @group1, @group2, @group3, "user name1", "@group name1"
 * @endcode
 *
 * @param[in] obj   AFPObj containing user and group info
 * @param[in] args  access list string; NULL allows everybody to have access
 * @param[in] name  user name to check
 *
 * @returns -1: no list
 * @returns 0: list exists, but name isn't in it
 * @returns 1: in list
 */
static int accessvol(const AFPObj *obj, const char *args, const char *name)
{
    EC_INIT;
    char *names = NULL, *p;
    struct group *gr;

    if (!args) {
        EC_EXIT_STATUS(-1);
    }

    EC_NULL_LOG(names = strdup(args));

    /* nothing, return okay */
    if ((p = strtok_quote(names, ", ")) == NULL) {
        EC_EXIT_STATUS(-1);
    }

    while (p) {
        if (*p == '@') {
            /* it's a group */
            if ((gr = getgrnam(p + 1)) && gmem(gr->gr_gid, obj->ngroups, obj->groups)) {
                EC_EXIT_STATUS(1);
            }
        } else if (strcasecmp(p, name) == 0) {
            /* it's a user name */
            EC_EXIT_STATUS(1);
        }

        p = strtok_quote(NULL, ", ");
    }

EC_CLEANUP:

    if (names) {
        free(names);
    }

    EC_EXIT;
}

/*!
 * @brief check host access list for volume
 *
 * This function wants a string consisting of ip addresses or
 * networks in CIDR notation seperated by comma or space.
 *
 * @param[in] obj     AFPObj containing client info
 * @param[in] volname volume name (not used)
 * @param[in] args    access list string; NULL allows all hosts to have access
 *
 * @returns -1: no list
 * @returns 0: list exists, but host isn't in it
 * @returns 1: host is in list
 */
static int hostaccessvol(const AFPObj *obj, const char *volname _U_,
                         const char *args)
{
    int mask_int;
    char buf[MAXPATHLEN + 1], *p, *b;
    struct sockaddr_storage client;
    const DSI *dsi = obj->dsi;

    if (!args || !dsi) {
        return -1;
    }

    strlcpy(buf, args, sizeof(buf));

    /* nothing, return okay */
    if ((p = strtok_r(buf, ", ", &b)) == NULL) {
        return -1;
    }

    while (p) {
        int ret;
        char *ipaddr, *mask_char;
        struct addrinfo hints, *ai;
        ipaddr = strtok(p, "/");
        mask_char = strtok(NULL, "/");
        /* Get address from string with getaddrinfo */
        memset(&hints, 0, sizeof(hints));
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;

        if ((ret = getaddrinfo(ipaddr, NULL, &hints, &ai)) != 0) {
            LOG(log_error, logtype_afpd, "hostaccessvol: getaddrinfo: %s\n",
                gai_strerror(ret));
            continue;
        }

        /* netmask */
        if (mask_char != NULL) {
            /* apply_ip_mask does range checking on it */
            mask_int = atoi(mask_char);
        } else {
            if (ai->ai_family == AF_INET) {
                /* IPv4 */
                mask_int = 32;
            } else {
                /* IPv6 */
                mask_int = 128;
            }
        }

        /* Apply mask to addresses */
        client = dsi->client;
        apply_ip_mask((struct sockaddr *)&client, mask_int);
        apply_ip_mask(ai->ai_addr, mask_int);

        if (compare_ip((struct sockaddr *)&client, ai->ai_addr) == 0) {
            freeaddrinfo(ai);
            return 1;
        }

        /* next address */
        freeaddrinfo(ai);
        p = strtok_r(NULL, ", ", &b);
    }

    return 0;
}

/*!
 * @brief Cap dsireadbuf so that dsireadbuf times quantum stays within limit
 *
 * The limit overrides the dsireadbuf floor of 6. The cap stays at 1 or more,
 * so a quantum above the limit still gets 1. The call never
 * shrinks the quantum, so read-ahead sizing leaves the frame size that the
 * server accepts as it is. A quantum of 0 means no limit, and the config
 * path never passes one.
 *
 * @param[in] readbuf  number of quanta to read ahead
 * @param[in] quantum  server quantum in bytes
 * @param[in] limit    byte limit of the read-ahead buffer
 * @returns readbuf, or the cap when readbuf exceeds it
 */
int netatalk_readbuf_clamp(int readbuf, uint32_t quantum, uint64_t limit)
{
    uint64_t maxbuf;

    if (quantum == 0) {
        return readbuf;
    }

    maxbuf = limit / quantum;

    if (maxbuf < 1) {
        maxbuf = 1;
    }

    if ((uint64_t)readbuf > maxbuf) {
        readbuf = (int)maxbuf;
    }

    return readbuf;
}

/*!
 * @brief Get option string from config, use default value if not set
 *
 * @param[in] conf    config handle
 * @param[in] vol     volume name (must be section name i.e. wo vars expanded)
 * @param[in] opt     option
 * @param[in] defsec  if "option" is not found in "vol", try to find it in section "defsec"
 * @param[in] defval  if neither "vol" nor "defsec" contain "opt" return "defval"
 *
 * @returns       const option string from "vol" or "defsec", or "defval" if not found
 */
static const char *getoption_str(INIPARSER_DICTIONARY *conf, const char *vol,
                                 const char *opt, const char *defsec, const char *defval)
{
    const char *result;
    char option[MAXOPTLEN];
    snprintf(option, sizeof(option), "%s:%s", vol, opt);

    if ((!(result = iniparser_getstring(conf, option, NULL))) && (defsec != NULL)) {
        snprintf(option, sizeof(option), "%s:%s", defsec, opt);
        result = iniparser_getstring(conf, option, NULL);
    }

    if (result == NULL) {
        result = defval;
    }

    return result;
}

/*!
 * @brief Get option string from config, use default value if not set
 *
 * Returns a dynamically allocated string which caller must free
 *
 * @param[in] conf    config handle
 * @param[in] vol     volume name (must be section name i.e. wo vars expanded)
 * @param[in] opt     option
 * @param[in] defsec  if "option" is not found in "vol", try to find it in section "defsec"
 * @param[in] defval  if neither "vol" nor "defsec" contain "opt" return "defval"
 *
 * @returns       dynamically allocated option string from "vol" or "defsec", or "defval" if not found
 */
static char *getoption_strdup(INIPARSER_DICTIONARY *conf, const char *vol,
                              const char *opt, const char *defsec, const char *defval)
{
    char *result;
    char option[MAXOPTLEN];
    const char *tmp;
    snprintf(option, sizeof(option), "%s:%s", vol, opt);
    tmp = iniparser_getstring(conf, option, NULL);
    result = tmp ? strdup(tmp) : NULL;

    if (!result && defsec != NULL) {
        snprintf(option, sizeof(option), "%s:%s", defsec, opt);
        tmp = iniparser_getstring(conf, option, NULL);
        result = tmp ? strdup(tmp) : NULL;
    }

    if (result == NULL && defval != NULL) {
        result = strdup(defval);
    }

    return result;
}

/*!
 * @brief Get a string option with a deprecated alias
 *
 * The canonical option wins when it has a non-empty value.  A non-empty
 * alias is still reported even when the canonical option is also present,
 * so stale deprecated settings are not silently hidden.
 *
 * @param[in] conf       config handle
 * @param[in] vol        section name
 * @param[in] opt        canonical option
 * @param[in] alias      deprecated option name
 * @param[in] defsec     fallback section for both options
 * @param[in] defval     default value when neither option is set
 * @param[in] alias_warn warning to emit when the alias is set
 * @param[out] alias_used set when the returned value is from the alias;
 *                        may be NULL
 *
 * @returns dynamically allocated option string, or NULL on allocation failure
 */
static char *getoption_strdup_alias(INIPARSER_DICTIONARY *conf, const char *vol,
                                    const char *opt, const char *alias,
                                    const char *defsec, const char *defval,
                                    const char *alias_warn, bool *alias_used)
{
    const char *canonical = getoption_str(conf, vol, opt, defsec, NULL);
    const char *deprecated = getoption_str(conf, vol, alias, defsec, NULL);

    if (alias_used) {
        *alias_used = false;
    }

    if (deprecated && *deprecated) {
        LOG(log_warning, logtype_afpd, "%s", alias_warn);
    }

    if (canonical && *canonical) {
        return strdup(canonical);
    }

    if (deprecated && *deprecated) {
        if (alias_used) {
            *alias_used = true;
        }

        return strdup(deprecated);
    }

    return defval ? strdup(defval) : NULL;
}

/*!
 * @brief Parse one boolean config value strictly
 *
 * Accepted spellings (case-insensitive, whole-word):
 *   true:  yes, y, true, t, on, enabled, 1
 *   false: no, n, false, f, off, disabled, 0
 *
 * @param[in] opt  option name, for the warning
 * @param[in] val  raw config value (may be NULL or empty = unset)
 *
 * @returns 1 (true), 0 (false), or -1 (unset, or invalid with a warning)
 */
static int conf_parse_bool(const char *opt, const char *val)
{
    if (val == NULL || *val == '\0') {
        return -1;
    }

    if (strcasecmp(val, "yes") == 0 || strcasecmp(val, "y") == 0
            || strcasecmp(val, "true") == 0 || strcasecmp(val, "t") == 0
            || strcasecmp(val, "on") == 0 || strcasecmp(val, "enabled") == 0
            || strcmp(val, "1") == 0) {
        return 1;
    }

    if (strcasecmp(val, "no") == 0 || strcasecmp(val, "n") == 0
            || strcasecmp(val, "false") == 0 || strcasecmp(val, "f") == 0
            || strcasecmp(val, "off") == 0 || strcasecmp(val, "disabled") == 0
            || strcmp(val, "0") == 0) {
        return 0;
    }

    LOG(log_warning, logtype_afpd,
        "Config: %s value '%s' is not a valid boolean (yes/no, y/n, "
        "true/false, t/f, on/off, enabled/disabled, 1/0); ignoring it",
        opt, val);
    return -1;
}

/*!
 * @brief Whether a [Global] key is present with a non-empty value
 *
 * The explicitness probe for the multi protocol defaults: "the operator said
 * something" is recorded separately from the parsed value so it stays
 * correct when compiled defaults change.  Empty values ("key = ") count
 * as unset, matching every parse in this file.  Note the deliberate
 * asymmetry with booleans: a boolean only counts as explicit when it
 * parses (conf_parse_bool() != -1, invalid = warned + unset), while int
 * options count on presence because safe_atoi() already resolved an
 * invalid value to the default with its own warning.
 *
 * @param[in] conf  config handle
 * @param[in] opt   option name
 *
 * @returns 1 when the key is set non-empty in [Global], else 0
 */
static int conf_key_present(INIPARSER_DICTIONARY *conf, const char *opt)
{
    const char *raw = INIPARSER_GETSTR(conf, INISEC_GLOBAL, opt, NULL);
    return raw && *raw;
}

/*!
 * @brief Whether a [Global] int key holds a value within bounds
 *
 * Explicitness probe for bounded int options: a value that does not parse
 * or falls outside [min, max] was replaced by the default, so it is not
 * an operator instruction and must not suppress a coherency default.
 *
 * @param[in] conf  config handle
 * @param[in] opt   option name
 * @param[in] min   lowest accepted value
 * @param[in] max   highest accepted value
 *
 * @returns 1 when the key is set to a value in [min, max], else 0
 */
static int conf_int_key_usable(INIPARSER_DICTIONARY *conf, const char *opt,
                               int min, int max)
{
    const char *raw = INIPARSER_GETSTR(conf, INISEC_GLOBAL, opt, NULL);
    char *endptr;
    long val;

    if (raw == NULL || *raw == '\0') {
        return 0;
    }

    errno = 0;
    val = strtol(raw, &endptr, 10);
    return errno == 0 && *endptr == '\0' && val >= min && val <= max;
}

/*!
 * @brief Get boolean option from config, use default value if not set
 *
 * @param[in] conf    config handle
 * @param[in] vol     volume name (must be section name i.e. wo vars expanded)
 * @param[in] opt     option
 * @param[in] defsec  if "option" is not found in "vol", try to find it in section "defsec"
 * @param[in] defval  if neither "vol" nor "defsec" contain "opt" return "defval"
 *
 * @returns       const option string from "vol" or "defsec", or "defval" if not found
 */
static int getoption_bool(INIPARSER_DICTIONARY *conf, const char *vol,
                          const char *opt, const char *defsec, int defval)
{
    int result;
    char option[MAXOPTLEN];
    snprintf(option, sizeof(option), "%s:%s", vol, opt);
    result = conf_parse_bool(opt, iniparser_getstring(conf, option, NULL));

    if (result == -1 && defsec != NULL) {
        snprintf(option, sizeof(option), "%s:%s", defsec, opt);
        result = conf_parse_bool(opt, iniparser_getstring(conf, option, NULL));
    }

    if (result == -1) {
        result = defval;
    }

    return result;
}

/*!
 * @brief Safe string to integer conversion with bounds checking
 *
 * @param str         String to convert
 * @param param_name  Parameter name for error messages
 * @param min_val     Minimum allowed value
 * @param max_val     Maximum allowed value
 * @param default_val Default value to return on error
 *
 * @returns Converted integer value or default_val on error
 */
int safe_atoi(const char *str, const char *param_name,
              int min_val, int max_val, int default_val)
{
    char *endptr;
    long val;

    if (!str || *str == '\0') {
        return default_val;
    }

    errno = 0;
    val = strtol(str, &endptr, 10);

    if (errno == ERANGE) {
        LOG(log_warning, logtype_afpd,
            "Config: %s value '%s' out of range, using default %d",
            param_name, str, default_val);
        return default_val;
    }

    if (*endptr != '\0') {
        LOG(log_warning, logtype_afpd,
            "Config: %s value '%s' contains non-numeric characters, using default %d",
            param_name, str, default_val);
        return default_val;
    }

    if (val < min_val || val > max_val) {
        LOG(log_warning, logtype_afpd,
            "Config: %s value %ld out of range [%d, %d], using default %d",
            param_name, val, min_val, max_val, default_val);
        return default_val;
    }

    return (int)val;
}

/*!
 * @brief Get integer option from config, use default value if not set
 *
 * Uses safe_atoi() for bounds-checked string-to-integer conversion with
 * overflow detection and non-numeric character rejection.
 *
 * @param[in] conf    config handle
 * @param[in] vol     volume name (must be section name i.e. wo vars expanded)
 * @param[in] opt     option
 * @param[in] defsec  if "option" is not found in "vol", try to find it in section "defsec"
 * @param[in] defval  if neither "vol" nor "defsec" contain "opt" return "defval"
 *
 * @returns       int option from "vol" or "defsec", or "defval" if not found
 */
static int getoption_int(INIPARSER_DICTIONARY *conf, const char *vol,
                         const char *opt, const char *defsec, int defval)
{
    const char *strval;
    char option[MAXOPTLEN];
    snprintf(option, sizeof(option), "%s:%s", vol, opt);
    strval = iniparser_getstring(conf, option, NULL);

    if (!strval && defsec) {
        snprintf(option, sizeof(option), "%s:%s", defsec, opt);
        strval = iniparser_getstring(conf, option, NULL);
    }

    if (!strval) {
        return defval;
    }

    return safe_atoi(strval, opt, INT_MIN, INT_MAX, defval);
}

/*!
 * @brief Get uint32 option from config, use default value if unset or invalid
 *
 * @param[in] conf    config handle
 * @param[in] vol     volume name (must be section name i.e. wo vars expanded)
 * @param[in] opt     option
 * @param[in] defsec  if "option" is not found in "vol", try to find it in section "defsec"
 * @param[in] minval  minimum accepted value
 * @param[in] maxval  maximum accepted value
 * @param[in] defval  if unset or out of range return "defval"
 *
 * @returns       uint32 option from "vol" or "defsec", or "defval"
 */
static uint32_t getoption_uint32_strict(INIPARSER_DICTIONARY *conf,
                                        const char *vol, const char *opt,
                                        const char *defsec, uint32_t minval,
                                        uint32_t maxval, uint32_t defval)
{
    const char *val = getoption_str(conf, vol, opt, defsec, NULL);
    const char *p;
    char *endptr;
    uintmax_t result;

    if (val == NULL) {
        return defval;
    }

    p = val;

    while (isspace((unsigned char) * p)) {
        p++;
    }

    if (*p == '\0' || *p == '-') {
        LOG(log_warning, logtype_afpd,
            "Config: %s value '%s' is invalid, using default %lu",
            opt, val, (unsigned long)defval);
        return defval;
    }

    errno = 0;
    result = strtoumax(p, &endptr, 0);

    while (isspace((unsigned char) * endptr)) {
        endptr++;
    }

    if (errno == ERANGE || result > UINT32_MAX || result < minval
            || result > maxval) {
        LOG(log_warning, logtype_afpd,
            "Config: %s value '%s' out of valid range [%lu, %lu], using default %lu",
            opt, val, (unsigned long)minval, (unsigned long)maxval,
            (unsigned long)defval);
        return defval;
    }

    if (*endptr != '\0') {
        LOG(log_warning, logtype_afpd,
            "Config: %s value '%s' is invalid, using default %lu",
            opt, val, (unsigned long)defval);
        return defval;
    }

    return (uint32_t)result;
}

/*!
 * @brief Get boolean option from volume, default section or global -
 * use default value if not set
 *
 * Order of precedence: volume -> default section -> global -> default value
 *
 * "vdg" means volume, default section or global
 *
 * @param[in] conf    config handle
 * @param[in] vol     volume name (must be section name i.e. wo vars expanded)
 * @param[in] opt     option
 * @param[in] defsec  if "option" is not found in "vol", try to find it in section "defsec"
 * @param[in] defval  if neither "vol", "defsec" nor global contain "opt" return "defval"
 *
 * @returns       1 or 0 from "vol", "defsec" or global, or "defval" if not found
 */
static int vdgoption_bool(INIPARSER_DICTIONARY *conf, const char *vol,
                          const char *opt, const char *defsec, int defval)
{
    int result;
    char option[MAXOPTLEN];
    snprintf(option, sizeof(option), "%s:%s", vol, opt);
    result = conf_parse_bool(opt, iniparser_getstring(conf, option, NULL));

    if (result == -1 && defsec != NULL) {
        snprintf(option, sizeof(option), "%s:%s", defsec, opt);
        result = conf_parse_bool(opt, iniparser_getstring(conf, option, NULL));
    }

    if (result == -1) {
        snprintf(option, sizeof(option), "%s:%s", INISEC_GLOBAL, opt);
        result = conf_parse_bool(opt, iniparser_getstring(conf, option, NULL));
    }

    if (result == -1) {
        result = defval;
    }

    return result;
}

/*!
 * @brief Get string option from volume, default section or global -
 * use default value if not set
 *
 * Order of precedence: volume -> default section -> global -> default value
 *
 * "vdg" means volume, default section or global
 *
 * @param[in] conf    config handle
 * @param[in] vol     volume name (must be section name i.e. wo vars expanded)
 * @param[in] opt     option
 * @param[in] defsec  if "option" is not found in "vol", try to find it in section "defsec"
 * @param[in] defval  if neither "vol", "defsec" nor global contain "opt" return "defval"
 *
 * @returns       const option string from "vol", "defsec" or global, or "defval" if not found
 */
static const char *vdgoption_str(INIPARSER_DICTIONARY *conf, const char *vol,
                                 const char *opt, const char *defsec,
                                 const char *defval)
{
    const char *result;
    char option[MAXOPTLEN];
    snprintf(option, sizeof(option), "%s:%s", vol, opt);
    result = iniparser_getstring(conf, option, NULL);

    if ((result == NULL) && (defsec != NULL)) {
        snprintf(option, sizeof(option), "%s:%s", defsec, opt);
        result = iniparser_getstring(conf, option, NULL);
    }

    if (result == NULL) {
        snprintf(option, sizeof(option), "%s:%s", INISEC_GLOBAL, opt);
        result = iniparser_getstring(conf, option, defval);
    }

    return result;
}

/*!
 * @brief Apply the multi protocol coherency defaults to the process options
 *
 * Defaults the settings safe concurrent access by other processes
 * (Samba, NFS, local tools) requires: strict locking on, dircache
 * validation on every access, rfork caching off, (Solaris) F_SHARE
 * reservations on.  Defaults only: an explicit afp.conf setting wins,
 * with a warning when it weakens coherency.  Idempotent across config
 * reloads.
 *
 * @param[in] obj      handle (options are process-global)
 * @param[in] volname  volume name, for the log messages
 */
static void apply_multiprotocol_defaults(AFPObj *obj, const char *volname)
{
    struct afp_options *options = &obj->options;

    if (options->strict_locking_explicit) {
        if (!(options->flags & OPTION_STRICT_LOCKING)) {
            LOG(log_warning, logtype_afpd,
                "creatvol(\"%s\"): multi protocol = yes, however 'strict "
                "locking' is explicitly disabled. AFP reads and writes will "
                "not respect other processes' byte-range locks", volname);
        }
    } else if (!(options->flags & OPTION_STRICT_LOCKING)) {
        LOG(log_note, logtype_afpd,
            "creatvol(\"%s\"): multi protocol = yes: defaulting 'strict "
            "locking' to yes (POSIX read+write data locks, visible to other "
            "lockers such as Samba)", volname);
        options->flags |= OPTION_STRICT_LOCKING;
    }

    if (options->dircache_validation_freq_explicit) {
        /* Bounded at parse, and only a usable value counts as explicit,
         * so any value above 1 here genuinely weakens coherency. */
        if (options->dircache_validation_freq > 1) {
            LOG(log_warning, logtype_afpd,
                "creatvol(\"%s\"): multi protocol = yes, however 'dircache "
                "validation freq' is explicitly %d. Netatalk may serve stale "
                "answers for files other processes change", volname,
                options->dircache_validation_freq);
        }
    } else if (options->dircache_validation_freq != 1) {
        LOG(log_note, logtype_afpd,
            "creatvol(\"%s\"): multi protocol = yes: defaulting 'dircache "
            "validation freq' to 1 (revalidate on every access; other "
            "processes mutate the volume)", volname);
        options->dircache_validation_freq = 1;
    }

    /* The rfork budget is process-global; per-volume exclusion happens at
     * the Tier-2 cache gate in fork.c, so other volumes keep the cache.
     * Here we only log the outcome for this volume. */
    if (options->dircache_rfork_budget > 0) {
        if (options->dircache_rfork_budget_explicit) {
            LOG(log_warning, logtype_afpd,
                "creatvol(\"%s\"): multi protocol = yes, however rfork "
                "caching is explicitly enabled. The rfork cache cannot detect "
                "resource fork changes made by other processes", volname);
        } else {
            LOG(log_note, logtype_afpd,
                "creatvol(\"%s\"): multi protocol = yes: volume excluded from "
                "the rfork cache by default (cached resource forks cannot "
                "track external changes)", volname);
        }
    }

#ifdef HAVE_FSHARE_T

    if (!(options->flags & OPTION_SHARE_RESERV)) {
        /* Default is on, so a clear bit is always an explicit 'no'. */
        LOG(log_warning, logtype_afpd,
            "creatvol(\"%s\"): multi protocol = yes, however 'solaris share "
            "reservations' is explicitly disabled. F_SHARE is the only "
            "deny-mode layer other processes see", volname);
    }

#endif
}

/*!
 * @brief Log the storage-format implications of the coherency posture
 *
 * States which metadata format the volume uses, since only 'ea = samba'
 * is readable by Samba, and points an ea = samba volume that has not
 * declared multi protocol at the switch.  The format is never changed
 * implicitly: the other accessor may be NFS or a local process, and
 * existing metadata is not converted in place.
 *
 * @param[in] volume      the volume
 * @param[in] ea_setting  explicit non-samba ea value ("sys", "ad",
 *                        "none"), NULL when unset (auto-detect)
 */
static void log_ea_format_advice(const struct vol *volume,
                                 const char *ea_setting)
{
    if (volume->v_flags & AFPVOL_MULTIPROTO) {
        if (volume->v_flags & AFPVOL_EA_SAMBA) {
            return;
        }

        LOG(log_note, logtype_afpd,
            "creatvol(\"%s\"): multi protocol = yes with 'ea' %s%s: metadata "
            "stays in Netatalk's native format. Samba reads it only with "
            "'ea = samba'; changing the format on a populated volume requires "
            "migrating the existing metadata (see afp.conf(5))",
            volume->v_localname, ea_setting ? "explicitly " : "unset",
            ea_setting ? ea_setting : "");
    } else if (volume->v_flags & AFPVOL_EA_SAMBA) {
        LOG(log_note, logtype_afpd,
            "creatvol(\"%s\"): ea = samba selects only the storage format; "
            "if other processes modify this volume, set 'multi protocol = "
            "yes' to apply the coherency defaults (strict locking, "
            "per-access cache validation, rfork cache exclusion)",
            volume->v_localname);
    }
}

/*!
 * @brief Log a private volume's own option that the volume does not take
 *
 * @param[in] obj      handle
 * @param[in] section  the volume's section
 * @param[in] name     the volume's name
 * @param[in] option   the option
 * @param[in] value    the value a private volume uses
 */
static void private_option_warning(const AFPObj *obj, const char *section,
                                   const char *name, const char *option,
                                   const char *value)
{
    const char *own = getoption_str(obj->iniconfig, section, option, NULL,
                                    NULL);

    if (own != NULL && strcasecmp(own, value) != 0) {
        LOG(log_warning, logtype_afpd,
            "creatvol: volume \"%s\": '%s = %s' doesn't apply to a private "
            "volume, which uses %s", name, option, own, value);
    }
}

/*!
 * @brief Whether a setting names the session's user, group or client
 *
 * No master can resolve them.
 *
 * @param[in] s  the setting as afp.conf has it, or NULL
 * @returns true for a $u, $g, $f, $c or $i in it
 */
static bool names_session(const char *s)
{
    return s != NULL && (strstr(s, "$u") != NULL || strstr(s, "$g") != NULL
                         || strstr(s, "$f") != NULL || strstr(s, "$c") != NULL
                         || strstr(s, "$i") != NULL);
}

static int vol_section(const char *sec);

/* the resolved 'vol dbpath' of every shared volume section during a load,
 * whoever may use the volume */
static char **shared_dbpaths;

/*!
 * @brief Whether a shared volume section names its user or client
 *
 * No master can list such a volume to make its state.
 *
 * @param[in] obj      AFP object with the parsed afp.conf
 * @param[in] section  the volume's section
 * @param[in] preset   the section's preset, or NULL
 * @returns true for such a section
 */
static bool shared_names_session(const AFPObj *obj, const char *section,
                                 const char *preset)
{
    const char *global = getoption_str(obj->iniconfig, INISEC_GLOBAL,
                                       "vol dbpath", NULL, NULL);
    return names_session(section)
           || names_session(getoption_str(obj->iniconfig, section, "path",
                                          NULL, NULL))
           || names_session(getoption_str(obj->iniconfig, section,
                                          "volume name", NULL, NULL))
           || names_session(getoption_str(obj->iniconfig, section,
                                          "vol dbpath", preset, global));
}

/*!
 * @brief A volume's 'vol dbpath' with its variables expanded
 *
 * A section's value, or a [Global] one with a variable, is used as it is; the
 * others get the volume name appended.
 *
 * @param[in] obj      AFP object with the parsed afp.conf
 * @param[in] section  the volume's section
 * @param[in] name     the volume's name
 * @param[in] preset   the preset its section's value may come from, or NULL
 * @param[in] pwd      the user whose variables the path takes, or NULL
 * @returns the path, which the caller frees, or NULL
 */
static char *vol_dbpath(const AFPObj *obj, const char *section,
                        const char *name, const char *preset,
                        const struct passwd *pwd)
{
    char tmpname[AFPVOL_U8MNAMELEN + 1];
    const char *val = getoption_str(obj->iniconfig, section, "vol dbpath",
                                    preset, NULL);
    bstring dbpath = NULL;
    char *ret;
    strlcpy(tmpname, name, sizeof(tmpname));

    for (char *c = tmpname; *c != '\0'; c++) {
        if (*c == '/') {
            *c = ':';
        }
    }

    if (val == NULL) {
        val = getoption_str(obj->iniconfig, INISEC_GLOBAL, "vol dbpath", NULL,
                            NULL);

        if (val != NULL && strchr(val, '$') == NULL) {
            const size_t len = strlen(val);
            dbpath = bformat("%s%s%s", val,
                             len > 0 && val[len - 1] == '/' ? "" : "/", tmpname);
        }
    }

    if (dbpath == NULL) {
        dbpath = val == NULL ? bformat("%sCNID/%s", _PATH_STATEDIR, tmpname)
                 : bfromcstr(val);
    }

    if (dbpath == NULL) {
        return NULL;
    }

    ret = volxlate(obj, NULL, MAXPATHLEN + 1, cfrombstr(dbpath), pwd, NULL,
                   tmpname);
    bdestroy(dbpath);

    /* the log names each path as ls shows it */
    if (ret != NULL) {
        strip_trailing_slashes(ret);
    }

    return ret;
}

/*!
 * @brief A vol dbpath resolved, or its parent resolved while it does not exist
 *
 * @param[in] dbpath  the vol dbpath
 * @returns the path, which the caller frees, or NULL
 */
static char *dbpath_resolved(const char *dbpath)
{
    char above[MAXPATHLEN];
    struct stat st;

    if (lstat(dbpath, &st) == 0) {
        return realpath_safe(dbpath);
    }

    if (snprintf(above, sizeof(above), "%s", dbpath) >= (int)sizeof(above)) {
        return NULL;
    }

    return realpath_safe(dirname(above));
}

/*!
 * @brief Collect the resolved 'vol dbpath' of every shared volume section
 *
 * Every load collects the same paths, whatever volumes it can use: a shared
 * volume names no user.
 *
 * @param[in] obj  AFP object with the parsed afp.conf
 * @returns a NULL-ended array of strings the caller frees, or NULL
 */
static char **collect_shared_dbpaths(AFPObj *obj)
{
    const int secnum = iniparser_getnsec(obj->iniconfig);
    const char *default_preset = getoption_str(obj->iniconfig, INISEC_GLOBAL,
                                               "vol preset", NULL, NULL);
    char **paths = calloc((size_t)(secnum > 0 ? secnum : 0) + 1,
                          sizeof(char *));
    char path[MAXPATHLEN + 1];
    char name[AFPVOL_U8MNAMELEN + 1];
    char tmp[MAXPATHLEN + 1];
    char *dbpath;
    int n = 0;

    for (int i = 0; paths != NULL && i < secnum; i++) {
        const char *secname = iniparser_getsecname(obj->iniconfig, i);
        const char *preset = getoption_str(obj->iniconfig, secname,
                                           "vol preset", NULL, default_preset);
        const char *owner = getoption_str(obj->iniconfig, secname, "private",
                                          preset, NULL);
        const char *p = getoption_str(obj->iniconfig, secname, "path", NULL,
                                      NULL);

        /* a private volume's state lies in it, and no [Homes] one is shared */
        if (!vol_section(secname) || STRCMP(secname, ==, INISEC_HOMES)
                || p == NULL || (owner != NULL && *owner != '\0')
                || shared_names_session(obj, secname, preset)) {
            continue;
        }

        strlcpy(tmp, p, sizeof(tmp));

        if (volxlate(obj, path, sizeof(path) - 1, tmp, NULL, NULL, NULL)
                == NULL) {
            continue;
        }

        p = getoption_str(obj->iniconfig, secname, "volume name", NULL, NULL);
        strlcpy(tmp, p ? p : secname, AFPVOL_U8MNAMELEN);

        if (volxlate(obj, name, sizeof(name) - 1, tmp, NULL, path, NULL) != NULL
                && (dbpath = vol_dbpath(obj, secname, name, preset, NULL))
                != NULL) {
            if ((paths[n] = dbpath_resolved(dbpath)) != NULL) {
                n++;
            }

            free(dbpath);
        }
    }

    return paths;
}

/*!
 * @brief Free what collect_shared_dbpaths() returned
 */
static void free_shared_dbpaths(char **paths)
{
    for (char **p = paths; p != NULL && *p != NULL; p++) {
        free(*p);
    }

    free(paths);
}

/*!
 * @brief Create volume struct
 *
 * @param[in] obj      handle
 * @param[in] pwd      struct passwd of logged in user, may be NULL in master afpd
 * @param[in] section  volume name wo variables expanded (exactly as in iniconfig)
 * @param[in] name     volume name
 * @param[in] path_in  volume path
 * @param[in] preset   default preset, may be NULL
 * @param[in] every    true to skip no section for another's path, as a session
 *                     may build either of two that clash
 * @returns            vol on success, NULL on error
 */
static struct vol *creatvol(AFPObj *obj,
                            const struct passwd *pwd,
                            const char *section,
                            const char *name,
                            const char *path_in,
                            const char *preset,
                            bool every)
{
    EC_INIT;
    struct vol  *volume = NULL;
    int         suffixlen, vlen, tmpvlen, u8mvlen, macvlen;
    char        tmpname[AFPVOL_U8MNAMELEN + 1];
    char        path[MAXPATHLEN + 1];
    ucs2_t      u8mtmpname[(AFPVOL_U8MNAMELEN + 1) * 2];
    ucs2_t      mactmpname[(AFPVOL_MACNAMELEN + 1) * 2];
    char        suffix[6]; /* max is #FFFF */
    uint16_t    flags;
    const char  *val;
    const char  *ea_setting = NULL;
    bstring     dbpath = NULL;
    strlcpy(path, path_in, MAXPATHLEN);
    LOG(log_debug, logtype_afpd,
        "creatvol(volume: '%s', path: \"%s\", preset: '%s'): BEGIN",
        name, path, preset ? preset : "-");

    if (name == NULL || *name == '\0') {
        if ((name = strrchr(path, '/')) == NULL) {
            EC_FAIL;
        }

        /* if you wish to share /, you need to specify a name. */
        if (*++name == '\0') {
            EC_FAIL;
        }
    }

    const bool homes = STRCMP(section, ==, INISEC_HOMES);
    val = getoption_str(obj->iniconfig, section, "private", preset, NULL);

    if (homes && val != NULL && *val != '\0') {
        LOG(log_warning, logtype_afpd,
            "creatvol: [Homes] 'private' takes no name, passing it over");
        val = NULL;
    }

    /* under force user every session is one account: the homes are shared */
    const bool vol_private = homes ? val == NULL && !obj->options.force_user
                             : val != NULL && *val != '\0';
    uid_t private_uid = 0;

    if (!vol_private
            && (homes || shared_names_session(obj, section, preset))) {
        /* the master logs what its load sees; only a user's load sees a home */
        if (pwd == NULL || homes) {
            LOG(log_warning, logtype_afpd,
                "creatvol: volume \"%s\": %s, so no master makes its 'vol "
                "dbpath' state; skipped: %s", name,
                !homes ? "a shared volume names its user or client"
                : obj->options.force_user ? "'force user' shares the homes"
                : "an empty 'private' shares the homes",
                !homes ? "give each user a section with 'private' naming them, "
                "or serve their folders through [Homes]"
                : obj->options.force_user ? "remove 'force user' to serve homes"
                : "remove the empty 'private'");
        }

        EC_EXIT_STATUS(0);
    }

    if (vol_private) {
        /* every session acts as the forced account, which can't use another
         * account's owner-only state */
        if (obj->options.force_user) {
            LOG(log_error, logtype_afpd,
                "creatvol: volume \"%s\": a private volume can't be used "
                "with force user, skipping", name);
            EC_EXIT_STATUS(0);
        }

        /* a home is built with its owner's record */
        const struct passwd *owner = homes ? pwd : getpwnam(val);

        if (owner == NULL) {
            LOG(log_error, logtype_afpd,
                "creatvol: volume \"%s\": 'private' user \"%s\" is unknown, "
                "skipping", name, val);
            EC_EXIT_STATUS(0);
        }

        private_uid = owner->pw_uid;

        if (private_uid == 0) {
            LOG(log_error, logtype_afpd,
                "creatvol: volume \"%s\": root can't own a private volume, "
                "skipping", name);
            EC_EXIT_STATUS(0);
        }

        /* a load for no account, obj->uid 0, gets every private volume */
        if (obj->uid != 0 && obj->uid != private_uid) {
            LOG(log_info, logtype_afpd,
                "creatvol: volume \"%s\" is private to \"%s\", skipping",
                name, owner->pw_name);
            EC_EXIT_STATUS(0);
        }
    }

    if ((obj->options.flags & OPTION_SINGLEUSER)
            && (homes || !vol_private || private_uid != getuid())) {
        LOG(log_error, logtype_afpd,
            "creatvol: volume \"%s\": single-user mode serves only volumes "
            "with 'private' naming the user who started it, skipping", name);
        EC_EXIT_STATUS(0);
    }

    if ((obj->options.flags & OPTION_USER_STATE) && !vol_private) {
        if (pwd == NULL) {
            LOG(log_error, logtype_afpd,
                "creatvol: volume \"%s\": the configuration keeps its state in "
                "a user's directory, so only 'private' volumes load from it, "
                "skipping", name);
        }

        EC_EXIT_STATUS(0);
    }

    /* the shared state is root's and the sessions' group's */
    if (!vol_private && obj->options.netatalk_gid == (gid_t) -1) {
        const struct group *rootgroup = pwd == NULL ? getgrnam(NETATALK_GROUP)
                                        : NULL;

        if (rootgroup != NULL && rootgroup->gr_gid == 0) {
            LOG(log_error, logtype_afpd,
                "creatvol: volume \"%s\": group '%s' has gid 0; skipped: give "
                "a group made for afpd a gid of its own, or build with another "
                "(-Dwith-netatalk-group)", name, NETATALK_GROUP);
        } else if (pwd == NULL) {
            LOG(log_error, logtype_afpd,
                "creatvol: volume \"%s\": group '%s' does not exist; skipped: "
                "create it (see afpd(8)), then reload", name, NETATALK_GROUP);
        }

        EC_EXIT_STATUS(0);
    }

    /* Once volumes are loaded, we never change options again, we just delete em when they're removed from afp.conf */

    for (struct vol *vol = Volumes; vol; vol = vol->v_next) {
        /* the same name on another path is another volume */
        if (STRCMP(name, ==, vol->v_localname)
                && STRCMP(path, ==, vol->v_path) && vol->v_deleted) {
            /*
             * reloading config, volume still present, nothing else to do,
             * we don't change options for volumes once they're loaded
             */
            vol->v_deleted = 0;
            volume = vol;
            EC_EXIT_STATUS(0);
        }

        if (STRCMP(name, ==, vol->v_localname) && vol->v_deleted
                && (vol->v_flags & AFPVOL_OPEN)) {
            LOG(log_note, logtype_afpd,
                "volume \"%s\" path \"%s\": a client still holds the volume "
                "of that name on \"%s\"", name, path, vol->v_path);
            EC_EXIT_STATUS(0);
        }

        if (every) {
            continue;
        }

        if (STRCMP(path, ==, vol->v_path)) {
            LOG(log_note, logtype_afpd,
                "volume \"%s\" path \"%s\" is the same as volumes \"%s\" path",
                name, path, vol->v_configname);
            EC_EXIT_STATUS(0);
        }

        /* Check for nested volume paths */
        size_t vol_path_len = strnlen(vol->v_path, MAXPATHLEN);
        size_t new_path_len = strnlen(path, MAXPATHLEN);

        if (new_path_len > vol_path_len
                && strncmp(path, vol->v_path, vol_path_len) == 0
                && path[vol_path_len] == '/') {
            LOG(log_warning, logtype_afpd,
                "creatvol: volume \"%s\" path \"%s\" "
                "is nested inside volume \"%s\" path \"%s\", skipping",
                name, path, vol->v_configname, vol->v_path);
            EC_EXIT_STATUS(0);
        }

        if (vol_path_len > new_path_len
                && strncmp(vol->v_path, path, new_path_len) == 0
                && vol->v_path[new_path_len] == '/') {
            LOG(log_warning, logtype_afpd,
                "creatvol: volume \"%s\" path \"%s\" "
                "is nested inside volume \"%s\" path \"%s\", skipping",
                vol->v_configname, vol->v_path, name, path);
            EC_EXIT_STATUS(0);
        }
    }

    /*
     * Check if this non-Homes volume is nested inside a potential home volume.
     * Home volumes are created dynamically at login, so they won't be in the
     * Volumes list yet. We check against [Homes] basedir regex instead.
     */
    if (!homes) {
        const char *basedir = getoption_str(obj->iniconfig, INISEC_HOMES,
                                            "basedir regex", NULL, NULL);

        if (basedir) {
            regex_t basedir_reg;
            regmatch_t basedir_match[1];

            if (regcomp(&basedir_reg, basedir, REG_EXTENDED) == 0) {
                if (regexec(&basedir_reg, path, 1, basedir_match, 0) == 0
                        && basedir_match[0].rm_so == 0) {
                    /*
                     * Path matches basedir at position 0.
                     * A home volume path is: <basedir>/<user>[/<subpath>]
                     * Find the username component after the basedir match.
                     */
                    const char *remainder = path + basedir_match[0].rm_eo;

                    /* Skip leading slashes after basedir */
                    while (*remainder == '/') {
                        remainder++;
                    }

                    /* Skip the username component */
                    const char *slash = strchr(remainder, '/');

                    if (slash) {
                        /*
                         * Path extends beyond <basedir>/<user>.
                         * Check against [Homes] path option if set.
                         */
                        const char *homes_subpath = getoption_str(
                                                        obj->iniconfig, INISEC_HOMES, "path", NULL, NULL);

                        if (homes_subpath) {
                            /*
                             * Home volume is <basedir>/<user>/<subpath>.
                             * The new volume is nested only if it starts
                             * with <basedir>/<user>/<subpath>/
                             */
                            slash++; /* skip past '/' after username */
                            size_t subpath_len = strnlen(homes_subpath, MAXPATHLEN);

                            if (strncmp(slash, homes_subpath, subpath_len) == 0
                                    && (slash[subpath_len] == '/'
                                        || slash[subpath_len] == '\0')) {
                                LOG(log_warning, logtype_afpd,
                                    "creatvol: volume \"%s\" path \"%s\" "
                                    "is nested inside a [Homes] volume "
                                    "(basedir regex: \"%s\", path: \"%s\"), "
                                    "skipping",
                                    name, path, basedir, homes_subpath);
                                regfree(&basedir_reg);
                                EC_EXIT_STATUS(0);
                            }
                        } else {
                            /*
                             * No subpath: home volume is <basedir>/<user>.
                             * Any deeper path is nested.
                             */
                            LOG(log_warning, logtype_afpd,
                                "creatvol: volume \"%s\" path \"%s\" "
                                "is nested inside a [Homes] volume "
                                "(basedir regex: \"%s\"), skipping",
                                name, path, basedir);
                            regfree(&basedir_reg);
                            EC_EXIT_STATUS(0);
                        }
                    }
                }

                regfree(&basedir_reg);
            }
        }
    }

    /*
     * Check allow/deny lists:
     * allow -> either no list (-1), or in list (1)
     * deny -> either no list (-1), or not in list (0)
     * When root, always allow user based access
     */
    if (pwd) {
        if (pwd->pw_uid == 0) {
            LOG(log_debug, logtype_afpd,
                "creatvol: root user, skipping access checks for volume \"%s\"",
                section);
        } else {
            if (accessvol(obj, getoption_str(obj->iniconfig, section, "invalid users",
                                             preset, NULL), pwd->pw_name) == 1) {
                LOG(log_debug, logtype_afpd,
                    "creatvol: user \"%s\" is in invalid users list for volume \"%s\"",
                    pwd->pw_name, section);
                goto EC_CLEANUP;
            }

            if (accessvol(obj, getoption_str(obj->iniconfig, section, "valid users", preset,
                                             NULL), pwd->pw_name) == 0) {
                LOG(log_debug, logtype_afpd,
                    "creatvol: user \"%s\" is NOT in valid users list for volume \"%s\"",
                    pwd->pw_name, section);
                goto EC_CLEANUP;
            }
        }

        if (hostaccessvol(obj, section, getoption_str(obj->iniconfig, section,
                                                      "hosts deny", preset, NULL)) == 1) {
            LOG(log_debug, logtype_afpd,
                "creatvol: host is in hosts deny list for volume \"%s\"",
                section);
            goto EC_CLEANUP;
        }

        if (hostaccessvol(obj, section, getoption_str(obj->iniconfig, section,
                                                      "hosts allow", preset, NULL)) == 0) {
            LOG(log_debug, logtype_afpd,
                "creatvol: host is NOT in hosts allow list for volume \"%s\"",
                section);
            goto EC_CLEANUP;
        }
    }

    EC_NULL(volume = calloc(1, sizeof(struct vol)));
    EC_NULL(volume->v_configname = strdup(section));
    volume->v_vfs_ea = AFPVOL_EA_AUTO;
    volume->v_adouble = AD_VERSION;
    volume->v_umask = obj->options.umask;

    if (vol_private) {
        volume->v_flags |= AFPVOL_PRIVATE;
        volume->v_private_uid = private_uid;
    }

    if ((val = getoption_str(obj->iniconfig, section, "password", preset, NULL))) {
        LOG(log_warning, logtype_afpd,
            "creatvol(\"%s\"): the 'password' option is deprecated: the "
            "volume password crosses the network in clear text, holds at "
            "most 8 characters, and modern AFP clients do not support it",
            section);
        EC_NULL(volume->v_password = strdup(val));
    }

    if ((val = getoption_str(obj->iniconfig, section, "veto files", preset,
                             NULL))) {
        EC_NULL(volume->v_veto = strdup(val));
    }

    /* vol charset is in [G] and [V] */
    if ((val = getoption_str(obj->iniconfig, section, "vol charset", preset,
                             NULL))) {
        if (strcasecmp(val, "UTF-8") == 0) {
            EC_NULL(volume->v_volcodepage = strdup("UTF8"));
        } else {
            EC_NULL(volume->v_volcodepage = strdup(val));
        }
    } else {
        EC_NULL(volume->v_volcodepage = strdup(obj->options.volcodepage));
    }

    /* mac charset is in [G] and [V] */
    if ((val = getoption_str(obj->iniconfig, section, "mac charset", preset,
                             NULL))) {
        if (strncasecmp(val, "MAC", 3) != 0
                && strcasecmp(val, "UTF8-MAC") != 0) {
            LOG(log_warning, logtype_afpd, "Is '%s' really mac charset? ", val);
        }

        EC_NULL(volume->v_maccodepage = strdup(val));
    } else {
        EC_NULL(volume->v_maccodepage = strdup(obj->options.maccodepage));
    }

    vlen = strlen(name);
    /* a private volume's directory is its section's alone */
    val = getoption_str(obj->iniconfig, section, "vol dbpath",
                        vol_private ? NULL : preset, NULL);

    /* $u names each home's owner; a variable in a volume section can name
     * the loader rather than the volume's one owner */
    if (vol_private && val != NULL && *val != '\0'
            && (homes ? strstr(val, "$u") == NULL : strchr(val, '$') != NULL)) {
        LOG(log_warning, logtype_afpd,
            "creatvol: volume \"%s\": 'vol dbpath' %s %s, using the volume's "
            ".AppleDB", name, val, homes ? "needs $u" : "takes no variable");
        val = NULL;
    }

    if (vol_private && (val == NULL || *val == '\0')) {
        /* path is already resolved: no volxlate() */
        EC_NULL(dbpath = bformat("%s/.AppleDB", path));
        EC_NULL(volume->v_dbpath = strdup(cfrombstr(dbpath)));
    } else {
        EC_NULL(volume->v_dbpath = vol_dbpath(obj, section, name,
                                              vol_private ? NULL : preset,
                                              pwd));
    }

    /* no volume may hold a shared 'vol dbpath', its own or any section's */
    const char *held = NULL;

    for (char **p = shared_dbpaths; held == NULL && p != NULL && *p != NULL;
            p++) {
        if (path_at_or_below(*p, path)) {
            held = *p;
        }
    }

    if (held != NULL) {
        if (pwd == NULL || homes) {
            LOG(log_error, logtype_afpd,
                "creatvol: volume \"%s\" at %s holds the 'vol dbpath' %s; "
                "refused: set that vol dbpath outside every volume", name, path,
                held);
        }

        EC_FAIL;
    }

    val = vdgoption_str(obj->iniconfig, section, "cnid scheme", preset,
                        DEFAULT_CNID_SCHEME);

    if (vol_private) {
        private_option_warning(obj, section, name, "cnid scheme", "sqlite");
        val = "sqlite";
    }

    EC_NULL(volume->v_cnidscheme = strdup(val));
    val = vdgoption_str(obj->iniconfig, section, "legacy icon", preset, NULL);

    if (val && val[0] != '\0') {
        EC_NULL(volume->v_legacyicon = strdup(val));
    }

    if ((val = getoption_str(obj->iniconfig, section, "umask", preset, NULL))) {
        volume->v_umask = (int)strtol(val, NULL, 8);
    }

    if ((val = getoption_str(obj->iniconfig, section, "directory perm", preset,
                             NULL))) {
        volume->v_dperm = (int)strtol(val, NULL, 8);
    }

    if ((val = getoption_str(obj->iniconfig, section, "file perm", preset, NULL))) {
        volume->v_fperm = (int)strtol(val, NULL, 8);
    }

    if ((val = getoption_str(obj->iniconfig, section, "vol size limit", preset,
                             NULL))) {
        volume->v_limitsize = (uint32_t)strtoul(val, NULL, 10);
    }

    if ((val = getoption_str(obj->iniconfig, section, "preexec", preset, NULL))) {
        EC_NULL(volume->v_preexec = shellcmd_xlate(obj, val, pwd, path, name));
    }

    if ((val = getoption_str(obj->iniconfig, section, "postexec", preset, NULL))) {
        EC_NULL(volume->v_postexec = shellcmd_xlate(obj, val, pwd, path, name));
    }

    /* iniparser answers an empty "volume uuid =" with "", not NULL, so the
     * emptiness test is what routes such a volume to get_vol_uuid() below.
     * The sqlite CNID backend names its per-volume table after this. */
    if ((val = getoption_str(obj->iniconfig, section, "volume uuid", preset,
                             NULL)) && val[0] != '\0') {
        EC_NULL(volume->v_uuid = strdup(val));
        LOG(log_debug, logtype_afpd, "Volume '%s': UUID set from config: '%s'",
            name, volume->v_uuid);
    }

    /* Resolve ea from: volume section -> preset -> [Global] -> built-in
     * auto-detect.  An empty value ("ea = ") keeps auto-detect: an
     * explicitly emptied volume key opts out of inheritance. */
    val = vdgoption_str(obj->iniconfig, section, "ea", preset, NULL);

    if (val && *val) {
        if (strcasecmp(val, "sys") == 0) {
            volume->v_adouble = AD_VERSION_EA;
            volume->v_vfs_ea = AFPVOL_EA_SYS;
            ea_setting = "sys";
        } else if (strcasecmp(val, "samba") == 0) {
            volume->v_adouble = AD_VERSION_EA;
            volume->v_vfs_ea = AFPVOL_EA_SYS;
            volume->v_flags |= AFPVOL_EA_SAMBA;
        } else if (strcasecmp(val, "ad") == 0) {
            volume->v_adouble = AD_VERSION2;
            volume->v_vfs_ea = AFPVOL_EA_AD;
            ea_setting = "ad";
        } else if (strcasecmp(val, "none") == 0) {
            volume->v_vfs_ea = AFPVOL_EA_NONE;
            ea_setting = "none";
        } else {
            LOG(log_warning, logtype_afpd,
                "creatvol(\"%s\"): unknown ea mode \"%s\"; using auto-detect",
                name, val);
        }
    }

    /* multi protocol: other processes (Samba, NFS, local tools) mutate
     * this volume; the commit block below applies the coherency defaults. */
    if (vdgoption_bool(obj->iniconfig, section, "multi protocol", preset, 0)) {
        volume->v_flags |= AFPVOL_MULTIPROTO;
    }

    if ((val = getoption_str(obj->iniconfig, section, "casefold", preset, NULL))) {
        if (strcasecmp(val, "tolower") == 0) {
            volume->v_casefold = AFPVOL_UMLOWER;
        } else if (strcasecmp(val, "toupper") == 0) {
            volume->v_casefold = AFPVOL_UMUPPER;
        } else if (strcasecmp(val, "xlatelower") == 0) {
            volume->v_casefold = AFPVOL_UUPPERMLOWER;
        } else if (strcasecmp(val, "xlateupper") == 0) {
            volume->v_casefold = AFPVOL_ULOWERMUPPER;
        }
    }

    if (getoption_bool(obj->iniconfig, section, "case sensitive", preset, 1)) {
        volume->v_casefold |= AFPVOL_CASESENS;
    }

    if (getoption_bool(obj->iniconfig, section, "read only", preset, 0)) {
        volume->v_flags |= AFPVOL_RO;
    }

    if (getoption_bool(obj->iniconfig, section, "invisible dots", preset, 0)) {
        volume->v_flags |= AFPVOL_INV_DOTS;
    }

    if (getoption_bool(obj->iniconfig, section, "legacy volume size", preset, 0)) {
        volume->v_flags |= AFPVOL_LIMITSIZE;
    }

    if (getoption_bool(obj->iniconfig, section, "prodos", preset, 0)) {
        volume->v_flags |= AFPVOL_A2VOL;
    }

    if (!getoption_bool(obj->iniconfig, section, "stat vol", preset, 1)) {
        volume->v_flags |= AFPVOL_NOSTAT;
    }

    if (getoption_bool(obj->iniconfig, section, "unix priv", preset, 1)) {
        volume->v_flags |= AFPVOL_UNIX_PRIV;
    }

    if (!getoption_bool(obj->iniconfig, section, "cnid dev", preset, 1)) {
        volume->v_flags |= AFPVOL_NODEV;
    }

    if (getoption_bool(obj->iniconfig, section, "illegal seq", preset, 0)) {
        volume->v_flags |= AFPVOL_EILSEQ;
    }

    if (getoption_bool(obj->iniconfig, section, "time machine", preset, 0)) {
        volume->v_flags |= AFPVOL_TM;
    }

    if (getoption_bool(obj->iniconfig, section, "search db", preset, 1)) {
        volume->v_flags |= AFPVOL_SEARCHDB;
    }

    if (!getoption_bool(obj->iniconfig, section, "network ids", preset, 1)) {
        volume->v_flags |= AFPVOL_NONETIDS;
    }

#ifdef HAVE_ACLS

    if (getoption_bool(obj->iniconfig, section, "acls", preset, 1)) {
        volume->v_flags |= AFPVOL_ACLS;
    }

#endif

    if (!getoption_bool(obj->iniconfig, section, "convert appledouble", preset,
                        0)) {
        volume->v_flags |= AFPVOL_NOV2TOEACONV;
    }

    if (getoption_bool(obj->iniconfig, section, "follow symlinks", preset, 0)) {
        volume->v_flags |= AFPVOL_FOLLOWSYM;
    }

    if (getoption_bool(obj->iniconfig, section, "spotlight", preset,
                       obj->options.flags & OPTION_SPOTLIGHT_VOL)) {
        volume->v_flags |= AFPVOL_SPOTLIGHT;
        obj->options.flags |= OPTION_SPOTLIGHT;
    }

    val = vdgoption_str(obj->iniconfig, section, "spotlight backend", preset,
                        "cnid");

    if (vol_private) {
        private_option_warning(obj, section, name, "spotlight backend", "cnid");
        val = "cnid";
    }

    EC_NULL(volume->v_sl_backend_name = strdup(val));
    LOG(log_debug, logtype_afpd,
        "creatvol: volume \"%s\": spotlight backend \"%s\"",
        name, volume->v_sl_backend_name);

    if (getoption_bool(obj->iniconfig, section, "delete veto files", preset, 0)) {
        volume->v_flags |= AFPVOL_DELVETO;
    }

    if (getoption_bool(obj->iniconfig, section, "preexec close", preset, 0)) {
        volume->v_preexec_close = 1;
    }

    if ((val = getoption_str(obj->iniconfig, section, "ignored attributes", preset,
                             obj->options.ignored_attr))) {
        if (strstr(val, "all")) {
            volume->v_ignattr |= ATTRBIT_NOWRITE | ATTRBIT_NORENAME | ATTRBIT_NODELETE;
        }

        if (strstr(val, "nowrite")) {
            volume->v_ignattr |= ATTRBIT_NOWRITE;
        }

        if (strstr(val, "norename")) {
            volume->v_ignattr |= ATTRBIT_NORENAME;
        }

        if (strstr(val, "nodelete")) {
            volume->v_ignattr |= ATTRBIT_NODELETE;
        }
    }

    val = vdgoption_str(obj->iniconfig, section, "chmod request", preset,
                        "preserve");

    if (strcasecmp(val, "ignore") == 0) {
        volume->v_flags |= AFPVOL_CHMOD_IGNORE;
    } else if (strcasecmp(val, "preserve") == 0) {
        volume->v_flags |= AFPVOL_CHMOD_PRESERVE_ACL;
    } else if (strcasecmp(val, "simple") != 0) {
        LOG(log_warning, logtype_afpd,
            "unknown 'chmod request' setting: '%s', using default", val);
        volume->v_flags |= AFPVOL_CHMOD_PRESERVE_ACL;
    }

    /*
     * Handle read-only behaviour. semantics:
     * 1) neither the rolist nor the rwlist exist -> rw
     * 2) rolist exists -> ro if user is in it.
     * 3) rwlist exists -> ro unless user is in it.
     */
    if (pwd &&
            (accessvol(obj, getoption_str(obj->iniconfig, section, "rolist", preset, NULL),
                       pwd->pw_name) == 1
             || accessvol(obj, getoption_str(obj->iniconfig, section, "rwlist", preset,
                                             NULL), pwd->pw_name) == 0)
       ) {
        volume->v_flags |= AFPVOL_RO;
    }

    if (volume->v_flags & AFPVOL_NODEV) {
        volume->v_ad_options |= ADVOL_NODEV;
    }

    if (volume->v_flags & AFPVOL_UNIX_PRIV) {
        volume->v_ad_options |= ADVOL_UNIXPRIV;
    }

    if (volume->v_flags & AFPVOL_INV_DOTS) {
        volume->v_ad_options |= ADVOL_INVDOTS;
    }

    if (volume->v_flags & AFPVOL_FOLLOWSYM) {
        volume->v_ad_options |= ADVOL_FOLLO_SYML;
    }

    if (volume->v_flags & AFPVOL_RO) {
        volume->v_ad_options |= ADVOL_RO;
    }

    /* Mac to Unix conversion flags*/
    if (volume->v_flags & AFPVOL_EILSEQ) {
        volume->v_mtou_flags |= CONV__EILSEQ;
    }

    if (volume->v_casefold & AFPVOL_MTOUUPPER) {
        volume->v_mtou_flags |= CONV_TOUPPER;
    } else if (volume->v_casefold & AFPVOL_MTOULOWER) {
        volume->v_mtou_flags |= CONV_TOLOWER;
    }

    /* Unix to Mac conversion flags*/
    volume->v_utom_flags = CONV_IGNORE;

    if (volume->v_casefold & AFPVOL_UTOMUPPER) {
        volume->v_utom_flags |= CONV_TOUPPER;
    } else if (volume->v_casefold & AFPVOL_UTOMLOWER) {
        volume->v_utom_flags |= CONV_TOLOWER;
    }

    if (volume->v_flags & AFPVOL_EILSEQ) {
        volume->v_utom_flags |= CONV__EILSEQ;
    }

    /* suffix for mangling use (lastvid + 1)   */
    /* because v_vid has not been decided yet. */
    if (lastvid == UINT16_MAX) {
        LOG(log_error, logtype_default, "vid overflow");
        EC_FAIL;
    }

    suffixlen = snprintf(suffix, sizeof(suffix), "#%X", lastvid + 1);

    if (suffixlen >= sizeof(suffix)) {
        LOG(log_error, logtype_default, "vid overflow");
        EC_FAIL;
    }

    /* Unicode Volume Name */
    /* Firstly convert name from unixcharset to UTF8-MAC */
    flags = CONV_IGNORE;
    tmpvlen = convert_charset(obj->options.unixcharset, CH_UTF8_MAC, 0, name, vlen,
                              tmpname, AFPVOL_U8MNAMELEN, &flags);

    if (tmpvlen <= 0) {
        strcpy(tmpname, "???");
        tmpvlen = 3;
    }

    /* Do we have to mangle ? */
    if ((flags & CONV_REQMANGLE) || (tmpvlen > obj->options.volnamelen)) {
        if (tmpvlen + suffixlen > obj->options.volnamelen) {
            flags = CONV_FORCE;
            tmpvlen = convert_charset(obj->options.unixcharset, CH_UTF8_MAC, 0, name, vlen,
                                      tmpname, obj->options.volnamelen - suffixlen, &flags);
            tmpname[tmpvlen >= 0 ? tmpvlen : 0] = 0;
        }

        strcat(tmpname, suffix);
        tmpvlen = strlen(tmpname);
    }

    /* Secondly convert name from UTF8-MAC to UCS2 */
    if (0 >= (u8mvlen = convert_string(CH_UTF8_MAC, CH_UCS2, tmpname, tmpvlen,
                                       u8mtmpname, AFPVOL_U8MNAMELEN * 2))) {
        EC_FAIL;
    }

    LOG(log_maxdebug, logtype_afpd, "creatvol: Volume '%s' -> UTF8-MAC Name: '%s'",
        name, tmpname);
    /* Maccharset Volume Name */
    /* Firsty convert name from unixcharset to maccharset */
    flags = CONV_IGNORE;
    tmpvlen = convert_charset(obj->options.unixcharset, obj->options.maccharset, 0,
                              name, vlen, tmpname, AFPVOL_U8MNAMELEN, &flags);

    if (tmpvlen <= 0) {
        strcpy(tmpname, "???");
        tmpvlen = 3;
    }

    /* Do we have to mangle ? */
    if ((flags & CONV_REQMANGLE) || (tmpvlen > AFPVOL_MACNAMELEN)) {
        if (tmpvlen + suffixlen > AFPVOL_MACNAMELEN) {
            flags = CONV_FORCE;
            tmpvlen = convert_charset(obj->options.unixcharset,
                                      obj->options.maccharset,
                                      0,
                                      name,
                                      vlen,
                                      tmpname,
                                      AFPVOL_MACNAMELEN - suffixlen,
                                      &flags);
            tmpname[tmpvlen >= 0 ? tmpvlen : 0] = 0;
        }

        strcat(tmpname, suffix);
        tmpvlen = strlen(tmpname);
    }

    /* Secondly convert name from maccharset to UCS2 */
    if (0 >= (macvlen = convert_string(obj->options.maccharset,
                                       CH_UCS2,
                                       tmpname,
                                       tmpvlen,
                                       mactmpname,
                                       AFPVOL_U8MNAMELEN * 2))) {
        EC_FAIL;
    }

    LOG(log_maxdebug, logtype_afpd, "creatvol: Volume '%s' ->  Longname: '%s'",
        name, tmpname);
    EC_NULL(volume->v_localname = strdup(name));
    EC_NULL(volume->v_u8mname = strdup_w(u8mtmpname));
    EC_NULL(volume->v_macname = strdup_w(mactmpname));
    EC_NULL(volume->v_path = strdup(path));
    volume->v_name = utf8_encoding(obj) ? volume->v_u8mname : volume->v_macname;
    volume->v_rootfd = -1;
#ifdef __svr4__
    volume->v_qfd = -1;
#endif /* __svr4__ */
    /* os X start at 1 and use network order i.e. 1 2 3 */
    lastvid++;

    if (lastvid == UINT16_MAX) {
        LOG(log_error, logtype_default,
            "creatvol(\"%s\"): exceeded maximum number of volumes",
            volume->v_path);
        EC_FAIL;
    }

    volume->v_vid = lastvid;
    volume->v_vid = htons(volume->v_vid);
#ifdef HAVE_ACLS

    if (!check_vol_acl_support(volume)) {
        LOG(log_info, logtype_afpd, "creatvol(\"%s\"): disabling ACL support",
            volume->v_path);
        volume->v_flags &= ~AFPVOL_ACLS;
        obj->options.flags &= ~(OPTION_ACL2MODE | OPTION_ACL2MACCESS);
    }

#endif

    /* Check EA support on volume */
    if (volume->v_vfs_ea == AFPVOL_EA_AUTO || volume->v_adouble == AD_VERSION_EA) {
        check_ea_support(volume);
    }

    /* ea = samba promises Samba-readable metadata; a volume that cannot
     * store EAs cannot keep that promise.  Refuse to load it rather than
     * serve AppleDouble v2 that Samba cannot read. */
    if ((volume->v_flags & AFPVOL_EA_SAMBA)
            && volume->v_adouble != AD_VERSION_EA) {
        LOG(log_error, logtype_afpd,
            "creatvol(\"%s\"): ea = samba requires filesystem Extended "
            "Attribute support, which this volume lacks; volume not loaded",
            name);
        /* The volume never joins the chain, so return its vid: a
         * misconfigured volume is retried on every config reload and would
         * otherwise walk lastvid to overflow, refusing valid volumes too. */
        lastvid--;
        EC_FAIL;
    }

    initvol_vfs(volume);

    /* no 'volume uuid': the UUID file's line, else a derived one */
    if (!volume->v_uuid) {
        volume->v_uuid = get_vol_uuid(obj, volume->v_localname, pwd == NULL);
    }

    /* no errors shall happen beyond this point because the cleanup would mess the volume chain up */

    /* Applied only after the volume can no longer fail: options changes
     * are process-global and volume_free() cannot undo them. */
    if (volume->v_flags & AFPVOL_MULTIPROTO) {
        apply_multiprotocol_defaults(obj, name);
    }

    /* Static configuration advice: log it from the startup volume load
     * (pwd is NULL only there, not for a session's user load) so it does
     * not repeat on every login. */
    if (pwd == NULL) {
        log_ea_format_advice(volume, ea_setting);
    }

    volume->v_next = Volumes;
    Volumes = volume;
    volume->v_obj = obj;
    LOG(log_debug, logtype_afpd, "creatvol: volume \"%s\" path \"%s\": built",
        name, path);
EC_CLEANUP:
    LOG(log_debug, logtype_afpd, "creatvol: END: %d", ret);

    if (dbpath) {
        bdestroy(dbpath);
    }

    if (ret != 0) {
        if (volume) {
            volume_free(volume);
        }

        return NULL;
    }

    return volume;
}

/*!
 * @brief Tell whether afp.conf changed since the last check, by its mtime
 *
 * A newer mtime becomes the stored one. A failed stat also counts as a
 * change, so the reload that follows fails as well.
 *
 * @param[in,out] obj  AFP object with the config file path and the stored mtime
 * @returns 1 for a change or a failed stat, 0 otherwise
 */
static int volfile_changed(AFPObj *obj)
{
    struct stat st;
    struct afp_options *p = &obj->options;
    int result;
    result = stat(p->configfile, &st);

    if (result != 0) {
        LOG(log_debug, logtype_afpd, "where is the config file %s ?",
            p->configfile);
        /*
         * We return 1 which means "config file changed". The caller
         * will re-read config and fail too which is what we want.
         */
        return 1;
    }

    if (st.st_mtime > p->volfile.mtime) {
        p->volfile.mtime = st.st_mtime;
        return 1;
    }

    return 0;
}

/*!
 * @brief Tell whether an afp.conf section defines a volume
 *
 * @param[in] sec  section name
 * @returns 0 for the Global section, 1 for any other
 */
static int vol_section(const char *sec)
{
    if (STRCMP(sec, ==, INISEC_GLOBAL)) {
        return 0;
    }

    return 1;
}

#define MAXPRESETLEN 100
/*!
 * @brief Create the volumes of the afp.conf sections and add them to the volume
 * list
 *
 * Every section other than Global names a volume with a path and a volume
 * name. Its preset falls back to the vol preset of Global. The call expands
 * the variables of the path and then of the name. The [Homes] section gives
 * the home of the user in an AFP session. It needs a user other than the
 * guest, with a home that matches the basedir regex. The regex compiles once
 * per process.
 *
 * Every section that fails, apart from a skipped [Homes], adds 1 to
 * vols_skipped of obj. The master reads the volumes too, for the Zeroconf
 * announcements.
 *
 * @param[in,out] obj    AFP object with the parsed afp.conf
 * @param[in]     pwent  user entry of the session, or NULL
 * @param[in]     every  true to skip no section for another's path, as
 *                       creatvol() takes it
 * @returns 0
 */
static int readvolfile(AFPObj *obj, const struct passwd *pwent, bool every)
{
    EC_INIT;
    static int regexerr = -1;
    static regex_t reg;
    char        *realvolpath;
    char        volname[AFPVOL_U8MNAMELEN + 1];
    char        path[MAXPATHLEN + 1], tmp[MAXPATHLEN + 1];
    const char  *preset, *default_preset, *p, *basedir;
    int         i;
    regmatch_t match[1];
    LOG(log_debug, logtype_afpd, "readvolfile: BEGIN");
    int secnum = iniparser_getnsec(obj->iniconfig);
    LOG(log_debug, logtype_afpd, "readvolfile: sections: %d", secnum);
    const char *secname;

    if ((default_preset = getoption_str(obj->iniconfig, INISEC_GLOBAL, "vol preset",
                                        NULL, NULL))) {
        LOG(log_debug, logtype_afpd, "readvolfile: default_preset: %s", default_preset);
    }

    shared_dbpaths = collect_shared_dbpaths(obj);

    for (i = 0; i < secnum; i++) {
        secname = iniparser_getsecname(obj->iniconfig, i);

        if (!vol_section(secname)) {
            continue;
        }

        if (STRCMP(secname, ==, INISEC_HOMES)) {
            have_uservol = 1;

            if (!IS_AFP_SESSION(obj)
                    || strcmp(obj->username, obj->options.guest) == 0)
                /* not an AFP session, but dbd or ad util, or guest login */
            {
                continue;
            }

            if (pwent->pw_dir == NULL || STRCMP("", ==, pwent->pw_dir)) {
                LOG(log_debug, logtype_afpd,
                    "readvolfile: pwent->pw_dir: NULL or \"\" - no user home");
                continue;
            }

            LOG(log_debug, logtype_afpd, "readvolfile: pwent->pw_dir: '%s'", pwent->pw_dir);

            if ((realpath(pwent->pw_dir, tmp)) == NULL) {
                LOG(log_debug, logtype_afpd, "readvolfile: Cannot get realpath '%s' (%s).",
                    pwent->pw_dir, strerror(errno));
                continue;
            }

            LOG(log_debug, logtype_afpd, "readvolfile: realpath pwent->pw_dir: '%s'", tmp);

            /* check if user home matches our "basedir regex" */
            if ((basedir = getoption_str(obj->iniconfig, INISEC_HOMES, "basedir regex",
                                         NULL, NULL)) == NULL) {
                LOG(log_error, logtype_afpd,
                    "\"basedir regex =\" must be defined in [Homes] section");
                continue;
            }

            LOG(log_debug, logtype_afpd, "readvolfile: basedir regex: '%s'", basedir);

            if (regexerr != 0 && (regexerr = regcomp(&reg, basedir, REG_EXTENDED)) != 0) {
                char errbuf[1024];
                regerror(regexerr, &reg, errbuf, sizeof(errbuf));
                LOG(log_debug, logtype_default, "readvolfile: bad basedir regex: %s", errbuf);
                continue;
            }

            if (regexec(&reg, tmp, 1, match, 0) == REG_NOMATCH) {
                LOG(log_error, logtype_default,
                    "readvolfile: user home \"%s\" doesn't match basedir regex \"%s\"",
                    tmp, basedir);
                continue;
            }

            if ((p = getoption_str(obj->iniconfig, INISEC_HOMES, "path", NULL, NULL))) {
                strlcat(tmp, "/", MAXPATHLEN);
                strlcat(tmp, p, MAXPATHLEN);
            }
        } else {
            /* Get path */
            if ((p = getoption_str(obj->iniconfig, secname, "path", NULL, NULL)) == NULL) {
                LOG(log_error, logtype_afpd,
                    "readvolfile: section [%s] has no 'path', skipping", secname);
                obj->vols_skipped++;
                continue;
            }

            strlcpy(tmp, p, MAXPATHLEN);
        }

        if (volxlate(obj, path, sizeof(path) - 1, tmp, pwent, NULL, NULL) == NULL) {
            obj->vols_skipped++;
            continue;
        }

        /* do variable substitution for volume name */
        if (STRCMP(secname, ==, INISEC_HOMES)) {
            p = getoption_str(obj->iniconfig, INISEC_HOMES, "home name", NULL, "$u's home");

            if (strstr(p, "$u") == NULL) {
                LOG(log_warning, logtype_afpd, "home name must contain $u.");
                p = "$u's home";
            }

            if (strchr(p, ':') != NULL) {
                LOG(log_warning, logtype_afpd, "home name must not contain \":\".");
                p = "$u's home";
            }

            strlcpy(tmp, p, MAXPATHLEN);
        } else {
            p = getoption_str(obj->iniconfig, secname, "volume name", NULL, NULL);
            strlcpy(tmp, p ? p : secname, AFPVOL_U8MNAMELEN);
        }

        if (volxlate(obj, volname, sizeof(volname) - 1, tmp, pwent, path,
                     NULL) == NULL) {
            obj->vols_skipped++;
            continue;
        }

        preset = getoption_str(obj->iniconfig, secname, "vol preset", NULL, NULL);

        if ((realvolpath = realpath_safe(path)) == NULL) {
            const int err = errno;
            const char *raw = getoption_str(obj->iniconfig, secname, "path",
                                            NULL, NULL);
            const char *owner = getoption_str(obj->iniconfig, secname,
                                              "private", preset ? preset
                                              : default_preset, NULL);

            /* only root makes a shared volume's state; a private volume's
             * path resolves as its owner, a session's in the session */
            if (geteuid() == 0 && !names_session(raw)
                    && (owner == NULL || *owner == '\0')) {
                /* root squashed on NFS, or kept out of FUSE, still makes the
                 * state at 'vol dbpath' */
                if (err == EACCES && (realvolpath = strdup(path)) != NULL) {
                    LOG(log_info, logtype_afpd,
                        "readvolfile: volume \"%s\": %s: %s; its state is "
                        "made, and sessions check its path", volname, path,
                        strerror(err));
                } else {
                    LOG(log_error, logtype_afpd,
                        "readvolfile: volume \"%s\": %s: %s; skipped", volname,
                        path, strerror(err));
                }
            }

            if (realvolpath == NULL) {
                obj->vols_skipped++;
                continue;
            }
        }

        if (creatvol(obj, pwent, secname, volname, realvolpath,
                     preset ? preset : default_preset ? default_preset : NULL,
                     every) == NULL) {
            obj->vols_skipped++;
        }

        free(realvolpath);
    }

    free_shared_dbpaths(shared_dbpaths);
    shared_dbpaths = NULL;
#if 0
EC_CLEANUP:
#endif
    EC_EXIT;
}

static struct extmap    *Extmap = NULL, *Defextmap = NULL;
static int              Extmap_cnt;

/*!
 * @brief Add an extension mapping to the unsorted extension map
 *
 * The call skips the leading dot of ext. A repeated extension keeps its
 * first mapping, compared by strdiacasecmp without regard to case. The call
 * stores the first 4 bytes of type and of creator, or 4 zeros for an empty
 * one.
 *
 * @param[in] ext      extension with its leading dot
 * @param[in] type     file type, up to 4 characters
 * @param[in] creator  creator code, up to 4 characters
 * @returns 0, or -1 when an allocation fails
 */
static int setextmap(char *ext, char *type, char *creator)
{
    EC_INIT;
    struct extmap *em;
    int           cnt;

    if (Extmap == NULL) {
        EC_NULL_LOG(Extmap = calloc(1, sizeof(struct extmap)));
    }

    ext++;

    for (em = Extmap, cnt = 0; em->em_ext; em++, cnt++)
        if ((strdiacasecmp(em->em_ext, ext)) == 0) {
            goto EC_CLEANUP;
        }

    EC_NULL_LOG(Extmap = realloc(Extmap, sizeof(struct extmap) * (cnt + 2)));
    (Extmap + cnt + 1)->em_ext = NULL;
    em = Extmap + cnt;
    EC_NULL(em->em_ext = strdup(ext));

    if (*type == '\0') {
        memcpy(em->em_type, "\0\0\0\0", sizeof(em->em_type));
    } else {
        memcpy(em->em_type, type, sizeof(em->em_type));
    }

    if (*creator == '\0') {
        memcpy(em->em_creator, "\0\0\0\0", sizeof(em->em_creator));
    } else {
        memcpy(em->em_creator, creator, sizeof(em->em_creator));
    }

EC_CLEANUP:
    EC_EXIT;
}

/*!
 * @brief Order two extension map entries by extension, for qsort
 *
 * @param[in] map1  first entry
 * @param[in] map2  second entry
 * @returns the strdiacasecmp result of the two extensions
 */
static int extmap_cmp(const void *map1, const void *map2)
{
    const struct extmap *em1 = map1;
    const struct extmap *em2 = map2;
    return strdiacasecmp(em1->em_ext, em2->em_ext);
}

/*!
 * @brief Count and sort the extension map, and make its "." line the default
 * mapping
 *
 * The empty extension of a "." line sorts first.
 */
static void sortextmap(void)
{
    struct extmap   *em;
    Extmap_cnt = 0;

    if ((em = Extmap) == NULL) {
        return;
    }

    while (em->em_ext) {
        em++;
        Extmap_cnt++;
    }

    if (Extmap_cnt) {
        qsort(Extmap, Extmap_cnt, sizeof(struct extmap), extmap_cmp);

        if (*Extmap->em_ext == 0) {
            /* the first line is really "." the default entry,
             * we remove the leading '.' in setextmap
             */
            Defextmap = Extmap;
        }
    }
}

/*!
 * @brief Free the extension map and clear the default mapping
 */
static void free_extmap(void)
{
    struct extmap   *em;

    if (Extmap) {
        for (em = Extmap; em->em_ext; em++) {
            free(em->em_ext);
        }

        free(Extmap);
        Extmap = NULL;
        Defextmap = Extmap;
        Extmap_cnt = 0;
    }
}

/*!
 * @brief Compare an extension with an extension map entry, for bsearch
 *
 * @param[in] key  extension without its dot
 * @param[in] obj  map entry
 * @returns the strdiacasecmp result of @p key and the entry extension
 */
static int ext_cmp_key(const void *key, const void *obj)
{
    const char          *p = key;
    const struct extmap *em = obj;
    return strdiacasecmp(p, em->em_ext);
}

/*!
 * @brief Return the extension mapping for a file name
 *
 * The extension follows the last dot and matches by strdiacasecmp without
 * regard to case. A name without an extension, or one that the map lacks,
 * gets the default mapping.
 *
 * @param[in] path  file name
 * @returns the mapping, or the default mapping, which is NULL without a "."
 *          line
 */
struct extmap *getextmap(const char *path)
{
    char      *p;
    struct extmap *em;

    if (!Extmap_cnt || NULL == (p = strrchr(path, '.'))) {
        return Defextmap;
    }

    p++;

    if (!*p) {
        return Defextmap;
    }

    em = bsearch(p, Extmap, Extmap_cnt, sizeof(struct extmap), ext_cmp_key);

    if (em) {
        return em;
    } else {
        return Defextmap;
    }
}

/*!
 * @brief Return the default extension mapping, the "." line of the extension
 * map
 *
 * @returns the mapping, or NULL without a "." line
 */
struct extmap *getdefextmap(void)
{
    return Defextmap;
}

/*!
 * @brief Read an extension map file and sort the map
 *
 * Each line whose first token starts with a dot maps that extension to a
 * type and a creator, and the call ignores every other line. The "." line
 * sets the default mapping.
 *
 * @param[in] file  path of the extension map file
 * @returns 0, or -1 when the file cannot open or close
 */
static int readextmap(const char *file)
{
    EC_INIT;
    FILE        *fp;
    char        ext[256];
    char        buf[256];
    char        type[5], creator[5];
    LOG(log_debug, logtype_afpd, "readextmap: loading \"%s\"", file);
    EC_NULL_LOGSTR(fp = fopen(file, "r"), "Couldn't open extension mapping file %s",
                   file);

    while (fgets(buf, sizeof(buf), fp) != NULL) {
        initline(strlen(buf), buf);
        parseline(sizeof(ext) - 1, ext);

        switch (ext[0]) {
        case '.' :
            parseline(sizeof(type) - 1, type);
            parseline(sizeof(creator) - 1, creator);
            setextmap(ext, type, creator);
            LOG(log_debug, logtype_afpd, "readextmap: mapping: '%s' -> %s/%s", ext, type,
                creator);
            break;
        }
    }

    sortextmap();
    EC_ZERO(fclose(fp));
    LOG(log_debug, logtype_afpd, "readextmap: done", file);
EC_CLEANUP:
    EC_EXIT;
}

/**************************************************************
 * API functions
 **************************************************************/

/*!
 * @brief Remove a volume from the volume list
 *
 * Removing the first volume empties the list, which drops the other volumes
 * too.
 *
 * @param[in] volume  volume to remove
 */
void volume_unlink(struct vol *volume)
{
    struct vol *vol, *ovol, *nvol;

    if (volume == Volumes) {
        Volumes = NULL;
        return;
    }

    for (vol = Volumes->v_next, ovol = Volumes; vol; vol = nvol) {
        nvol = vol->v_next;

        if (vol == volume) {
            ovol->v_next = nvol;
            break;
        } else {
            ovol = vol;
        }
    }
}

/*!
 * @brief Free a volume and the strings that loading it allocated
 *
 * Opening a volume with afp_openvol allocates more, and closevol frees
 * those.
 *
 * @param[in] vol  volume to free
 */
void volume_free(struct vol *vol)
{
    free(vol->v_configname);
    free(vol->v_localname);
    free(vol->v_u8mname);
    free(vol->v_macname);
    free(vol->v_path);
    free(vol->v_password);
    free(vol->v_veto);
    free(vol->v_volcodepage);
    free(vol->v_maccodepage);
    free(vol->v_cnidscheme);
    free(vol->v_dbpath);
    free(vol->v_gvs);
    free(vol->v_uuid);
    free(vol->v_legacyicon);
    free(vol->v_icon_rfork);
    free(vol->v_preexec);
    free(vol->v_postexec);
    free(vol->v_sl_backend_name);
    free(vol);
}

/*!
 * @brief Load the Mac and volume charsets of a volume
 *
 * @param[in,out] vol  volume with the codepage names, receives the two charsets
 * @returns 0, or -1 when a charset fails to load
 */
int load_charset(struct vol *vol)
{
    if ((vol->v_maccharset = add_charset(vol->v_maccodepage)) == (charset_t) -1) {
        LOG(log_error, logtype_default, "Setting mac charset '%s' failed",
            vol->v_maccodepage);
        return -1;
    }

    if ((vol->v_volcharset = add_charset(vol->v_volcodepage)) == (charset_t) -1) {
        LOG(log_error, logtype_default, "Setting vol charset '%s' failed",
            vol->v_volcodepage);
        return -1;
    }

    return 0;
}

/*!
 * @brief Load the volumes of afp.conf, or reload them after a change
 *
 * A session builds its user's volumes once, from the master's parse it
 * inherits, and never reads afp.conf; a reload restarts the session.
 *
 * @param[in,out] obj    AFP object with the options and the session user
 * @param[in]     flags  LV_ALL to skip the user lookup and the access checks,
 *                       a private volume still following obj->uid, LV_FORCE
 *                       to reload an unchanged file, LV_PARSED to read no
 *                       file and build every section, or LV_DEFAULT
 * @returns 0, or -1 on error
 */
int load_afp_conf_vols(AFPObj *obj, lv_flags_t flags)
{
    EC_INIT;
    static long         bufsize;
    static char        *pwbuf = NULL;
    int                 fd = -1;
    struct passwd       pwent;
    struct passwd      *pwresult = NULL;
    struct stat         st;
    struct vol         *vol;
    const bool          session = IS_AFP_SESSION(obj);
    LOG(log_debug, logtype_afpd, "load_afp_conf_vols: BEGIN");

    /* a session's volume list is its user's, built once, after login() */
    if (session && (obj->uid == 0 || obj->options.volfile.loaded)) {
        goto EC_CLEANUP;
    }

    if (pwbuf == NULL) {
        bufsize = sysconf(_SC_GETPW_R_SIZE_MAX);

        /* Value was indeterminate */
        if (bufsize == -1) {
            /* Should be more than enough */
            bufsize = 16384;
        }

        EC_NULL(pwbuf = malloc(bufsize));
    }

    /* Fast path: an unchanged config needs no open, no lock, no work.
     * The mtime comparison here is read-only (volfile_changed() below,
     * under the lock, is what consumes it), so a stale answer costs at
     * most one extra reload cycle. */
    if (!session && obj->options.volfile.loaded && !(flags & LV_FORCE)
            && stat(obj->options.configfile, &st) == 0
            && st.st_mtime <= obj->options.volfile.mtime) {
        goto EC_CLEANUP;
    }

    if (!(flags & LV_ALL)) {
        /* the C library's size is a guess; a longer record is ERANGE */
        while ((ret = getpwuid_r(obj->uid, &pwent, pwbuf, bufsize,
                                 &pwresult)) == ERANGE) {
            char *grown;
            EC_NULL(grown = realloc(pwbuf, bufsize * 2));
            pwbuf = grown;
            bufsize *= 2;
        }

        if (pwresult == NULL) {
            LOG(log_error, logtype_afpd, "load_afp_conf_vols: getpwuid_r: %s",
                ret ? strerror(ret) : "user not found");
            EC_FAIL;
        }

        pwresult = &pwent;
    }

    if (session || (flags & LV_PARSED)) {
        obj->vols_skipped = 0;
        EC_ZERO_LOG(readvolfile(obj, pwresult,
                                !session && (flags & LV_PARSED)));
        obj->options.volfile.loaded = 1;
        goto EC_CLEANUP;
    }

    /* Open and lock the config FIRST: a failure here must leave the reload
     * state untouched (volfile mtime unconsumed, no v_deleted marks), so a
     * transient lock contention only delays the reload to the next attempt
     * instead of silently swallowing it. */
    fd = open(obj->options.configfile, O_RDONLY);
    int open_errno = errno;

    if (fd == -1) {
        LOG(log_error, logtype_afpd,
            "load_afp_conf_vols: can't open configfile \"%s\": %s",
            obj->options.configfile, strerror(open_errno));
        EC_FAIL;
    }

    int locked = 0;

    for (int retries = 0; retries < 2; retries++) {
        if (read_lock(fd, 0, SEEK_SET, 0) == 0) {
            locked = 1;
            break;
        }

        if (retries == 0) {
            sleep(1);
        }
    }

    if (!locked) {
        LOG(log_error, logtype_afpd,
            "load_afp_conf_vols: can't lock configfile \"%s\": %s",
            obj->options.configfile, strerror(errno));
        EC_FAIL;
    }

    if (Volumes) {
        if (!(flags & LV_FORCE) && !volfile_changed(obj)
                && obj->options.volfile.loaded) {
            goto EC_CLEANUP;
        }

        have_uservol = 0;

        for (vol = Volumes; vol; vol = vol->v_next) {
            vol->v_deleted = 1;
        }
    } else {
        LOG(log_debug, logtype_afpd, "load_afp_conf_vols: no volumes yet");
        EC_ZERO_LOG(stat(obj->options.configfile, &st));
        obj->options.volfile.mtime = st.st_mtime;
    }

    if (obj->iniconfig) {
        iniparser_freedict(obj->iniconfig);
    }

    LOG(log_debug, logtype_afpd, "load_afp_conf_vols: loading: %s",
        obj->options.configfile);
    obj->iniconfig = iniparser_load(obj->options.configfile);
    /* a file that does not parse is read again at the next call */
    obj->options.volfile.loaded = obj->iniconfig != NULL;
    obj->vols_skipped = 0;
    EC_ZERO_LOG(readvolfile(obj, pwresult, false));
    struct vol *nextvol, *prevvol;
    vol = Volumes;
    prevvol = NULL;

    while (vol) {
        /* a dropped volume can hold a path this read skipped, or wait for
         * its close: the next call reads again */
        if (vol->v_deleted) {
            obj->options.volfile.loaded = 0;
        }

        if (vol->v_deleted && !(vol->v_flags & AFPVOL_OPEN)) {
            LOG(log_debug, logtype_afpd, "load_afp_conf_vols: deleted: %s",
                vol->v_localname);
            nextvol = vol->v_next;

            if (prevvol) {
                prevvol->v_next = vol->v_next;
            } else {
                Volumes = nextvol;
            }

            volume_free(vol);
            vol = nextvol;
            continue;
        }

        prevvol = vol;
        vol = vol->v_next;
    }

EC_CLEANUP:

    if (fd != -1) {
        (void)close(fd);
    }

    LOG(log_debug, logtype_afpd, "load_afp_conf_vols: END");
    EC_EXIT;
}

/*!
 * @brief Free every volume and reset the load state, so the next load reads
 * afp.conf again
 *
 * The volume ID counter restarts at 0.
 *
 * @param[in,out] obj  AFP object whose stored afp.conf mtime resets
 */
void unload_volumes(AFPObj *obj)
{
    struct vol *vol, *p;
    LOG(log_debug, logtype_afpd, "unload_volumes: BEGIN");
    p = Volumes;

    while (p) {
        vol = p;
        p = vol->v_next;
        volume_free(vol);
    }

    Volumes = NULL;
    obj->options.volfile.mtime = 0;
    obj->options.volfile.loaded = 0;
    lastvid = 0;
    have_uservol = 0;
    LOG(log_debug, logtype_afpd, "unload_volumes: END");
}

/*!
 * @brief Return the head of the volume list, which holds open and closed
 * volumes
 *
 * @returns the first volume, or NULL without volumes
 */
struct vol *getvolumes(void)
{
    return Volumes;
}

/*!
 * @brief Find an open volume by its volume ID
 *
 * @param[in] vid  volume ID
 * @returns the volume, or NULL for an unknown ID or a volume that is not open
 */
struct vol *getvolbyvid(const uint16_t vid)
{
    struct vol  *vol;

    for (vol = Volumes; vol; vol = vol->v_next) {
        if (vid == vol->v_vid) {
            break;
        }
    }

    if (vol == NULL || (vol->v_flags & AFPVOL_OPEN) == 0) {
        return NULL;
    }

    return vol;
}

/*!
 * @brief get username by path
 *
 * getvolbypath() assumes that the user home directory has the same name as the username.
 * If that is not true, getuserbypath() is called and tries to retrieve the username
 * from the directory owner, checking its validity.
 *
 * @param[in] path   absolute volume path
 * @returns NULL     if no match is found, pointer to username if successful
 */
static char *getuserbypath(const char *path)
{
    EC_INIT;
    struct stat sbuf;
    struct passwd  *pwd;
    char *hdir = NULL;
    LOG(log_debug, logtype_afpd, "getuserbypath(\"%s\")", path);

    /* does folder exists? */
    if (stat(path, &sbuf) != 0) {
        EC_FAIL;
    }

    /* get uid of dir owner */
    if ((pwd = getpwuid(sbuf.st_uid)) == NULL) {
        EC_FAIL;
    }

    /* does user home directory exists? */
    if (stat(pwd->pw_dir, &sbuf) != 0) {
        EC_FAIL;
    }

    /* resolve and remove symlinks */
    if ((hdir = realpath_safe(pwd->pw_dir)) == NULL) {
        EC_FAIL;
    }

    /* handle subdirectories, path = */
    if (strncmp(path, hdir, strlen(hdir)) != 0) {
        EC_FAIL;
    }

    LOG(log_debug, logtype_afpd,
        "getuserbypath: match user: %s, home: %s, realhome: %s",
        pwd->pw_name, pwd->pw_dir, hdir);
EC_CLEANUP:

    if (hdir) {
        free(hdir);
    }

    if (ret != 0) {
        return NULL;
    }

    return pwd->pw_name;
}
/*!
 * @brief Find the volume that holds a path, or create the home volume for it
 *
 * Only the user of an AFP session gets a [Homes] volume from
 * load_afp_conf_vols. The dbd and nad tools find or create one here, by its
 * path. A relative path starts at the current directory. The call strips
 * trailing slashes, and the first volume in list order whose path holds the
 * path matches.
 *
 * The steps follow the numbered code comments:
 * 1. Search the volume list.
 * 2. Require a [Homes] section, which load_afp_conf_vols records.
 * 3. Match the path against the basedir regex.
 * 4. Take the matched part as the base of the home path.
 * 5. Take the next path element as the user name, or the owner of that
 *    directory through getuserbypath for an unknown name.
 * 6. Append the path option of [Homes].
 * 7. Create the volume.
 *
 * Step 5 reads the user name at the match length, counted from the path
 * start, so the regex has to match at the start. The call sets the user name
 * of obj and the groups of the process to the home user. The regex compiles
 * once per process.
 *
 * @param[in,out] obj   AFP object with the parsed afp.conf, receives the user
 *                      name
 * @param[in]     path  absolute or relative path
 * @returns the volume, or NULL on error
 */
struct vol *getvolbypath(AFPObj *obj, const char *path)
{
    EC_INIT;
    static int regexerr = -1;
    static regex_t reg;
    struct vol *vol;
    struct vol *tmp;
    struct passwd *pw;
    char        volname[AFPVOL_U8MNAMELEN + 1];
    char        abspath[MAXPATHLEN + 1];
    char        volpath[MAXPATHLEN + 1];
    char        *realvolpath = NULL;
    char        tmpbuf[MAXPATHLEN + 1];
    const char *secname = NULL;
    const char *basedir = NULL;
    const char *p = NULL;
    const char *subpath = NULL;
    const char *subpathconfig;
    char *user = NULL;
    char *prw;
    regmatch_t match[1];
    LOG(log_debug, logtype_afpd, "getvolbypath(\"%s\")", path);

    if (path[0] != '/') {
        /* relative path, build absolute path */
        EC_NULL_LOG(getcwd(abspath, MAXPATHLEN));
        strlcat(abspath, "/", MAXPATHLEN);
        strlcat(abspath, path, MAXPATHLEN);
        path = abspath;
    } else {
        strlcpy(abspath, path, MAXPATHLEN);
        path = abspath;
    }

    /* path now points to a copy of path in the abspath buffer */
    strip_trailing_slashes(abspath);

    for (tmp = Volumes; tmp; tmp = tmp->v_next) { /* (1) */
        size_t v_path_len = strlen(tmp->v_path);

        if (strncmp(path, tmp->v_path, v_path_len) == 0) {
            if (v_path_len < strlen(path) && path[v_path_len] != '/') {
                LOG(log_debug, logtype_afpd, "getvolbypath: path(\"%s\") != volume(\"%s\")",
                    path, tmp->v_path);
            } else {
                LOG(log_debug, logtype_afpd, "getvolbypath: path(\"%s\") == volume(\"%s\")",
                    path, tmp->v_path);
                vol = tmp;
                goto EC_CLEANUP;
            }
        } else {
            LOG(log_debug, logtype_afpd, "getvolbypath: path(\"%s\") != volume(\"%s\")",
                path, tmp->v_path);
        }
    }

    if (!have_uservol) { /* (2) */
        EC_FAIL_LOG("getvolbypath(\"%s\"): no user home share defined in configuration",
                    path);
    }

    int secnum = iniparser_getnsec(obj->iniconfig);

    for (int i = 0; i < secnum; i++) {
        secname = iniparser_getsecname(obj->iniconfig, i);

        if (STRCMP(secname, ==, INISEC_HOMES)) {
            break;
        }
    }

    if (secname == NULL) {
        EC_FAIL_LOG("getvolbypath(\"%s\"): could not find user home section in configuration",
                    path);
    }

    if (STRCMP(secname, !=, INISEC_HOMES))
        EC_FAIL_LOG("getvolbypath(\"%s\"): could not find user home section in configuration (last section: \"%s\")",
                    path, secname);

    /* (3) */
    EC_NULL_LOG(basedir = getoption_str(obj->iniconfig, INISEC_HOMES,
                                        "basedir regex", NULL, NULL));
    LOG(log_debug, logtype_afpd,
        "getvolbypath: user home section: '%s', basedir: '%s'", secname, basedir);

    if (regexerr != 0 && (regexerr = regcomp(&reg, basedir, REG_EXTENDED)) != 0) {
        char errbuf[1024];
        regerror(regexerr, &reg, errbuf, sizeof(errbuf));
        printf("error: %s\n", errbuf);
        EC_FAIL_LOG("getvolbypath(\"%s\"): bad basedir regex: %s", errbuf);
    }

    if (regexec(&reg, path, 1, match, 0) == REG_NOMATCH) {
        EC_FAIL_LOG("getvolbypath(\"%s\"): path does not match basedir regex \"%s\"",
                    path, basedir);
    }

    if (match[0].rm_eo - match[0].rm_so > MAXPATHLEN) {
        EC_FAIL_LOG("getvolbypath(\"%s\"): path too long", path);
    }

    /* (4) */
    strncpy(tmpbuf, path + match[0].rm_so, match[0].rm_eo - match[0].rm_so);
    tmpbuf[match[0].rm_eo - match[0].rm_so] = 0;
    LOG(log_debug, logtype_afpd,
        "getvolbypath: basedir regex: '%s', basedir match: \"%s\"",
        basedir, tmpbuf);
    strlcat(tmpbuf, "/", MAXPATHLEN);
    /* (5) */
    p = path + match[0].rm_eo - match[0].rm_so;

    while (*p == '/') {
        p++;
    }

    EC_NULL_LOG(user = strdup(p));

    if ((prw = strchr(user, '/'))) {
        *prw++ = 0;
    }

    if (prw != 0) {
        subpath = prw;
    }

    strlcat(tmpbuf, user, MAXPATHLEN);

    if ((pw = getpwnam(user)) == NULL) {
        /* (5b) */
        char *tuser;

        if ((tuser = getuserbypath(tmpbuf)) != NULL) {
            free(user);
            user = strdup(tuser);
        }

        if ((pw = getpwnam(user)) == NULL) {
            EC_FAIL_LOG("unknown user: %s", user);
        }
    }

    strlcpy(obj->username, user, MAXUSERLEN);
    strlcat(tmpbuf, "/", MAXPATHLEN);

    /* (6) */
    if ((subpathconfig = getoption_str(obj->iniconfig, INISEC_HOMES, "path", NULL,
                                       NULL))) {
#if 0

        if (!subpath || strncmp(subpathconfig, subpath, strlen(subpathconfig)) != 0) {
            EC_FAIL;
        }

#endif
        strlcat(tmpbuf, subpathconfig, MAXPATHLEN);
        strlcat(tmpbuf, "/", MAXPATHLEN);
    }

    /* (7) */
    if (volxlate(obj, volpath, sizeof(volpath) - 1, tmpbuf, pw, NULL,
                 NULL) == NULL) {
        EC_FAIL;
    }

    EC_NULL(realvolpath = realpath_safe(volpath));
    EC_NULL(pw = getpwnam(user));
    ret = set_groups(obj, pw);

    if (ret != 0) {
        LOG(log_error, logtype_afpd, "getvolbypath: set_groups: %s", strerror(errno));
        EC_FAIL;
    }

    LOG(log_debug, logtype_afpd,
        "getvolbypath(\"%s\"): user: %s, homedir: %s => realvolpath: \"%s\"",
        path, user, pw->pw_dir, realvolpath);
    /* do variable substitution for volume name */
    p = getoption_str(obj->iniconfig, INISEC_HOMES, "home name", NULL, "$u's home");

    if (strstr(p, "$u") == NULL) {
        p = "$u's home";
    }

    strlcpy(tmpbuf, p, AFPVOL_U8MNAMELEN);
    EC_NULL_LOG(volxlate(obj, volname, sizeof(volname) - 1, tmpbuf, pw, realvolpath,
                         NULL));
    const char  *preset, *default_preset;
    default_preset = getoption_str(obj->iniconfig, INISEC_GLOBAL, "vol preset",
                                   NULL, NULL);
    preset = getoption_str(obj->iniconfig, INISEC_HOMES, "vol preset", NULL, NULL);
    vol = creatvol(obj, pw, INISEC_HOMES, volname, realvolpath,
                   preset ? preset : default_preset ? default_preset : NULL,
                   false);
EC_CLEANUP:

    if (user) {
        free(user);
    }

    if (realvolpath) {
        free(realvolpath);
    }

    if (ret != 0) {
        vol = NULL;
    }

    return vol;
}

/*!
 * @brief Find the first volume whose section name is a prefix of name
 *
 * The comparison stops at the length of the section name, so a section named
 * "Data" also matches "Data2".
 *
 * @param[in] name  section name to look for
 * @returns the volume, or NULL without a match
 */
struct vol *getvolbyname(const char *name)
{
    struct vol *vol = NULL;
    struct vol *tmp;

    for (tmp = Volumes; tmp; tmp = tmp->v_next) {
        if (strncmp(name, tmp->v_configname, strlen(tmp->v_configname)) == 0) {
            vol = tmp;
            break;
        }
    }

    return vol;
}

/*!
 * @brief Tell whether a directory is the path of a volume that afp.conf names
 *
 * A single-user server makes its [Global] vol dbpath owner-only, which would
 * close such a share to everyone else. The call logs an error when the
 * directory is a volume path. The [Homes] section and volume paths that do
 * not exist do not count.
 *
 * @param[in] obj     AFP object with the parsed afp.conf
 * @param[in] dbpath  directory to check
 * @param[in] pwd     user entry for the variables in the volume paths
 * @returns true when the directory is the path of a volume
 */
static bool dbpath_is_volume_root(AFPObj *obj, const char *dbpath,
                                  const struct passwd *pwd)
{
    char volpath[MAXPATHLEN + 1];
    char *dbreal;
    bool found = false;
    int nsec = iniparser_getnsec(obj->iniconfig);

    if (access(dbpath, F_OK) != 0 || (dbreal = realpath_safe(dbpath)) == NULL) {
        return false;
    }

    for (int i = 0; i < nsec && !found; i++) {
        const char *secname = iniparser_getsecname(obj->iniconfig, i);
        const char *val = getoption_str(obj->iniconfig, secname, "path", NULL,
                                        NULL);
        char *volreal;

        if (val == NULL || strcasecmp(secname, INISEC_HOMES) == 0
                || volxlate(obj, volpath, MAXPATHLEN, val, pwd, NULL,
                            NULL) == NULL
                || access(volpath, F_OK) != 0
                || (volreal = realpath_safe(volpath)) == NULL) {
            continue;
        }

        if (strcmp(volreal, dbreal) == 0) {
            LOG(log_error, logtype_afpd,
                "single-user mode requires a [Global] 'vol dbpath' that is not "
                "a volume's directory: %s is the path of volume [%s]", dbpath,
                secname);
            found = true;
        }

        free(volreal);
    }

    free(dbreal);
    return found;
}

/*!
 * @brief Keep the signature and volume uuid files in the user's state
 *
 * A single-user server cannot write the system state directory, so its
 * afp_signature.conf and afp_voluuid.conf live in the [Global] vol dbpath
 * directory, which the server creates or makes mode 0700. Every other
 * process takes the same paths when that directory is a user's owner-only
 * directory and the caller is root or that user: the serving user's nad,
 * which carries no --single-user flag, writes the signature, and root's nad and
 * dbd only read it; a root service keeps the built-in paths. A variable cannot
 * expand at parse time, before the session's user and host name are known.
 *
 * @param obj         the object being configured; its options take the paths
 * @param singleuser  the server's flag: the directory is required, created
 *                    when absent and tightened when wider than 0700
 * @returns 0, with both paths set when the directory qualifies;
 *          -1 (logged) when a single-user server has no usable directory
 */
static int user_state_paths(AFPObj *obj, bool singleuser)
{
    struct afp_options *options = &obj->options;
    const struct passwd *pwd;
    const char *val;
    char dbpath[MAXPATHLEN + 1];
    char file[MAXPATHLEN + 1];
    struct stat st;
    val = getoption_str(obj->iniconfig, INISEC_GLOBAL, "vol dbpath", NULL, NULL);

    if (val == NULL || val[0] == '\0') {
        if (!singleuser) {
            return 0;
        }

        LOG(log_error, logtype_afpd,
            "single-user mode requires a [Global] 'vol dbpath' the calling "
            "user owns: the server signature is kept there");
        return -1;
    }

    if (strchr(val, '$') != NULL) {
        if (!singleuser) {
            return 0;
        }

        LOG(log_error, logtype_afpd,
            "single-user mode requires a [Global] 'vol dbpath' that must not use "
            "variables: %s", val);
        return -1;
    }

    if ((pwd = getpwuid(getuid())) == NULL) {
        if (!singleuser) {
            return 0;
        }

        LOG(log_error, logtype_afpd, "getpwuid(%ju): %s", (uintmax_t)getuid(),
            strerror(errno));
        return -1;
    }

    if (volxlate(obj, dbpath, MAXPATHLEN, val, pwd, NULL, NULL) == NULL) {
        if (!singleuser) {
            return 0;
        }

        LOG(log_error, logtype_afpd, "cannot expand 'vol dbpath' %s", val);
        return -1;
    }

    strip_trailing_slashes(dbpath);

    if (singleuser && dbpath_is_volume_root(obj, dbpath, pwd)) {
        return -1;
    }

    if (lstat(dbpath, &st) == 0) {
        if (!singleuser) {
            if (!S_ISDIR(st.st_mode) || st.st_uid == 0 || (st.st_mode & 077) != 0
                    || (getuid() != 0 && st.st_uid != getuid())) {
                return 0;
            }

            if (getuid() == 0) {
                options->flags |= OPTION_USER_STATE;
            }
        } else if (!S_ISDIR(st.st_mode) || st.st_uid != getuid()) {
            LOG(log_error, logtype_afpd,
                "single-user mode requires 'vol dbpath' %s to be a directory owned by "
                "the calling user, not a symbolic link", dbpath);
            return -1;
        } else if ((st.st_mode & 077) != 0 && chmod(dbpath, 0700) != 0) {
            LOG(log_error, logtype_afpd,
                "cannot make 'vol dbpath' %s owner-only: %s", dbpath, strerror(errno));
            return -1;
        }
    } else if (!singleuser) {
        return 0;
    } else if (errno != ENOENT || mkdir(dbpath, 0700) != 0) {
        LOG(log_error, logtype_afpd, "cannot use 'vol dbpath' %s: %s", dbpath,
            strerror(errno));
        return -1;
    }

    if (snprintf(file, sizeof(file), "%s/afp_signature.conf",
                 dbpath) >= (int)sizeof(file)) {
        return -1;
    }

    free(options->sigconffile);

    if ((options->sigconffile = strdup(file)) == NULL) {
        return -1;
    }

    if (snprintf(file, sizeof(file), "%s/afp_voluuid.conf",
                 dbpath) >= (int)sizeof(file)) {
        return -1;
    }

    free(options->uuidconf);

    if ((options->uuidconf = strdup(file)) == NULL) {
        return -1;
    }

    return 0;
}

/*!
 * @brief Round size up to a power of two, as the kernel sizes a pipe
 *
 * The result is at least SPLICE_SIZE_MIN, and a rounded size logs a note.
 *
 * @param[in] size  splice size from afp.conf
 * @returns the rounded size
 */
static int splice_size_round(int size)
{
    int pow2 = SPLICE_SIZE_MIN;

    while (pow2 < size) {
        pow2 *= 2;
    }

    if (pow2 != size) {
        LOG(log_note, logtype_afpd, "splice size %d rounded up to %d", size,
            pow2);
    }

    return pow2;
}

#define MAXVAL 1024
/*!
 * @brief Read afp.conf into the options of an AFP object
 *
 * The call loads afp.conf from the command line path or the default
 * path, and keeps the parsed file in iniconfig of the object. It sets up
 * logging first, then reads the Global options, the charsets, and the
 * extension map. Last it bounds the timing and buffer values.
 *
 * @param[in,out] AFPObj       AFP object to configure
 * @param[in]     processname  name for log lines, or NULL to keep the current
 *                             one
 * @returns 0, or -1 when afp.conf cannot load, a single-user server has no
 *          usable vol dbpath, an allocation fails, gethostname fails, or the
 *          Kerberos keytab environment variable cannot be set
 */
int afp_config_parse(AFPObj *AFPObj, char *processname)
{
    EC_INIT;
    dictionary *config;
    struct afp_options *options = &AFPObj->options;
    int c _U_;
    char *p = NULL;
    char *q = NULL;
    char *r = NULL;
    char val[MAXVAL];

    if (processname != NULL) {
        set_processname(processname);
    }

    AFPObj->afp_version = 11;
    EC_NULL_LOG(options->configfile = AFPObj->cmdlineconfigfile ?
                                      strdup(AFPObj->cmdlineconfigfile) :
                                      strdup(_PATH_CONFDIR "afp.conf"));
    options->sigconffile = strdup(_PATH_STATEDIR "afp_signature.conf");
    options->uuidconf    = strdup(_PATH_STATEDIR "afp_voluuid.conf");
    options->flags       = OPTION_UUID | AFPObj->cmdlineflags;
    options->afpstats_group = false;
    options->afpstats_gid = 0;
    config = iniparser_load(AFPObj->options.configfile);

    if (config == NULL) {
        return -1;
    }

    AFPObj->iniconfig = config;
    /* [Global] */
    options->logconfig = getoption_strdup(config, INISEC_GLOBAL, "log level", NULL,
                                          "default:note");
    options->logfile = getoption_strdup(config, INISEC_GLOBAL, "log file", NULL,
                                        NULL);
    options->log_us_timestamp = getoption_bool(config, INISEC_GLOBAL,
                                               "log microseconds", NULL, 1);
    setuplog(options->logconfig, options->logfile, options->log_us_timestamp);

    /* "server options" boolean options */
    if (!getoption_bool(config, INISEC_GLOBAL, "zeroconf", NULL, 1)) {
        options->flags |= OPTION_NOZEROCONF;
    }

    if (getoption_bool(config, INISEC_GLOBAL, "advertise ssh", NULL, 0)) {
        options->flags |= OPTION_ANNOUNCESSH;
    }

    if (!getoption_bool(config, INISEC_GLOBAL, "client polling", NULL, 0)) {
        options->flags |= OPTION_SERVERNOTIF;
    }

    if (!getoption_bool(config, INISEC_GLOBAL, "use sendfile", NULL, 1)) {
        options->flags |= OPTION_NOSENDFILE;
    }

    if (getoption_bool(config, INISEC_GLOBAL, "recvfile", NULL, 0)) {
#ifdef WITH_RECVFILE
        options->flags |= OPTION_RECVFILE;
#else
        LOG(log_warning, logtype_afpd,
            "recvfile: splice() is not available, ignoring it");
#endif
    }

    if (getoption_bool(config, INISEC_GLOBAL, "solaris share reservations", NULL,
                       1)) {
        options->flags |= OPTION_SHARE_RESERV;
    }

    if (getoption_bool(config, INISEC_GLOBAL, "afpstats", NULL, 0)) {
        options->flags |= OPTION_AFPSTATS;
    }

    if ((p = getoption_strdup(config, INISEC_GLOBAL, "afpstats group", NULL,
                              NULL))) {
        struct group *gr = getgrnam(p);

        if (gr != NULL) {
            options->afpstats_gid = gr->gr_gid;
            options->afpstats_group = true;
        } else {
            LOG(log_warning, logtype_afpd,
                "Unknown afpstats group '%s'", p);
        }

        free(p);
    }

    /* creatvol() refuses every shared volume without it; root's group, which
     * a session may not hold, is none */
    const struct group *sessions = getgrnam(NETATALK_GROUP);
    options->netatalk_gid = sessions != NULL && sessions->gr_gid != 0
                            ? sessions->gr_gid : (gid_t) -1;
    /* "strict locking" (canonical) with "afp read locks" as deprecated
     * alias.  Invalid canonical values count as unset, so a valid alias can
     * still backfill them. */
    {
        bool alias_used;
        char *strict_locking_value = getoption_strdup_alias(
                                         config, INISEC_GLOBAL, "strict locking", "afp read locks", NULL,
                                         NULL,
                                         "Using deprecated 'afp read locks' option, please update to 'strict locking'",
                                         &alias_used);
        int strict_locking = conf_parse_bool(alias_used ? "afp read locks"
                                             : "strict locking",
                                             strict_locking_value);

        if (strict_locking == -1 && !alias_used) {
            strict_locking = conf_parse_bool("afp read locks",
                                             getoption_str(config, INISEC_GLOBAL,
                                                           "afp read locks", NULL,
                                                           NULL));
        }

        free(strict_locking_value);

        if (strict_locking == 1) {
            options->flags |= OPTION_STRICT_LOCKING;
        }

        /* Explicit = parsed to a valid value from either key; invalid
         * values were ignored above and do not count.  creatvol()'s
         * multi protocol defaults apply only when unset. */
        options->strict_locking_explicit = (strict_locking != -1);
    }

    if (getoption_bool(config, INISEC_GLOBAL, "spotlight", NULL, 1)) {
        options->flags |= OPTION_SPOTLIGHT_VOL;
    }

    if (getoption_bool(config, INISEC_GLOBAL, "veto message", NULL, 0)) {
        options->flags |= OPTION_VETOMSG;
    }

    if (!getoption_bool(config, INISEC_GLOBAL, "save password", NULL, 1)) {
        options->passwdbits |= PASSWD_NOSAVE;
    }

    if (getoption_bool(config, INISEC_GLOBAL, "set password", NULL, 0)) {
        options->passwdbits |= PASSWD_SET;
    }

    if (getoption_bool(config, INISEC_GLOBAL, "spotlight expr", NULL, 1)) {
        options->flags |= OPTION_SPOTLIGHT_EXPR;
    }

    if (getoption_bool(config, INISEC_GLOBAL, "valid shellcheck", NULL, 1)) {
        options->flags |= OPTION_VALID_SHELLCHECK;
    }

    /* figure out options w values */
    options->loginmesg      = getoption_strdup(config, INISEC_GLOBAL,
                                               "login message",  NULL, NULL);
    options->guest          = getoption_strdup(config, INISEC_GLOBAL,
                                               "guest account",  NULL, "nobody");
    options->extmapfile     = getoption_strdup(config, INISEC_GLOBAL, "extmap file",
                                               NULL, _PATH_CONFDIR "extmap.conf");
    options->srpverifierpath = getoption_strdup_alias(
                                   config, INISEC_GLOBAL, "srp verifier path", "srp passwd file", NULL,
                                   _PATH_AFPSRPVERIFIERPATH,
                                   "Using deprecated 'srp passwd file' option; its value is now a verifier directory. If it names a legacy flat file, stop afpd and run 'afppasswd -m', then use 'srp verifier path'",
                                   NULL);

    /* the UAM opens the store O_NOFOLLOW and the controller lstat()s it; a
     * trailing slash would make both follow a final symbolic link */
    if (options->srpverifierpath != NULL) {
        strip_trailing_slashes(options->srpverifierpath);
    }

    options->uampath        = getoption_strdup(config, INISEC_GLOBAL, "uam path",
                                               NULL, _PATH_AFPDUAMPATH);
    options->uamlist        = getoption_strdup(config, INISEC_GLOBAL, "uam list",
                                               NULL, "uams_dhx2.so");
    options->port           = getoption_strdup(config, INISEC_GLOBAL, "afp port",
                                               NULL, "548");
    options->signatureopt   = getoption_strdup(config, INISEC_GLOBAL, "signature",
                                               NULL, "");
    EC_NEG1(user_state_paths(AFPObj, (options->flags & OPTION_SINGLEUSER) != 0));
    options->k5service      = getoption_strdup(config, INISEC_GLOBAL, "k5 service",
                                               NULL, NULL);
    options->k5realm        = getoption_strdup(config, INISEC_GLOBAL, "k5 realm",
                                               NULL, NULL);
    options->listen         = getoption_strdup(config, INISEC_GLOBAL, "afp listen",
                                               NULL, NULL);
    options->interfaces     = getoption_strdup(config, INISEC_GLOBAL,
                                               "afp interfaces", NULL, NULL);
    options->ntdomain       = getoption_strdup(config, INISEC_GLOBAL, "nt domain",
                                               NULL, NULL);
    options->addomain       = getoption_strdup(config, INISEC_GLOBAL, "ad domain",
                                               NULL, NULL);
    options->ntseparator    = getoption_strdup(config, INISEC_GLOBAL,
                                               "nt separator",   NULL, NULL);
    options->legacyicon     = getoption_strdup(config, INISEC_GLOBAL, "legacy icon",
                                               NULL, "");
    options->mimicmodel     = getoption_strdup(config, INISEC_GLOBAL, "mimic model",
                                               NULL, NULL);
    options->servername     = getoption_strdup(config, INISEC_GLOBAL, "server name",
                                               NULL, NULL);

    if (options->servername == NULL) {
        options->servername = getoption_strdup(config, INISEC_GLOBAL, "zeroconf name",
                                               NULL, NULL);

        if (options->servername != NULL) {
            LOG(log_warning, logtype_afpd,
                "Using deprecated 'zeroconf name' option, please update to 'server name'");
        }
    }

    options->ignored_attr   = getoption_strdup(config, INISEC_GLOBAL,
                                               "ignored attributes", NULL, NULL);
    options->cnid_mysql_host = getoption_strdup(config, INISEC_GLOBAL,
                                                "cnid mysql host", NULL, NULL);
    options->cnid_mysql_user = getoption_strdup(config, INISEC_GLOBAL,
                                                "cnid mysql user", NULL, NULL);
    options->cnid_mysql_pw  = getoption_strdup(config, INISEC_GLOBAL,
                                               "cnid mysql pw", NULL, NULL);
    options->cnid_mysql_db  = getoption_strdup(config, INISEC_GLOBAL,
                                               "cnid mysql db",  NULL, NULL);
    static const struct retired_option {
        const char *name;
        const char *status;
    } retired_options[] = {
        {"admin group", "deprecated"},
        {"close vol", "deprecated"},
        {"cnid listen", "removed"},
        {"cnid server", "removed"},
        {"force xattr with sticky bit", "deprecated"},
        {"passwd file", "deprecated"},
        {"vol dbnest", "removed"},
        {NULL, NULL}
    };
    /* afpd parses the file once more for its AppleTalk listener */
    int nsec = AFPObj->proto == AFPPROTO_ASP ? 0 : iniparser_getnsec(config);

    for (int i = 0; i < nsec; i++) {
        const char *secname = iniparser_getsecname(config, i);

        for (const struct retired_option *opt = retired_options; opt->name;
                opt++) {
            const char *setting = getoption_str(config, secname, opt->name,
                                                NULL, NULL);

            if (setting && setting[0] != '\0') {
                LOG(log_warning, logtype_afpd,
                    "Ignoring %s option '%s' in section [%s]", opt->status,
                    opt->name, secname);
            }
        }
    }

    options->connections    = getoption_int(config, INISEC_GLOBAL,
                                            "max connections", NULL, 200);
    options->passwdminlen   = (unsigned char) getoption_int(config, INISEC_GLOBAL,
                                                            "passwd minlen", NULL, 0);
    options->tickleval      = getoption_int(config, INISEC_GLOBAL, "tickleval",
                                            NULL, 30);
    options->timeout        = getoption_int(config, INISEC_GLOBAL, "timeout",
                                            NULL, 4);
    options->dsireadbuf     = getoption_int(config, INISEC_GLOBAL, "dsireadbuf",
                                            NULL, 32);
    options->server_quantum = getoption_uint32_strict(config, INISEC_GLOBAL,
                                                      "server quantum", NULL,
                                                      DSI_SERVQUANT_MIN, UINT32_MAX,
                                                      DSI_SERVQUANT_DEF);

    if (options->server_quantum > DSI_SERVQUANT_MAX) {
        LOG(log_warning, logtype_afpd,
            "Config: server quantum %u exceeds maximum, using %u",
            options->server_quantum, DSI_SERVQUANT_MAX);
        options->server_quantum = DSI_SERVQUANT_MAX;
    }

    options->volnamelen     = getoption_int(config, INISEC_GLOBAL, "volnamelen",
                                            NULL, 80);
    options->dircachesize   = getoption_int(config, INISEC_GLOBAL, "dircache size",
                                            NULL, -1);

    if (options->dircachesize == -1) {
        options->dircachesize = getoption_int(config, INISEC_GLOBAL, "dircachesize",
                                              NULL, -1);

        if (options->dircachesize == -1) {
            options->dircachesize = DEFAULT_DIRCACHE_SIZE;
        } else {
            LOG(log_warning, logtype_afpd,
                "Using deprecated 'dircachesize' option, please update to 'dircache size'");
        }
    }

    /* Parse dircache mode: "lru" (0) or "arc" (1) */
    {
        const char *mode_str = getoption_str(config, INISEC_GLOBAL, "dircache mode",
                                             NULL, NULL);

        if (mode_str) {
            if (strcasecmp(mode_str, "arc") == 0) {
                options->dircache_mode = 1;
            } else if (strcasecmp(mode_str, "lru") == 0) {
                options->dircache_mode = 0;
            } else {
                LOG(log_warning, logtype_afpd,
                    "Invalid dircache mode '%s', using default (arc)", mode_str);
                options->dircache_mode = 1;
            }
        } else {
            options->dircache_mode = 1;  /* Default to ARC */
        }
    }
    /* Parse dircache validation parameter.  Bounded here so every reader
     * can use the value as-is; safe_atoi() warns and returns the default
     * for an unparsable or out-of-range one. */
    options->dircache_validation_freq =
        safe_atoi(INIPARSER_GETSTR(config, INISEC_GLOBAL,
                                   "dircache validation freq", NULL),
                  "dircache validation freq",
                  DIRCACHE_VALIDATION_FREQ_MIN, DIRCACHE_VALIDATION_FREQ_MAX,
                  DEFAULT_DIRCACHE_VALIDATION_FREQ);
    /* multi protocol adjusts defaults only: record whether the operator
     * set a usable value */
    options->dircache_validation_freq_explicit =
        conf_int_key_usable(config, "dircache validation freq",
                            DIRCACHE_VALIDATION_FREQ_MIN,
                            DIRCACHE_VALIDATION_FREQ_MAX);
    /* Tier 2: Resource Fork data cache configuration.
     * Hard caps defined in globals.h: RFORK_BUDGET_MAX_KB, RFORK_ENTRY_MAX_KB.
     * On 32-bit platforms, clamp to SIZE_MAX / 1024 to prevent overflow
     * when converting KB to bytes in dircache_init(). */
    options->dircache_rfork_budget = getoption_int(config, INISEC_GLOBAL,
                                                   "dircache rfork budget", NULL, 32768);
    /* multi protocol adjusts defaults only: record whether the key was set */
    options->dircache_rfork_budget_explicit =
        conf_key_present(config, "dircache rfork budget");

    if (options->dircache_rfork_budget < 0) {
        options->dircache_rfork_budget = 0;
    }

    if (options->dircache_rfork_budget > RFORK_BUDGET_MAX_KB) {
        options->dircache_rfork_budget = RFORK_BUDGET_MAX_KB;
    }

#if SIZE_MAX < UINT64_MAX

    if (options->dircache_rfork_budget > (int)(SIZE_MAX / 1024)) {
        LOG(log_info, logtype_afpd,
            "afp_config_parse: rfork budget clamped from %d KB to %d KB "
            "(32-bit platform)",
            options->dircache_rfork_budget, (int)(SIZE_MAX / 1024));
        options->dircache_rfork_budget = (int)(SIZE_MAX / 1024);
    }

#endif
    options->dircache_rfork_maxentry = getoption_int(config, INISEC_GLOBAL,
                                                     "dircache rfork maxsize", NULL, 1024);

    if (options->dircache_rfork_maxentry < 0) {
        options->dircache_rfork_maxentry = 0;
    }

    if (options->dircache_rfork_maxentry > RFORK_ENTRY_MAX_KB) {
        options->dircache_rfork_maxentry = RFORK_ENTRY_MAX_KB;
    }

    options->tcp_sndbuf     = getoption_int(config, INISEC_GLOBAL, "tcpsndbuf",
                                            NULL, 0);
    options->tcp_rcvbuf     = getoption_int(config, INISEC_GLOBAL, "tcprcvbuf",
                                            NULL, 0);
#ifdef WITH_FCE
    options->fce_fmodwait   = getoption_int(config, INISEC_GLOBAL, "fce holdfmod",
                                            NULL, 60);
    options->fce_sendwait   = getoption_int(config, INISEC_GLOBAL, "fce sendwait",
                                            NULL, 0);
    options->fce_version =
        (int)getoption_uint32_strict(config, INISEC_GLOBAL, "fce version",
                                     NULL, 1, 2, 1);
    options->fce_ign_names =
        getoption_strdup(config, INISEC_GLOBAL, "fce ignore names", NULL,
                         ".DS_Store");
    options->fce_ign_directories =
        getoption_strdup(config, INISEC_GLOBAL, "fce ignore directories",
                         NULL, NULL);
    options->fce_notify_script =
        getoption_strdup(config, INISEC_GLOBAL, "fce notify script", NULL,
                         NULL);
#endif /* WITH_FCE */
    options->sleep          = getoption_int(config, INISEC_GLOBAL, "sleep time",
                                            NULL, 10);
    options->disconnected   = getoption_int(config, INISEC_GLOBAL,
                                            "disconnect time", NULL, 24);
    options->splice_size =
        safe_atoi(INIPARSER_GETSTR(config, INISEC_GLOBAL, "splice size", NULL),
                  "splice size", SPLICE_SIZE_MIN, SPLICE_SIZE_MAX,
                  DEFAULT_SPLICE_SIZE);
    options->splice_size = splice_size_round(options->splice_size);
    /* "spotlight results limit" (canonical) with "sparql results limit" as
     * deprecated alias.  Only the key actually in force is parsed:
     * evaluating both would report a stale alias as invalid even when the
     * canonical key decides the value. */
    {
        const char *raw_alias = INIPARSER_GETSTR(config, INISEC_GLOBAL,
                                                 "sparql results limit", NULL);
        const char *raw_canon = INIPARSER_GETSTR(config, INISEC_GLOBAL,
                                                 "spotlight results limit", NULL);
        const char *key = (raw_canon && *raw_canon)
                          ? "spotlight results limit"
                          : ((raw_alias
                              && *raw_alias) ? "sparql results limit" : NULL);

        if (raw_alias && *raw_alias) {
            LOG(log_warning, logtype_afpd,
                "Using deprecated 'sparql results limit' option, please update to 'spotlight results limit'");
        }

        /* getoption_uint32_strict() rejects negatives and out-of-range
         * values rather than wrapping them into a huge unsigned limit */
        options->spotlight_results_limit = key == NULL
                                           ? SPOTLIGHT_RESULTS_LIMIT_DEFAULT
                                           : getoption_uint32_strict(config, INISEC_GLOBAL, key,
                                               NULL, 0, SPOTLIGHT_RESULTS_LIMIT_MAX,
                                               SPOTLIGHT_RESULTS_LIMIT_DEFAULT);

        /* 0 stays unlimited; a nonzero limit is at least cnid_find()'s minimum */
        if (options->spotlight_results_limit > 0
                && options->spotlight_results_limit
                < SPOTLIGHT_RESULTS_LIMIT_MIN) {
            LOG(log_note, logtype_afpd,
                "'spotlight results limit' %" PRIu64 " raised to the minimum %d",
                options->spotlight_results_limit,
                SPOTLIGHT_RESULTS_LIMIT_MIN);
            options->spotlight_results_limit = SPOTLIGHT_RESULTS_LIMIT_MIN;
        }
    }
    p = getoption_strdup(config, INISEC_GLOBAL, "map acls", NULL, "rights");

    if (STRCMP(p, ==, "rights")) {
        options->flags |= OPTION_ACL2MACCESS;
    } else if (STRCMP(p, ==, "mode")) {
        options->flags |= OPTION_ACL2MODE | OPTION_ACL2MACCESS;
    } else {
        if (STRCMP(p, !=, "none")) {
            LOG(log_error, logtype_afpd,
                "bad ACL mapping option: %s, defaulting to 'rights'", p);
            options->flags |= OPTION_ACL2MACCESS;
        }
    }

    if (p) {
        free(p);
    }

#ifndef NO_DDP

    if (getoption_bool(config, INISEC_GLOBAL, "appletalk", NULL, 0)) {
        options->flags |= OPTION_DDP;
    }

    if ((p = getoption_strdup(config, INISEC_GLOBAL, "ddp address", NULL, NULL))) {
        atalk_aton(p, &options->ddpaddr);
        free(p);
    }

    if ((p = getoption_strdup(config, INISEC_GLOBAL, "ddp zone", NULL, NULL))) {
        if (strlen(p) <= 32) {
            options->zone = strdup(p);

            if (options->zone == NULL) {
                free(p);
                EC_FAIL;
            }
        }

        free(p);
    }

#endif

    if ((p = getoption_strdup(config, INISEC_GLOBAL, "hostname", NULL, NULL))) {
        options->hostname = strdup(p);

        if (options->hostname == NULL) {
            free(p);
            EC_FAIL;
        }

        free(p);
    } else {
        if (gethostname(val, sizeof(val)) < 0) {
            perror("gethostname");
            EC_FAIL;
        }

        if ((q = strchr(val, '.'))) {
            *q = '\0';
        }

        options->hostname = strdup(val);
    }

    /* every process, tools included, derives the same UUIDs from the signature
     * while the host name stays; the UUID file's lines come first */
    signature_kept = options->hostname != NULL && set_signature(options);
    uuid_file_load(AFPObj);
    const char *keytab = getoption_str(config, INISEC_GLOBAL, "k5 keytab", NULL,
                                       NULL);

    if (keytab) {
        /* Preserve the public options field and its assignment format. */
        size_t ktlen = sizeof("KRB5_KTNAME=") + strlen(keytab);
        EC_NULL_LOG(options->k5keytab = malloc(ktlen));
        snprintf(options->k5keytab, ktlen, "KRB5_KTNAME=%s", keytab);
        /* Kerberos and GSS-API use the default keytab. setenv() copies the
         * value so it remains valid after afp_config_free(). */
        EC_ZERO_LOG(setenv("KRB5_KTNAME", keytab, 1));
    }

    if ((p = getoption_strdup(config, INISEC_GLOBAL, "force user", NULL, NULL))) {
        struct passwd *pw = getpwnam(p);

        /* no session runs as root */
        if (pw != NULL && pw->pw_uid == 0) {
            if (AFPObj->proto != AFPPROTO_ASP) {
                LOG(log_warning, logtype_afpd,
                    "afp.conf: 'force user = %s' names root; ignored", p);
            }
        } else if (pw != NULL) {
            options->force_uid = pw->pw_uid;
            options->force_user = true;

            /* a change would be the forced account's */
            if (options->passwdbits & PASSWD_SET) {
                if (AFPObj->proto != AFPPROTO_ASP) {
                    LOG(log_warning, logtype_afpd,
                        "afp.conf: 'set password' does not apply with 'force "
                        "user'; ignored");
                }

                options->passwdbits &= ~PASSWD_SET;
            }
        }

        free(p);
    }

    if ((p = getoption_strdup(config, INISEC_GLOBAL, "force group", NULL, NULL))) {
        const struct group *gr = getgrnam(p);

        /* the session and its hooks run with the force group */
        if (gr != NULL && (gr->gr_gid == 0
                           || gr->gr_gid == options->netatalk_gid)) {
            if (AFPObj->proto != AFPPROTO_ASP) {
                LOG(log_warning, logtype_afpd,
                    "afp.conf: 'force group = %s' names %s; ignored", p,
                    gr->gr_gid == 0 ? "root's group" : "the sessions' group");
            }
        } else if (gr != NULL) {
            options->force_gid = gr->gr_gid;
            options->force_group = true;
        }

        free(p);
    }

    if ((q = getoption_strdup(config, INISEC_GLOBAL, "fqdn", NULL, NULL))) {
        /* do a little checking for the domain name. */
        r = strchr(q, ':');

        if (r) {
            *r = '\0';
        }

        struct addrinfo hints;

        struct addrinfo *result;
        memset(&hints, 0, sizeof(hints));
        /* Allow IPv4 or IPv6 */
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_CANONNAME;

        if (getaddrinfo(q, NULL, &hints, &result) == 0) {
            if (r) {
                *r = ':';
            }

            options->fqdn = strdup(q);
            freeaddrinfo(result);
        } else {
            LOG(log_error, logtype_afpd, "error parsing -fqdn, getaddrinfo failed for: %s",
                q);
        }

        free(q);
    }

    /* Charset Options */

    /* unix charset is in [G] only */
    if (!(p = getoption_strdup(config, INISEC_GLOBAL, "unix charset", NULL,
                               NULL))) {
        options->unixcodepage = strdup("UTF8");
        set_charset_name(CH_UNIX, "UTF8");
    } else {
        const char *charset;

        if (strcasecmp(p, "LOCALE") == 0) {
#if defined(CODESET)
            setlocale(LC_ALL, "");
            charset = nl_langinfo(CODESET);
            LOG(log_debug, logtype_afpd, "Locale charset is '%s'", p);
#else /* system doesn't have LOCALE support */
            LOG(log_warning, logtype_afpd, "system doesn't have LOCALE support");
            charset = "UTF8";
#endif
        } else if (strcasecmp(p, "UTF-8") == 0) {
            charset = "UTF8";
        } else {
            charset = p;
        }

        options->unixcodepage = strdup(charset);
        set_charset_name(CH_UNIX, charset);
        free(p);
    }

    options->unixcharset = CH_UNIX;
    LOG(log_debug, logtype_afpd, "Global unix charset is %s",
        options->unixcodepage);

    /* vol charset is in [G] and [V] */
    if (!(p = getoption_strdup(config, INISEC_GLOBAL, "vol charset", NULL, NULL))) {
        options->volcodepage = strdup(options->unixcodepage);
    } else {
        const char *charset;

        if (strcasecmp(p, "UTF-8") == 0) {
            charset = "UTF8";
        } else {
            charset = p;
        }

        options->volcodepage = strdup(charset);
        free(p);
    }

    LOG(log_debug, logtype_afpd, "Global vol charset is %s", options->volcodepage);

    /* mac charset is in [G] and [V] */
    if (!(p = getoption_strdup(config, INISEC_GLOBAL, "mac charset", NULL, NULL))) {
        options->maccodepage = strdup("MAC_ROMAN");
        set_charset_name(CH_MAC, "MAC_ROMAN");
    } else {
        if (strncasecmp(p, "MAC", 3) != 0
                && strcasecmp(p, "UTF8-MAC") != 0) {
            LOG(log_warning, logtype_afpd, "'%s' is not a valid Mac charset", p);
        }

        options->maccodepage = strdup(p);
        set_charset_name(CH_MAC, p);
        free(p);
    }

    options->maccharset = CH_MAC;
    LOG(log_debug, logtype_afpd, "Global mac charset is %s", options->maccodepage);

    if (readextmap(options->extmapfile) != 0) {
        LOG(log_error, logtype_afpd,
            "Couldn't load extension -> type/creator mappings file \"%s\"",
            options->extmapfile);
    }

    /* Check for sane values */
    if (options->tickleval <= 0) {
        options->tickleval = 30;
    }

    options->disconnected *= 3600 / options->tickleval;
    options->sleep *= 3600 / options->tickleval;

    if (options->timeout <= 0) {
        options->timeout = 4;
    }

    if (options->sleep <= 4) {
        options->disconnected = options->sleep = 4;
    }

    if (options->dsireadbuf < 6) {
        options->dsireadbuf = 6;
    }

    if (options->dsireadbuf > 1024) {
        LOG(log_warning, logtype_afpd,
            "Config: dsireadbuf %d exceeds maximum, using 1024",
            options->dsireadbuf);
        options->dsireadbuf = 1024;
    }

    {
        int fit = netatalk_readbuf_clamp(options->dsireadbuf,
                                         options->server_quantum,
                                         NETATALK_READBUF_LIMIT);

        if (fit != options->dsireadbuf) {
            LOG(log_warning, logtype_afpd,
                "Config: dsireadbuf %d x server quantum %u exceeds limit, "
                "using dsireadbuf %d",
                options->dsireadbuf, options->server_quantum, fit);
            options->dsireadbuf = fit;
        }

        LOG(log_info, logtype_afpd,
            "DSI read-ahead buffer: %d x %u = %" PRIu64 " bytes per session",
            options->dsireadbuf, options->server_quantum,
            (uint64_t)options->dsireadbuf * options->server_quantum);
    }

    if (options->volnamelen < 8) {
        /* max mangled volname "???#FFFF" */
        options->volnamelen = 8;
    }

    if (options->volnamelen > 255) {
        /* AFP3 spec */
        options->volnamelen = 255;
    }

EC_CLEANUP:
    EC_EXIT;
}

/*!
 * @brief Free the options that afp_config_parse allocated, with the extension
 * map and the parsed afp.conf
 *
 * The call also clears the option flags and the charset names.
 *
 * @param[in,out] obj  AFP object to clear
 */
void afp_config_free(AFPObj *obj)
{
    if (obj->options.configfile) {
        CONFIG_ARG_FREE(obj->options.configfile)
    }

    if (obj->options.sigconffile) {
        CONFIG_ARG_FREE(obj->options.sigconffile)
    }

    if (obj->options.uuidconf) {
        CONFIG_ARG_FREE(obj->options.uuidconf)
    }

    if (obj->options.logconfig) {
        CONFIG_ARG_FREE(obj->options.logconfig)
    }

    if (obj->options.logfile) {
        CONFIG_ARG_FREE(obj->options.logfile)
    }

    if (obj->options.loginmesg) {
        CONFIG_ARG_FREE(obj->options.loginmesg)
    }

#ifdef WITH_FCE

    if (obj->options.fce_ign_names) {
        CONFIG_ARG_FREE(obj->options.fce_ign_names)
    }

    if (obj->options.fce_ign_directories) {
        CONFIG_ARG_FREE(obj->options.fce_ign_directories)
    }

    if (obj->options.fce_notify_script) {
        CONFIG_ARG_FREE(obj->options.fce_notify_script)
    }

#endif /* WITH_FCE */

    if (obj->options.guest) {
        CONFIG_ARG_FREE(obj->options.guest)
    }

    if (obj->options.extmapfile) {
        CONFIG_ARG_FREE(obj->options.extmapfile)
    }

    if (obj->options.srpverifierpath) {
        CONFIG_ARG_FREE(obj->options.srpverifierpath)
    }

    if (obj->options.uampath) {
        CONFIG_ARG_FREE(obj->options.uampath)
    }

    if (obj->options.uamlist) {
        CONFIG_ARG_FREE(obj->options.uamlist)
    }

    if (obj->options.port) {
        CONFIG_ARG_FREE(obj->options.port)
    }

    if (obj->options.signatureopt) {
        CONFIG_ARG_FREE(obj->options.signatureopt)
    }

    if (obj->options.k5service) {
        CONFIG_ARG_FREE(obj->options.k5service)
    }

    if (obj->options.k5realm) {
        CONFIG_ARG_FREE(obj->options.k5realm)
    }

    if (obj->options.k5principal) {
        CONFIG_ARG_FREE(obj->options.k5principal)
    }

    if (obj->options.listen) {
        CONFIG_ARG_FREE(obj->options.listen)
    }

    if (obj->options.interfaces) {
        CONFIG_ARG_FREE(obj->options.interfaces)
    }

    if (obj->options.ntdomain) {
        CONFIG_ARG_FREE(obj->options.ntdomain)
    }

    if (obj->options.addomain) {
        CONFIG_ARG_FREE(obj->options.addomain)
    }

    if (obj->options.ntseparator) {
        CONFIG_ARG_FREE(obj->options.ntseparator)
    }

    if (obj->options.legacyicon) {
        CONFIG_ARG_FREE(obj->options.legacyicon)
    }

    if (obj->options.mimicmodel) {
        CONFIG_ARG_FREE(obj->options.mimicmodel)
    }

    if (obj->options.servername) {
        CONFIG_ARG_FREE(obj->options.servername)
    }

    if (obj->options.hostname) {
        CONFIG_ARG_FREE(obj->options.hostname)
    }

    if (obj->options.k5keytab) {
        CONFIG_ARG_FREE(obj->options.k5keytab)
    }

    if (obj->options.fqdn) {
        CONFIG_ARG_FREE(obj->options.fqdn)
    }

    if (obj->options.ignored_attr) {
        CONFIG_ARG_FREE(obj->options.ignored_attr)
    }

    if (obj->options.unixcodepage) {
        CONFIG_ARG_FREE(obj->options.unixcodepage)
    }

    if (obj->options.maccodepage) {
        CONFIG_ARG_FREE(obj->options.maccodepage)
    }

    if (obj->options.volcodepage) {
        CONFIG_ARG_FREE(obj->options.volcodepage)
    }

#ifndef NO_DDP

    if (obj->options.zone) {
        CONFIG_ARG_FREE(obj->options.zone)
    }

    atalk_aton("0.0", &obj->options.ddpaddr);
#endif
    obj->options.flags = 0;
    obj->options.passwdbits = 0;
    /* Free everything called from afp_config_parse() */
    free_extmap();
    iniparser_freedict(obj->iniconfig);
    free_charset_names();
}
