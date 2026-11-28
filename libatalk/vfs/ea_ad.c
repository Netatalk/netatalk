/*
 * Copyright (C) 2009 Frank Lahm <franklahm@gmail.com>
 * Copyright (C) 2025-2026 Daniel Markstedt <daniel@mindani.net>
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
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <atalk/adouble.h>
#include <atalk/afp.h>
#include <atalk/compat.h>
#include <atalk/ea.h>
#include <atalk/logger.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/vfs.h>
#include <atalk/volume.h>

/*!
 * @file
 *
 * Store Extended Attributes inside .AppleDouble folders as follows:
 *
 * filename "fileWithEAs" with EAs "testEA1" and "testEA2"
 *
 * - create header with with the format struct adouble_ea_ondisk, the file is written to
 *   ".AppleDouble/fileWithEAs::EA"
 * - store EAs in files "fileWithEAs::EA::testEA1" and "fileWithEAs::EA::testEA2"
 */

/*!
 * @brief Mode of the EA header file derived from the file mode
 *
 * Execute bits go away, and the owner always keeps read and write, so a
 * chmod from 0000 still opens and write-locks the header.
 *
 * @param[in] mode  file mode
 * @returns the header file mode
 */
static inline mode_t ea_header_mode(mode_t mode)
{
    /* Same as ad_hf_mode(mode) */
    mode &= ~(S_IXUSR | S_IXGRP | S_IXOTH);
    /* Owner must be able to open, read and w-lock it, in order to chmod from e.g. 0000 -> 0xxxx*/
    mode |= S_IRUSR | S_IWUSR;
    return mode;
}

/*!
 * @brief Mode of an EA data file derived from the file mode
 *
 * Execute bits go away.
 *
 * @param[in] mode  file mode
 * @returns the EA file mode
 */
static inline mode_t ea_mode(mode_t mode)
{
    /* Same as ad_hf_mode(mode) */
    mode &= ~(S_IXUSR | S_IXGRP | S_IXOTH);
    return mode;
}

/*!
 * @brief Convert a Mac name to the volume encoding with hex escapes
 *
 * The result lives in a static buffer that the next call overwrites. An empty
 * name yields ".". It mirrors the desktop.c helper of the same name.
 *
 * @param[in] vol    volume supplying the character sets
 * @param[in] mpath  name in CH_UTF8_MAC, or NULL
 * @returns the converted name in a static buffer, "." for an empty name, or
 *          NULL on failure
 */
static char *mtoupath(const struct vol *vol, const char *mpath)
{
    /* for convert_charset dest_len parameter +2 */
    static char  upath[MAXPATHLEN + 2];
    const char   *m;
    char         *u;
    size_t       inplen;
    size_t       outlen;
    uint16_t     flags = CONV_ESCAPEHEX;

    if (!mpath) {
        return NULL;
    }

    if (*mpath == '\0') {
        return ".";
    }

    m = mpath;
    u = upath;
    inplen = strlen(m);
    outlen = MAXPATHLEN;

    if ((size_t) -1 == (outlen = convert_charset(CH_UTF8_MAC,
                                                 vol->v_volcharset,
                                                 vol->v_maccharset,
                                                 m, inplen, u, outlen, &flags))) {
        return NULL;
    }

    return upath;
}

/*!
 * @brief Reject a missing EA name with a log line that names the calling
 * function
 *
 * @param[in] func       name of the calling function, for the log line
 * @param[in] attruname  EA name to test
 * @returns 1 when attruname is NULL, 0 otherwise
 */
static int ea_attrname_invalid(const char *func, const char *attruname)
{
    if (attruname == NULL) {
        LOG(log_error, logtype_afpd, "%s: missing EA name", func);
        return 1;
    }

    return 0;
}


/*!
 * @brief unpack and verify header file data buffer at ea->ea_data into struct ea
 *
 * @param[in,out] ea      handle to struct ea
 *
 * @returns 0 on success, -1 on error
 *
 * @note Verifies magic and version.
 */
static int unpack_header(struct ea *ea)
{
    int ret = 0;
    unsigned int count = 0;
    uint16_t uint16;
    uint32_t uint32;
    char *buf;
    /* Check magic and version */
    buf = ea->ea_data;
    memcpy(&uint32, buf, sizeof(uint32_t));

    if (uint32 != htonl(EA_MAGIC)) {
        LOG(log_error, logtype_afpd, "unpack_header: wrong magic 0x%08x", uint32);
        ret = -1;
        goto exit;
    }

    buf += 4;
    memcpy(&uint16, buf, sizeof(uint16_t));

    if (uint16 != htons(EA_VERSION)) {
        LOG(log_error, logtype_afpd, "unpack_header: wrong version 0x%04x", uint16);
        ret = -1;
        goto exit;
    }

    buf += 2;
    /* Get EA count */
    memcpy(&uint16, buf, sizeof(uint16_t));
    ea->ea_count = ntohs(uint16);
    LOG(log_debug, logtype_afpd, "unpack_header: number of EAs: %u", ea->ea_count);
    buf += 2;

    if (ea->ea_count == 0) {
        return 0;
    }

    /* Allocate storage for the ea_entries array */
    ea->ea_entries = malloc(sizeof(struct ea_entry) * ea->ea_count);

    if (! ea->ea_entries) {
        LOG(log_error, logtype_afpd, "unpack_header: OOM");
        ret = -1;
        goto exit;
    }

    buf = ea->ea_data + EA_HEADER_SIZE;
    const char *buf_end = ea->ea_data + ea->ea_size;

    while (count < ea->ea_count) {
        if (buf + 5 > buf_end) { /* 4-byte size field + at least null terminator */
            LOG(log_error, logtype_afpd, "unpack_header: EA header overrun at entry %u",
                count);
            ret = -1;
            goto exit;
        }

        memcpy(&uint32, buf, 4); /* EA size */
        buf += 4;
        (*(ea->ea_entries))[count].ea_size = ntohl(uint32);
        (*(ea->ea_entries))[count].ea_name = strndup(buf, buf_end - buf);

        if (!(*(ea->ea_entries))[count].ea_name) {
            LOG(log_error, logtype_afpd, "unpack_header: OOM");
            ret = -1;
            goto exit;
        }

        (*(ea->ea_entries))[count].ea_namelen = strlen((*
                                                        (ea->ea_entries))[count].ea_name);
        buf += (*(ea->ea_entries))[count].ea_namelen + 1;
        LOG(log_maxdebug, logtype_afpd,
            "unpack_header: entry no:%u,\"%s\", size: %u, namelen: %u", count,
            (*(ea->ea_entries))[count].ea_name,
            (*(ea->ea_entries))[count].ea_size,
            (*(ea->ea_entries))[count].ea_namelen);
        count++;
    }

exit:
    return ret;
}

/*!
 * @brief pack everything from struct ea into buffer at ea->ea_data
 *
 * @param[in,out] ea      handle to struct ea
 *
 * @returns 0 on success, -1 on error
 *
 * @note adjust ea->ea_count in case an ea entry deletetion is detected
 */
static int pack_header(struct ea *ea)
{
    unsigned int count = 0, eacount = 0;
    uint16_t uint16;
    uint32_t uint32;
    size_t bufsize = EA_HEADER_SIZE;
    char *buf = ea->ea_data + EA_HEADER_SIZE;
    LOG(log_debug, logtype_afpd, "pack_header('%s'): ea_count: %u, ea_size: %u",
        ea->filename, ea->ea_count, ea->ea_size);

    if (ea->ea_count == 0)
        /* nothing to do, magic, version and count are still valid in buffer */
    {
        return 0;
    }

    while (count < ea->ea_count) { /* the names */
        /* Check if its a deleted entry */
        if (!((*ea->ea_entries)[count].ea_name)) {
            count++;
            continue;
        }

        bufsize += (*(ea->ea_entries))[count].ea_namelen + 1;
        count++;
        eacount++;
    }

    bufsize += (eacount * 4); /* header + ea_size for each EA */

    if (bufsize > ea->ea_size) {
        /* we must realloc */
        if (!(buf = realloc(ea->ea_data, bufsize))) {
            LOG(log_error, logtype_afpd, "pack_header: OOM");
            return -1;
        }

        ea->ea_data = buf;
    }

    ea->ea_size = bufsize;
    /* copy count */
    uint16 = htons(eacount);
    memcpy(ea->ea_data + EA_COUNT_OFF, &uint16, 2);
    count = 0;
    buf = ea->ea_data + EA_HEADER_SIZE;

    while (count < ea->ea_count) {
        /* Check if its a deleted entry */
        if (!((*ea->ea_entries)[count].ea_name)) {
            count++;
            continue;
        }

        /* First: EA size */
        uint32 = htonl((*(ea->ea_entries))[count].ea_size);
        memcpy(buf, &uint32, 4);
        buf += 4;
        /* Second: EA name as C-string */
        strcpy(buf, (*(ea->ea_entries))[count].ea_name);
        buf += (*(ea->ea_entries))[count].ea_namelen + 1;
        LOG(log_maxdebug, logtype_afpd,
            "pack_header: entry no:%u,\"%s\", size: %u, namelen: %u", count,
            (*(ea->ea_entries))[count].ea_name,
            (*(ea->ea_entries))[count].ea_size,
            (*(ea->ea_entries))[count].ea_namelen);
        count++;
    }

    ea->ea_count = eacount;
    LOG(log_debug, logtype_afpd, "pack_header('%s'): ea_count: %u, ea_size: %u",
        ea->filename, ea->ea_count, ea->ea_size);
    return 0;
}

/*!
 * @brief add one EA into ea->ea_entries[]
 *
 * @param[in,out] ea        pointer to struct ea
 * @param[in] attruname     name of EA
 * @param[in] attrsize      size of ea
 * @param[in] bitmap        bitmap from FP func
 *
 * @returns new number of EA entries,
 *          -1 on misc error,
 *          -2 if EA exists and kXCreateAttr (passed as O_CREAT) flag set,
 *          -3 if no EA exists and kXAttrReplace (passed as O_TRUNC) flag set
 *
 * @note Grow array ea->ea_entries[]. If ea->ea_entries is still NULL, start allocating.
 * Otherwise realloc and put entry at the end. Increments ea->ea_count.
 */
static int ea_addentry(struct ea *ea,
                       const char *attruname,
                       size_t attrsize,
                       int bitmap)
{
    int ea_existed = 0;
    unsigned int count = 0;
    void *tmprealloc;

    if (ea_attrname_invalid("ea_addentry", attruname)) {
        return -1;
    }

    /* First check if an EA of the requested name already exist */
    if (ea->ea_count > 0) {
        while (count < ea->ea_count) {
            if ((*ea->ea_entries)[count].ea_name &&
                    strcmp(attruname, (*ea->ea_entries)[count].ea_name) == 0) {
                ea_existed = 1;
                LOG(log_debug, logtype_afpd, "ea_addentry('%s', bitmap:0x%x): exists",
                    attruname, bitmap);

                if (bitmap & O_CREAT)
                    /* its like O_CREAT|O_EXCL -> fail */
                {
                    return -2;
                }

                (*(ea->ea_entries))[count].ea_size = attrsize;
                return 0;
            }

            count++;
        }
    }

    if ((bitmap & O_TRUNC) && ! ea_existed)
        /* replace was requested, but EA didn't exist */
    {
        return -3;
    }

    if (ea->ea_count == 0) {
        ea->ea_entries = malloc(sizeof(struct ea_entry));

        if (! ea->ea_entries) {
            LOG(log_error, logtype_afpd, "ea_addentry: OOM");
            return -1;
        }
    } else if (! ea_existed) {
        tmprealloc = realloc(ea->ea_entries,
                             sizeof(struct ea_entry) * (ea->ea_count + 1));

        if (! tmprealloc) {
            LOG(log_error, logtype_afpd, "ea_addentry: OOM");
            return -1;
        }

        ea->ea_entries = tmprealloc;
    }

    /* We've grown the array, now store the entry */
    (*(ea->ea_entries))[ea->ea_count].ea_size = attrsize;
    (*(ea->ea_entries))[ea->ea_count].ea_name = strdup(attruname);

    if (!(*(ea->ea_entries))[ea->ea_count].ea_name) {
        LOG(log_error, logtype_afpd, "ea_addentry: OOM");
        goto error;
    }

    (*(ea->ea_entries))[ea->ea_count].ea_namelen = strlen(attruname);
    ea->ea_count++;
    return ea->ea_count;
error:

    if (ea->ea_count == 0 && ea->ea_entries) {
        /* We just allocated storage but had an error somewhere -> free storage*/
        free(ea->ea_entries);
        ea->ea_entries = NULL;
    }

    ea->ea_count = 0;
    return -1;
}

/*!
 * @brief write an EA to disk
 *
 * @param[in] ea         struct ea handle
 * @param[in] attruname  EA name
 * @param[in] ibuf       buffer with EA content
 * @param[in] attrsize   size of EA
 *
 * @returns 0 on success, -1 on error
 *
 * @note Creates/overwrites EA file.
 */
static int write_ea(const struct ea *ea,
                    const char *attruname,
                    const char *ibuf,
                    size_t attrsize)
{
    int fd = -1;
    int ret = AFP_OK;
    char *eaname;

    if (ea_attrname_invalid("write_ea", attruname)) {
        return AFPERR_PARAM;
    }

    if ((eaname = ea_path(ea, attruname, 1)) == NULL) {
        LOG(log_error, logtype_afpd, "write_ea('%s'): ea_path error", attruname);
        return AFPERR_MISC;
    }

    LOG(log_maxdebug, logtype_afpd, "write_ea('%s')", eaname);

    if ((fd = open(eaname, O_RDWR | O_CREAT, 0666 & ~vol_umask(ea->vol))) == -1) {
        LOG(log_error, logtype_afpd, "write_ea: open error: %s", eaname);
        return AFPERR_MISC;
    }

    if ((write_lock(fd, 0, SEEK_SET, 0)) != 0) {
        LOG(log_error, logtype_afpd, "write_ea: lock error: %s", eaname);
        ret = AFPERR_MISC;
        goto exit;
    }

    if (ftruncate(fd, 0) == -1) {
        LOG(log_error, logtype_afpd, "write_ea('%s'): ftruncate: %s", eaname,
            strerror(errno));
        ret = AFPERR_MISC;
        goto exit;
    }

    if (write(fd, ibuf, attrsize) != (ssize_t)attrsize) {
        LOG(log_error, logtype_afpd, "write_ea('%s'): write: %s", eaname,
            strerror(errno));
        ret = AFPERR_MISC;
        goto exit;
    }

exit:

    if (fd != -1) {
        close(fd); /* and unlock */
    }

    return ret;
}

/*!
 * @brief delete one EA from ea->ea_entries[]
 *
 * @param[in,out] ea        pointer to struct ea
 * @param[in] attruname     EA name
 *
 * @returns new number of EA entries, -1 on error
 *
 * @note Remove entry from  ea->ea_entries[]. Decrement ea->ea_count.
 * Marks it as unused just by freeing name and setting it to NULL.
 * ea_close and pack_buffer must honor this.
 */
static int ea_delentry(struct ea *ea, const char *attruname)
{
    int ret = 0;
    unsigned int count = 0;

    if (ea_attrname_invalid("ea_delentry", attruname)) {
        return -1;
    }

    if (ea->ea_count == 0) {
        LOG(log_error, logtype_afpd,
            "ea_delentry('%s'): illegal ea_count of 0 on deletion",
            attruname);
        return -1;
    }

    while (count < ea->ea_count) {
        /* search matching EA */
        if ((*ea->ea_entries)[count].ea_name &&
                strcmp(attruname, (*ea->ea_entries)[count].ea_name) == 0) {
            LOG(log_debug, logtype_afpd, "ea_delentry('%s'): deleted no %u/%u",
                attruname, count + 1, ea->ea_count);
            free((*ea->ea_entries)[count].ea_name);
            (*ea->ea_entries)[count].ea_name = NULL;
            break;
        }

        count++;
    }

    return ret;
}

/*!
 * @brief delete EA file from disk
 *
 * @param[in] ea         struct ea handle
 * @param[in] eaname     EA name
 *
 * @returns 0 when no EA file is left under the name, -1 for a missing name
 *          or a failed unlink
 */
static int delete_ea_file(const struct ea *ea, const char *eaname)
{
    int ret = 0;
    char *eafile;
    struct stat st;

    if (ea_attrname_invalid("delete_ea_file", eaname)) {
        return -1;
    }

    /* no EA file exists under a name ea_path() cannot map */
    if ((eafile = ea_path(ea, eaname, 1)) == NULL) {
        return 0;
    }

    /* Check if it exists, remove if yes*/
    if ((stat(eafile, &st)) == 0) {
        if ((unlink(eafile)) != 0) {
            LOG(log_error, logtype_afpd, "delete_ea_file('%s'): unlink: %s",
                eafile, strerror(errno));
            ret = -1;
        } else {
            LOG(log_debug, logtype_afpd, "delete_ea_file('%s'): success", eafile);
        }
    }

    return ret;
}

/*************************************************************************************
 * ea_path, ea_open and ea_close are only global so that dbd can call them
 *************************************************************************************/

/*!
 * @brief return name of ea header filename
 *
 * @param[in] ea           ea handle
 * @param[in] eaname       name of EA or NULL
 * @param[in] macname      if != 0 call mtoupath on eaname
 *
 * @returns pointer to name in static buffer, NULL on error
 *
 * @note - Calls ad_open, copies buffer, appends "::EA" and if supplied append eanme
 * - Files: "file" -> "file/.AppleDouble/file::EA"
 * - Dirs: "dir" -> "dir/.AppleDouble/.Parent::EA"
 * - "file" with EA "myEA" -> "file/.AppleDouble/file::EA:myEA"
 */
char *ea_path(const struct ea *ea, const char *eaname,
              int macname)
{
    const char *adname;
    static char pathbuf[MAXPATHLEN + 1];
    /* get name of a adouble file from uname */
    adname = ea->vol->ad_path(ea->filename,
                              (ea->ea_flags & EA_DIR) ? ADFLAGS_DIR : 0);
    /* copy it so we can work with it */
    strlcpy(pathbuf, adname, MAXPATHLEN + 1);
    /* append "::EA" */
    strlcat(pathbuf, "::EA", MAXPATHLEN + 1);

    if (eaname) {
        if (strchr(eaname, '/') != NULL) {
            LOG(log_warning, logtype_afpd, "ea_path: EA name contains '/': \"%s\"", eaname);
            return NULL;
        }

        strlcat(pathbuf, "::", MAXPATHLEN + 1);

        if (macname)
            if ((eaname = mtoupath(ea->vol, eaname)) == NULL) {
                return NULL;
            }

        strlcat(pathbuf, eaname, MAXPATHLEN + 1);
    }

    return pathbuf;
}

/*!
 * @brief open EA header file, create if it doesnt exits and called with O_CREATE
 *
 * @param[in] vol     current volume
 * @param[in] uname   filename for which we have to open a header
 * @param[in] eaflags flag to control open behavior:
 *                    - EA_CREATE: create if it doesn't exist (without it won't be created)
 *                    - EA_RDONLY: open read only
 *                    - EA_RDWR: open read/write
 *                    - Either EA_RDONLY or EA_RDWR MUST be requested
 * @param[out] ea     pointer to a struct ea that we fill
 *
 * @returns 0 on success,
 *         -1 on misc error with errno = EFAULT,
 *         -2 if no EA header exists with errno = ENOENT
 *
 * @note opens header file and stores fd in ea->ea_fd. Size of file is put into ea->ea_size.
 * number of EAs is stored in ea->ea_count. flags are remembered in ea->ea_flags.
 * file is either read or write locked depending on the open flags.
 * When you're done with struct ea you must call ea_close on it.
 */
int ea_open(const struct vol *vol,
            const char *uname,
            eaflags_t eaflags,
            struct ea *ea)
{
    int ret = 0;
    char *eaname;
    struct stat st;

    /* Enforce usage rules! */
    if (!(eaflags & (EA_RDONLY | EA_RDWR))) {
        LOG(log_error, logtype_afpd, "ea_open: called without EA_RDONLY | EA_RDWR",
            uname);
        return -1;
    }

    /* Set it all to 0 */
    memset(ea, 0, sizeof(struct ea));
    ea->vol = vol;              /* ea_close needs it */
    ea->ea_flags = eaflags;
    ea->dirfd = -1;             /* no *at (cf openat) semantics by default */

    /* Don't care for errors, e.g. when removing the file is already gone */
    if (!stat(uname, &st) && S_ISDIR(st.st_mode)) {
        ea->ea_flags |= EA_DIR;
    }

    if (!(ea->filename = strdup(uname))) {
        LOG(log_error, logtype_afpd, "ea_open: OOM");
        return -1;
    }

    eaname = ea_path(ea, NULL, 0);
    LOG(log_maxdebug, logtype_afpd, "ea_open: ea_path: %s", eaname);
    /* Open the file, create if it doesn't exist and EA_CREATE is in eaflags */
    int open_flags = (ea->ea_flags & EA_RDWR) ? O_RDWR : O_RDONLY;

    if (eaflags & EA_CREATE) {
        open_flags |= O_CREAT;
    }

    ea->ea_fd = open(eaname, open_flags, 0666 & ~vol_umask(ea->vol));

    if (ea->ea_fd == -1) {
        if (errno == ENOENT && !(eaflags & EA_CREATE)) {
            ret = -2;
        } else {
            LOG(log_error, logtype_afpd, "ea_open('%s'): error: %s", eaname,
                strerror(errno));
            ret = -1;
        }

        goto exit;
    }

    /* Lock the file */
    if (ea->ea_flags & EA_RDONLY) {
        /* read lock */
        if ((read_lock(ea->ea_fd, 0, SEEK_SET, 0)) != 0) {
            LOG(log_error, logtype_afpd, "ea_open: lock error on header: %s", eaname);
            ret = -1;
            goto exit;
        }
    } else {  /* EA_RDWR */
        /* write lock */
        if ((write_lock(ea->ea_fd, 0, SEEK_SET, 0)) != 0) {
            LOG(log_error, logtype_afpd, "ea_open: lock error on header: %s", eaname);
            ret = -1;
            goto exit;
        }
    }

    /* Check if the file is newly created */
    if (fstat(ea->ea_fd, &st) == -1) {
        LOG(log_error, logtype_afpd, "ea_open('%s'): fstat error: %s", eaname,
            strerror(errno));
        ret = -1;
        goto exit;
    }

    if (st.st_size == 0) {
        /* Initialize a new header */
        ea->ea_data = malloc(EA_HEADER_SIZE);

        if (!ea->ea_data) {
            LOG(log_error, logtype_afpd, "ea_open: OOM");
            ret = -1;
            goto exit;
        }

        ea->ea_size = EA_HEADER_SIZE;
        ea->ea_inited = EA_INITED;
        memset(ea->ea_data, 0, EA_HEADER_SIZE);
        uint32_t uint32 = htonl(EA_MAGIC);
        memcpy(ea->ea_data, &uint32, sizeof(uint32_t));
        uint16_t uint16 = htons(EA_VERSION);
        memcpy(ea->ea_data + EA_MAGIC_LEN, &uint16, sizeof(uint16_t));
    } else {
        /* Read and parse existing header */
        ea->ea_size = st.st_size;
        ea->ea_data = malloc(st.st_size);

        if (!ea->ea_data) {
            LOG(log_error, logtype_afpd, "ea_open: OOM");
            ret = -1;
            goto exit;
        }

        if (read(ea->ea_fd, ea->ea_data, ea->ea_size) != (ssize_t)ea->ea_size) {
            LOG(log_error, logtype_afpd, "ea_open: short read on header: %s", eaname);
            ret = -1;
            goto exit;
        }

        if ((unpack_header(ea)) != 0) {
            LOG(log_error, logtype_afpd, "ea_open: error unpacking header for: %s", eaname);
            ret = -1;
            goto exit;
        }
    }

exit:

    switch (ret) {
    case 0:
        ea->ea_inited = EA_INITED;
        break;

    case -1:
        errno = EFAULT; /* force some errno distinguishable from ENOENT */

    /* fall through */
    case -2:
        free(ea->filename);
        ea->filename = NULL;

        if (ea->ea_data) {
            free(ea->ea_data);
            ea->ea_data = NULL;
        }

        if (ea->ea_fd != -1) {
            close(ea->ea_fd);
            ea->ea_fd = -1;
        }

        break;
    }

    return ret;
}

/*!
 * @brief openat like wrapper for ea_open, takes a additional file descriptor
 *
 * @param[in] vol     current volume
 * @param[in] dirfd   openat like file descriptor
 * @param[in] uname   filename for which we have to open a header
 * @param[in] eaflags flag to control open behavior:
 *                    - EA_CREATE: create if it doesn't exist (without it won't be created)
 *                    - EA_RDONLY: open read only
 *                    - EA_RDWR: open read/write
 *                    - Either EA_RDONLY or EA_RDWR MUST be requested
 * @param[out] ea     pointer to a struct ea that we fill
 *
 * @returns 0 on success,
 *         -1 on misc error with errno = EFAULT,
 *         -2 if no EA header exists with errno = ENOENT
 *
 * @note opens header file and stores fd in ea->ea_fd. Size of file is put into ea->ea_size.
 * number of EAs is stored in ea->ea_count. flags are remembered in ea->ea_flags.
 * file is either read or write locked depending on the open flags.
 * When you're done with struct ea you must call ea_close on it.
 */
int ea_openat(const struct vol *vol,
              int dirfd,
              const char *uname,
              eaflags_t eaflags,
              struct ea *ea)
{
    int ret = 0;
    int cwdfd = -1;

    if (dirfd != -1) {
        if (((cwdfd = open(".", O_RDONLY)) == -1) || (fchdir(dirfd) != 0)) {
            ret = -1;
            goto exit;
        }
    }

    ret = ea_open(vol, uname, eaflags, ea);
    ea->dirfd = dirfd;

    if (dirfd != -1) {
        if (fchdir(cwdfd) != 0) {
            LOG(log_error, logtype_afpd, "ea_openat: can't chdir back, exiting");
            exit(EXITERR_SYS);
        }
    }

exit:

    if (cwdfd != -1) {
        close(cwdfd);
    }

    return ret;
}

/*!
 * @brief flushes and closes an ea handle
 *
 * @param[in,out] ea          pointer to ea handle
 *
 * @returns 0 on success, -1 on error
 *
 * @note Flushes and then closes and frees all resouces held by ea handle.
 * Pack data in ea into ea_data, then write ea_data to disk
 */
int ea_close(struct ea *ea)
{
    int ret = 0;
    unsigned int count = 0;
    char *eaname;
    struct stat st;
    LOG(log_debug, logtype_afpd, "ea_close('%s')", ea->filename);

    if (ea->ea_inited != EA_INITED) {
        LOG(log_warning, logtype_afpd, "ea_close('%s'): non initialized ea",
            ea->filename);
        return 0;
    }

    /* pack_header() counts only the entries that keep a name */
    const unsigned int entries = ea->ea_count;

    /* pack header and write it to disk if it was opened EA_RDWR*/
    if (ea->ea_flags & EA_RDWR) {
        if ((pack_header(ea)) != 0) {
            LOG(log_error, logtype_afpd, "ea_close: pack header");
            ret = -1;
        } else {
            if (ea->ea_count == 0) {
                /* Check if EA header exists and remove it */
                eaname = ea_path(ea, NULL, 0);

                if ((statat(ea->dirfd, eaname, &st)) == 0) {
                    if ((netatalk_unlinkat(ea->dirfd, eaname)) != 0) {
                        LOG(log_error, logtype_afpd, "ea_close('%s'): unlink: %s",
                            eaname, strerror(errno));
                        ret = -1;
                    } else {
                        LOG(log_debug, logtype_afpd, "ea_close(unlink '%s'): success", eaname);
                    }
                } else {
                    /* stat error */
                    if (errno != ENOENT) {
                        LOG(log_error, logtype_afpd, "ea_close('%s'): stat: %s",
                            eaname, strerror(errno));
                        ret = -1;
                    }
                }
            } else { /* ea->ea_count > 0 */
                if ((lseek(ea->ea_fd, 0, SEEK_SET)) == -1) {
                    LOG(log_error, logtype_afpd, "ea_close: lseek: %s", strerror(errno));
                    ret = -1;
                    goto exit;
                }

                if ((ftruncate(ea->ea_fd, 0)) == -1) {
                    LOG(log_error, logtype_afpd, "ea_close: ftruncate: %s", strerror(errno));
                    ret = -1;
                    goto exit;
                }

                if (write(ea->ea_fd, ea->ea_data, ea->ea_size) != (ssize_t)ea->ea_size) {
                    LOG(log_error, logtype_afpd, "ea_close: write: %s", strerror(errno));
                    ret = -1;
                }
            }
        }
    }

exit:

    /* free names */
    while (count < entries) {
        if ((*ea->ea_entries)[count].ea_name) {
            free((*ea->ea_entries)[count].ea_name);
            (*ea->ea_entries)[count].ea_name = NULL;
        }

        count++;
    }

    ea->ea_count = 0;

    if (ea->filename) {
        free(ea->filename);
        ea->filename = NULL;
    }

    if (ea->ea_entries) {
        free(ea->ea_entries);
        ea->ea_entries = NULL;
    }

    if (ea->ea_data) {
        free(ea->ea_data);
        ea->ea_data = NULL;
    }

    if (ea->ea_fd != -1) {
        close(ea->ea_fd);       /* also releases the fcntl lock */
        ea->ea_fd = -1;
    }

    return ret;
}



/************************************************************************************
 * VFS funcs called from afp_ea* funcs
 ************************************************************************************/

/*!
 * @brief The reply for an attribute the object lacks: a zero size word
 *
 * @param[in]     vol      volume of the object, whose session's AFP version
 *                         picks the error
 * @param[out]    rbuf     reply buffer, receives the four zero bytes
 * @param[in,out] rbuflen  reply length, grows by 4
 * @returns AFPERR_NOITEM on an AFP 3.4 session, AFPERR_MISC before
 */
int ea_absent(const struct vol *vol, char *rbuf, size_t *rbuflen)
{
    memset(rbuf, 0, 4);
    *rbuflen += 4;
    return vol->v_obj->afp_version >= 34 ? AFPERR_NOITEM : AFPERR_MISC;
}

/*!
 * @brief get size of an EA
 *
 * @param[in]   vol          current volume
 * @param[out]  rbuf         DSI reply buffer
 * @param[in,out] rbuflen    current length of data in reply buffer
 * @param[in]   uname        filename
 * @param[in]   oflag        link and create flag
 * @param[in]   attruname    name of attribute
 * @param[in]   fd           file descriptor
 *
 * @returns AFP code: AFP_OK on success or appropriate AFP error code
 *
 * @note Copies EA size into rbuf in network order. Increments *rbuflen +4.
 */
int get_easize(const struct vol *vol, char *rbuf, size_t *rbuflen,
               const char *uname, int oflag _U_, const char *attruname,
               int fd _U_)
{
    int ret = AFPERR_MISC;
    unsigned int count = 0;
    uint32_t uint32;
    struct ea ea;
    LOG(log_debug, logtype_afpd, "get_easize: file: %s", uname);

    if (ea_attrname_invalid("get_easize", attruname)) {
        return AFPERR_PARAM;
    }

    if ((ea_open(vol, uname, EA_RDONLY, &ea)) != 0) {
        if (errno != ENOENT) {
            LOG(log_error, logtype_afpd, "get_easize: error calling ea_open for file: %s",
                uname);
        }

        return ea_absent(vol, rbuf, rbuflen);
    }

    while (count < ea.ea_count) {
        if ((*ea.ea_entries)[count].ea_name &&
                strcmp(attruname, (*ea.ea_entries)[count].ea_name) == 0) {
            uint32 = htonl((*ea.ea_entries)[count].ea_size);
            memcpy(rbuf, &uint32, 4);
            *rbuflen += 4;
            ret = AFP_OK;
            LOG(log_debug, logtype_afpd, "get_easize(\"%s\"): size: %u",
                attruname, (*ea.ea_entries)[count].ea_size);
            break;
        }

        count++;
    }

    if (count == ea.ea_count) {
        ret = ea_absent(vol, rbuf, rbuflen);
    }

    if ((ea_close(&ea)) != 0) {
        LOG(log_error, logtype_afpd, "get_easize: error closing ea handle for file: %s",
            uname);
        return AFPERR_MISC;
    }

    return ret;
}

/*!
 * @brief copy EA into rbuf
 *
 * @param[in] vol          current volume
 * @param[out] rbuf        DSI reply buffer
 * @param[in,out] rbuflen  current length of data in reply buffer
 * @param[in] uname        filename
 * @param[in] oflag        link and create flag
 * @param[in] attruname    name of attribute
 * @param[in] maxreply     maximum EA size as of current specs/real-life
 * @param[in] fd           file descriptor
 *
 * @returns AFP code: AFP_OK on success or appropriate AFP error code
 *
 * @note Copies EA into rbuf. Increments *rbuflen accordingly.
 */
int get_eacontent(const struct vol *vol, char *rbuf, size_t *rbuflen,
                  const char *uname, int oflag _U_, const char *attruname,
                  int maxreply, int fd)
{
    int ret = AFPERR_MISC;
    unsigned int count = 0;
    uint32_t uint32;
    size_t toread;
    struct ea ea;
    char *eafile;

    if (ea_attrname_invalid("get_eacontent", attruname)) {
        return AFPERR_PARAM;
    }

    LOG(log_debug, logtype_afpd, "get_eacontent('%s/%s')", uname, attruname);

    if ((ea_open(vol, uname, EA_RDONLY, &ea)) != 0) {
        if (errno != ENOENT) {
            LOG(log_error, logtype_afpd, "get_eacontent('%s'): ea_open error", uname);
        }

        return ea_absent(vol, rbuf, rbuflen);
    }

    while (count < ea.ea_count) {
        if ((*ea.ea_entries)[count].ea_name &&
                strcmp(attruname, (*ea.ea_entries)[count].ea_name) == 0) {
            if ((eafile = ea_path(&ea, attruname, 1)) == NULL) {
                ret = AFPERR_MISC;
                break;
            }

            if ((fd = open(eafile, O_RDONLY)) == -1) {
                LOG(log_error, logtype_afpd, "get_eacontent('%s'): open error: %s", uname,
                    strerror(errno));
                ret = AFPERR_MISC;
                break;
            }

            if (maxreply <= MAX_REPLY_EXTRA_BYTES) {
                /*
                 * maxreply must be at least size of xattr + MAX_REPLY_EXTRA_BYTES (6)
                 * bytes. The 6 bytes are the AFP reply packets bitmap and length field.
                 */
                memset(rbuf, 0, 4);
                *rbuflen += 4;
                close(fd);
                ret = AFPERR_PARAM;
                break;
            }

            /* Check how much the client wants, give him what we think is right */
            maxreply -= MAX_REPLY_EXTRA_BYTES;

            if (maxreply > MAX_EA_SIZE) {
                maxreply = MAX_EA_SIZE;
            }

            /* the size word opens the reply: the value follows it, or
             * kFPParamErr tells the client the maxreply it needs */
            toread = (*ea.ea_entries)[count].ea_size;
            uint32 = htonl(toread);
            memcpy(rbuf, &uint32, 4);
            rbuf += 4;
            *rbuflen += 4;

            if (maxreply < toread) {
                /*
                 * maxreply must be at least size of xattr. Return error instead of
                 * truncating data.
                 */
                close(fd);
                ret = AFPERR_PARAM;
                break;
            }

            LOG(log_debug, logtype_afpd, "get_eacontent('%s'): sending %u bytes", attruname,
                toread);

            if (read(fd, rbuf, toread) != (ssize_t)toread) {
                LOG(log_error, logtype_afpd, "get_eacontent('%s/%s'): short read", uname,
                    attruname);
                close(fd);
                ret = AFPERR_MISC;
                break;
            }

            *rbuflen += toread;
            close(fd);
            ret = AFP_OK;
            break;
        }

        count++;
    }

    if (count == ea.ea_count) {
        ret = ea_absent(vol, rbuf, rbuflen);
    }

    if ((ea_close(&ea)) != 0) {
        LOG(log_error, logtype_afpd, "get_eacontent('%s'): error closing ea handle",
            uname);
        return AFPERR_MISC;
    }

    return ret;
}

/*!
 * @brief copy names of EAs into attrnamebuf
 *
 * @param[in] vol           current volume
 * @param[out] attrnamebuf  store names a consecutive C strings here
 * @param[in,out] buflen    length of names in attrnamebuf
 * @param[in] uname         filename
 * @param[in] oflag         link and create flag
 * @param[in] fd            file descriptor
 *
 * @returns AFP code: AFP_OK on success or appropriate AFP error code
 *
 * @note Copies names of all EAs of uname as consecutive C strings into rbuf.
 * Increments *buflen accordingly.
 */
int list_eas(const struct vol *vol, char *attrnamebuf, size_t *buflen,
             const char *uname, int oflag _U_, int fd _U_)
{
    unsigned int count = 0;
    size_t attrbuflen = *buflen;
    size_t len;
    int ret = AFP_OK;
    char *buf = attrnamebuf;
    struct ea ea;
    LOG(log_debug, logtype_afpd, "list_eas: file: %s", uname);

    if ((ea_open(vol, uname, EA_RDONLY, &ea)) != 0) {
        if (errno != ENOENT) {
            LOG(log_error, logtype_afpd, "list_eas: error calling ea_open for file: %s",
                uname);
            return AFPERR_MISC;
        } else {
            return AFP_OK;
        }
    }

    while (count < ea.ea_count) {
        /* the stored UTF-8 name goes to CH_UTF8_MAC straight into the
         * caller's name list: 255 bytes and the NUL the conversion adds */
        len = convert_string(CH_UTF8, CH_UTF8_MAC,
                             (*ea.ea_entries)[count].ea_name,
                             (*ea.ea_entries)[count].ea_namelen,
                             buf + attrbuflen, 256);

        if (len == 0 || len == (size_t) -1) {
            ret = AFPERR_MISC;
            goto exit;
        }

        LOG(log_debug7, logtype_afpd, "list_eas(%s): EA: %s",
            uname, (*ea.ea_entries)[count].ea_name);
        attrbuflen += len + 1;

        if (attrbuflen > (ATTRNAMEBUFSIZ - 256)) {
            /* Next EA name could overflow, so bail out with error.
               FIXME: evantually malloc/memcpy/realloc whatever.
               Is it worth it ? */
            LOG(log_warning, logtype_afpd,
                "list_eas(%s): running out of buffer for EA names", uname);
            ret = AFPERR_MISC;
            goto exit;
        }

        count++;
    }

exit:
    *buflen = attrbuflen;

    if ((ea_close(&ea)) != 0) {
        LOG(log_error, logtype_afpd, "list_eas: error closing ea handle for file: %s",
            uname);
        return AFPERR_MISC;
    }

    return ret;
}

/*!
 * @brief set a Solaris native EA
 *
 * @param[in] vol          current volume
 * @param[in] uname        filename
 * @param[in] attruname    EA name
 * @param[in] ibuf         buffer with EA content
 * @param[in] attrsize     length EA in ibuf
 * @param[in] oflag        link and create flag
 * @param[in] fd           file descriptor
 *
 * @returns AFP code: AFP_OK on success or appropriate AFP error code
 *
 * @note Copies names of all EAs of uname as consecutive C strings into rbuf.
 * Increments *rbuflen accordingly.
 */
int set_ea(const struct vol *vol, const char *uname, const char *attruname,
           const char *ibuf, size_t attrsize, int oflag, int fd _U_)
{
    int ret = AFP_OK;
    int ea_addentry_ret = 0;
    struct ea ea;
    LOG(log_debug, logtype_afpd, "set_ea: file: %s", uname);

    if (ea_attrname_invalid("set_ea", attruname)) {
        return AFPERR_PARAM;
    }

    if ((ea_open(vol, uname, EA_CREATE | EA_RDWR, &ea)) != 0) {
        LOG(log_error, logtype_afpd, "set_ea('%s'): ea_open error", uname);
        return AFPERR_MISC;
    }

    ea_addentry_ret = ea_addentry(&ea, attruname, attrsize, oflag);

    if (ea_addentry_ret == -1) {
        LOG(log_error, logtype_afpd, "set_ea('%s'): ea_addentry error", uname);
        ret = AFPERR_MISC;
        goto exit;
    } else if (ea_addentry_ret == -2) {
        LOG(log_debug, logtype_afpd,
            "set_ea('%s'): ea_addentry exists but create flag set", uname);
        ret = AFPERR_EXIST;
        goto exit;
    } else if (ea_addentry_ret == -3) {
        LOG(log_debug, logtype_afpd,
            "set_ea('%s'): ea_addentry doesn't exist but replace flag set", uname);

        if (vol->v_obj->afp_version >= 34) {
            ret = AFPERR_NOITEM;
        } else {
            ret = AFPERR_MISC;
        }

        goto exit;
    }

    if ((write_ea(&ea, attruname, ibuf, attrsize)) != 0) {
        LOG(log_error, logtype_afpd, "set_ea('%s'): write_ea error", uname);

        /* an entry this call added goes, with any EA file its write made; an
         * EA file that cannot go stays listed, as in ea_deletefile() */
        if (ea_addentry_ret > 0 && delete_ea_file(&ea, attruname) == 0) {
            (void)ea_delentry(&ea, attruname);
        }

        ret = AFPERR_MISC;
        goto exit;
    }

exit:

    if ((ea_close(&ea)) != 0) {
        LOG(log_error, logtype_afpd, "set_ea('%s'): ea_close error", uname);
        ret = AFPERR_MISC;
    }

    return ret;
}

/*!
 * @brief remove a EA from a file
 *
 * @param[in] vol          current volume
 * @param[in] uname        filename
 * @param[in] attruname    EA name
 * @param[in] oflag        link and create flag
 * @param[in] fd           file descriptor
 *
 * @returns AFP code: AFP_OK on success or appropriate AFP error code
 *
 * @note Removes EA attruname from file uname.
 */
int remove_ea(const struct vol *vol, const char *uname, const char *attruname,
              int oflag _U_, int fd _U_)
{
    int ret = AFP_OK;
    struct ea ea;

    if (ea_attrname_invalid("remove_ea", attruname)) {
        return AFPERR_PARAM;
    }

    LOG(log_debug, logtype_afpd, "remove_ea('%s/%s')", uname, attruname);

    if ((ea_open(vol, uname, EA_RDWR, &ea)) != 0) {
        LOG(log_error, logtype_afpd, "remove_ea('%s'): ea_open error", uname);
        return AFPERR_MISC;
    }

    if ((ea_delentry(&ea, attruname)) == -1) {
        LOG(log_error, logtype_afpd, "remove_ea('%s'): ea_delentry error", uname);
        ret = AFPERR_MISC;
        goto exit;
    }

    if ((delete_ea_file(&ea, attruname)) != 0) {
        LOG(log_error, logtype_afpd, "remove_ea('%s'): delete_ea error", uname);
        ret = AFPERR_MISC;
        goto exit;
    }

exit:

    if ((ea_close(&ea)) != 0) {
        LOG(log_error, logtype_afpd, "remove_ea('%s'): ea_close error", uname);
        ret = AFPERR_MISC;
    }

    return ret;
}

/******************************************************************************************
 * EA VFS funcs that deal with file/dir cp/mv/rm
 ******************************************************************************************/

/*!
 * @brief Delete every EA of a file together with the EA header file
 *
 * A file without an EA header needs nothing and succeeds. With a dirfd the
 * call changes into that directory for the deletions and back afterwards, and
 * a failed return ends the process with EXITERR_SYS. A failed EA file delete
 * turns the result into AFPERR_MISC and leaves its entry in the header.
 * ea_close deletes the header file once every entry name is NULL.
 *
 * @param[in] vol    volume holding the file
 * @param[in] dirfd  directory that file is relative to, or -1 for the working
 *                   directory
 * @param[in] file   file whose EAs to delete
 * @returns AFP_OK, or AFPERR_MISC when the header open or a delete failed
 */
int ea_deletefile(const struct vol *vol, int dirfd, const char *file)
{
    unsigned int count = 0;
    int ret = AFP_OK;
    int cwd = -1;
    struct ea ea;
    LOG(log_debug, logtype_afpd, "ea_deletefile('%s')", file);

    /* Open EA stuff */
    if ((ea_openat(vol, dirfd, file, EA_RDWR, &ea)) != 0) {
        if (errno == ENOENT)
            /* no EA files, nothing to do */
        {
            return AFP_OK;
        } else {
            LOG(log_error, logtype_afpd, "ea_deletefile('%s'): error calling ea_open",
                file);
            return AFPERR_MISC;
        }
    }

    if (dirfd != -1) {
        if (((cwd = open(".", O_RDONLY)) == -1) || (fchdir(dirfd) != 0)) {
            ret = AFPERR_MISC;
            goto exit;
        }
    }

    while (count < ea.ea_count) {
        if (delete_ea_file(&ea, (*ea.ea_entries)[count].ea_name) != 0) {
            /* the header keeps the entry */
            ret = AFPERR_MISC;
        } else {
            free((*ea.ea_entries)[count].ea_name);
            (*ea.ea_entries)[count].ea_name = NULL;
        }

        count++;
    }

    /* ea_close removes the EA header file once all names are NULL */
    if ((ea_close(&ea)) != 0) {
        LOG(log_error, logtype_afpd, "ea_deletefile('%s'): error closing ea handle",
            file);
        ret = AFPERR_MISC;
    }

    if (dirfd != -1 && fchdir(cwd) != 0) {
        LOG(log_error, logtype_afpd, "ea_deletefile: can't chdir back. exit!");
        exit(EXITERR_SYS);
    }

exit:

    if (cwd != -1) {
        close(cwd);
    }

    return ret;
}

/*!
 * @brief Move every AppleDouble EA of src to dst
 *
 * src is relative to dirfd, and dst is relative to the working directory. A
 * source without an EA header needs nothing and succeeds. When the destination
 * header fails to open with ENOENT, ad_open creates the metadata file and its
 * .AppleDouble directory, and the open runs again. Each EA enters the
 * destination header and leaves the source header, and unix_rename then moves
 * the EA file. Closing the source with every entry cleared deletes the source
 * header.
 *
 * @param[in] vol    volume holding the file
 * @param[in] dirfd  directory that src is relative to, or -1 for the working
 *                   directory
 * @param[in] src    current file name
 * @param[in] dst    new file name
 * @returns AFP_OK, or AFPERR_MISC when an open, an entry update, or a rename
 *          failed
 */
int ea_renamefile(const struct vol *vol, int dirfd, const char *src,
                  const char *dst)
{
    unsigned int count = 0;
    int    ret = AFP_OK;
    size_t easize;
    char   srceapath[MAXPATHLEN + 1];
    char   *eapath;
    char   *eaname;
    struct ea srcea;
    struct ea dstea;
    struct adouble ad;
    LOG(log_debug, logtype_afpd, "ea_renamefile('%s'/'%s')", src, dst);

    /* Open EA stuff */
    if ((ea_openat(vol, dirfd, src, EA_RDWR, &srcea)) != 0) {
        if (errno == ENOENT)
            /* no EA files, nothing to do */
        {
            return AFP_OK;
        } else {
            LOG(log_error, logtype_afpd, "ea_renamefile('%s'/'%s'): ea_open error: '%s'",
                src, dst, src);
            return AFPERR_MISC;
        }
    }

    if ((ea_open(vol, dst, EA_RDWR | EA_CREATE, &dstea)) != 0) {
        if (errno == ENOENT) {
            /* Possibly the .AppleDouble folder didn't exist, we create it and try again */
            ad_init(&ad, vol);

            if ((ad_open(&ad, dst, ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                         0666)) != 0) {
                LOG(log_error, logtype_afpd, "ea_renamefile('%s/%s'): ad_open error: '%s'", src,
                    dst, dst);
                ret = AFPERR_MISC;
                goto exit;
            }

            ad_close(&ad, ADFLAGS_HF);

            if ((ea_open(vol, dst, EA_RDWR | EA_CREATE, &dstea)) != 0) {
                ret = AFPERR_MISC;
                goto exit;
            }
        }
    }

    /* Loop through all EAs: */
    while (count < srcea.ea_count) {
        /* Move EA */
        eaname = (*srcea.ea_entries)[count].ea_name;
        easize = (*srcea.ea_entries)[count].ea_size;

        /* Build src and dst paths for rename() */
        if ((eapath = ea_path(&srcea, eaname, 1)) == NULL) {
            ret = AFPERR_MISC;
            goto exit;
        }

        strcpy(srceapath, eapath);

        if ((eapath = ea_path(&dstea, eaname, 1)) == NULL) {
            ret = AFPERR_MISC;
            goto exit;
        }

        LOG(log_maxdebug, logtype_afpd,
            "ea_renamefile('%s/%s'): moving EA '%s' to '%s'",
            src, dst, srceapath, eapath);

        /* Add EA to dstea */
        if ((ea_addentry(&dstea, eaname, easize, 0)) == -1) {
            LOG(log_error, logtype_afpd, "ea_renamefile('%s/%s'): moving EA '%s' to '%s'",
                src, dst, srceapath, eapath);
            ret = AFPERR_MISC;
            goto exit;
        }

        /* Remove EA entry from srcea */
        if ((ea_delentry(&srcea, eaname)) == -1) {
            LOG(log_error, logtype_afpd, "ea_renamefile('%s/%s'): moving EA '%s' to '%s'",
                src, dst, srceapath, eapath);
            ea_delentry(&dstea, eaname);
            ret = AFPERR_MISC;
            goto exit;
        }

        /* Now rename the EA */
        if ((unix_rename(dirfd, srceapath, -1, eapath)) < 0) {
            LOG(log_error, logtype_afpd, "ea_renamefile('%s/%s'): moving EA '%s' to '%s'",
                src, dst, srceapath, eapath);
            ret = AFPERR_MISC;
            goto exit;
        }

        count++;
    }

exit:
    ea_close(&srcea);
    ea_close(&dstea);
    return ret;
}

/*!
 * @brief copy EAs
 *
 * @param[in] vol          current volume
 * @param[in] sfd          source file descriptor
 * @param[in] src          source path
 * @param[in] dst          destination path
 *
 * @returns AFP code AFP_OK on success or appropriate AFP error code
 *
 * @note Copies EAs from source file to dest file.
 */
int ea_copyfile(const struct vol *vol, int sfd, const char *src,
                const char *dst)
{
    unsigned int count = 0;
    int    ret = AFP_OK;
    size_t easize;
    char   srceapath[MAXPATHLEN + 1];
    char   *eapath;
    char   *eaname;
    struct ea srcea;
    struct ea dstea;
    struct adouble ad;
    LOG(log_debug, logtype_afpd, "ea_copyfile('%s'/'%s')", src, dst);

    /* Open EA stuff */
    if ((ea_openat(vol, sfd, src, EA_RDWR, &srcea)) != 0) {
        if (errno == ENOENT)
            /* no EA files, nothing to do */
        {
            return AFP_OK;
        } else {
            LOG(log_error, logtype_afpd, "ea_copyfile('%s'/'%s'): ea_open error: '%s'", src,
                dst, src);
            return AFPERR_MISC;
        }
    }

    if ((ea_open(vol, dst, EA_RDWR | EA_CREATE, &dstea)) != 0) {
        if (errno == ENOENT) {
            /* Possibly the .AppleDouble folder didn't exist, we create it and try again */
            ad_init(&ad, vol);

            if ((ad_open(&ad, dst, ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                         0666)) != 0) {
                LOG(log_error, logtype_afpd, "ea_copyfile('%s/%s'): ad_open error: '%s'", src,
                    dst, dst);
                ret = AFPERR_MISC;
                goto exit;
            }

            ad_close(&ad, ADFLAGS_HF);

            if ((ea_open(vol, dst, EA_RDWR | EA_CREATE, &dstea)) != 0) {
                ret = AFPERR_MISC;
                goto exit;
            }
        }
    }

    /* Loop through all EAs: */
    while (count < srcea.ea_count) {
        /* Copy EA */
        eaname = (*srcea.ea_entries)[count].ea_name;
        easize = (*srcea.ea_entries)[count].ea_size;

        /* Build src and dst paths for copy_file() */
        if ((eapath = ea_path(&srcea, eaname, 1)) == NULL) {
            ret = AFPERR_MISC;
            goto exit;
        }

        strcpy(srceapath, eapath);

        if ((eapath = ea_path(&dstea, eaname, 1)) == NULL) {
            ret = AFPERR_MISC;
            goto exit;
        }

        LOG(log_maxdebug, logtype_afpd, "ea_copyfile('%s/%s'): copying EA '%s' to '%s'",
            src, dst, srceapath, eapath);

        /* Add EA to dstea */
        if ((ea_addentry(&dstea, eaname, easize, 0)) == -1) {
            LOG(log_error, logtype_afpd, "ea_copyfile('%s/%s'): ea_addentry('%s') error",
                src, dst, eaname);
            ret = AFPERR_MISC;
            goto exit;
        }

        /* Now copy the EA */
        if (copy_file(sfd, srceapath, eapath, 0666 & ~vol_umask(vol)) < 0) {
            LOG(log_error, logtype_afpd, "ea_copyfile('%s/%s'): copying EA '%s' to '%s'",
                src, dst, srceapath, eapath);
            ret = AFPERR_MISC;
            goto exit;
        }

        count++;
    }

exit:
    ea_close(&srcea);
    ea_close(&dstea);
    return ret;
}

/*!
 * @brief Give the EA header file and every EA file of path a new owner
 *
 * A file without an EA header needs nothing and succeeds. ochown follows
 * symlinks only when the volume sets AFPVOL_FOLLOWSYM.
 *
 * @param[in] vol   volume holding the file
 * @param[in] path  file whose EA files to change
 * @param[in] uid   new owner
 * @param[in] gid   new group
 * @returns AFP_OK, AFPERR_ACCESS on EPERM or EACCES, or AFPERR_MISC on any
 *          other failure
 */
int ea_chown(const struct vol *vol, const char *path, uid_t uid, gid_t gid)
{
    unsigned int count = 0;
    int ret = AFP_OK;
    char *eaname;
    struct ea ea;
    LOG(log_debug, logtype_afpd, "ea_chown('%s')", path);

    /* Open EA stuff */
    if ((ea_open(vol, path, EA_RDWR, &ea)) != 0) {
        if (errno == ENOENT)
            /* no EA files, nothing to do */
        {
            return AFP_OK;
        } else {
            LOG(log_error, logtype_afpd, "ea_chown('%s'): error calling ea_open", path);
            return AFPERR_MISC;
        }
    }

    if ((ochown(ea_path(&ea, NULL, 0), uid, gid, vol_syml_opt(vol))) != 0) {
        switch (errno) {
        case EPERM:
        case EACCES:
            ret = AFPERR_ACCESS;
            goto exit;

        default:
            ret = AFPERR_MISC;
            goto exit;
        }
    }

    while (count < ea.ea_count) {
        if ((eaname = ea_path(&ea, (*ea.ea_entries)[count].ea_name, 1)) == NULL) {
            ret = AFPERR_MISC;
            goto exit;
        }

        if ((ochown(eaname, uid, gid, vol_syml_opt(vol))) != 0) {
            switch (errno) {
            case EPERM:
            case EACCES:
                ret = AFPERR_ACCESS;
                goto exit;

            default:
                ret = AFPERR_MISC;
                goto exit;
            }
        }

        count++;
    }

exit:

    if ((ea_close(&ea)) != 0) {
        LOG(log_error, logtype_afpd, "ea_chown('%s'): error closing ea handle", path);
        return AFPERR_MISC;
    }

    return ret;
}

/*!
 * @brief Apply a new file mode to the EA header file and every EA file
 *
 * The header gets ea_header_mode, so the owner keeps read and write access.
 * Each EA file gets ea_mode. The mode setter applies the volume umask. A file
 * without an EA header needs nothing and succeeds. On failure, preserve errno
 * from the operation if closing the EA handle succeeds.
 *
 * @param[in] vol       volume holding the file
 * @param[in] name      file whose EA files to change
 * @param[in] mode      new file mode
 * @param[in] set_mode  mode setter for the EA header and files
 * @returns AFP_OK on success, AFPERR_ACCESS when the mode setter reports
 *          EPERM or EACCES, or AFPERR_MISC on any other failure
 */
static int ea_chmod_file_impl(const struct vol *vol, const char *name,
                              mode_t mode, vfs_setfilmode_fn set_mode)
{
    unsigned int count = 0;
    int ret = AFP_OK;
    int saved_errno;
    const char *eaname;
    struct ea ea;
    LOG(log_debug, logtype_afpd, "ea_chmod_file('%s')", name);

    /* Open EA stuff */
    if ((ea_open(vol, name, EA_RDWR, &ea)) != 0) {
        if (errno == ENOENT)
            /* no EA files, nothing to do */
        {
            return AFP_OK;
        } else {
            return AFPERR_MISC;
        }
    }

    /* Set mode on EA header file */
    if (set_mode(vol, ea_path(&ea, NULL, 0), ea_header_mode(mode), NULL) != 0) {
        LOG(log_error, logtype_afpd, "ea_chmod_file('%s'): %s", ea_path(&ea, NULL, 0),
            strerror(errno));

        switch (errno) {
        case EPERM:
        case EACCES:
            ret = AFPERR_ACCESS;
            goto exit;

        default:
            ret = AFPERR_MISC;
            goto exit;
        }
    }

    /* Set mode on EA files */
    while (count < ea.ea_count) {
        if ((eaname = ea_path(&ea, (*ea.ea_entries)[count].ea_name, 1)) == NULL) {
            ret = AFPERR_MISC;
            goto exit;
        }

        if (set_mode(vol, eaname, ea_mode(mode), NULL) != 0) {
            LOG(log_error, logtype_afpd, "ea_chmod_file('%s'): %s", eaname,
                strerror(errno));

            switch (errno) {
            case EPERM:
            case EACCES:
                ret = AFPERR_ACCESS;
                goto exit;

            default:
                ret = AFPERR_MISC;
                goto exit;
            }
        }

        count++;
    }

exit:
    saved_errno = errno;

    if ((ea_close(&ea)) != 0) {
        LOG(log_error, logtype_afpd, "ea_chmod_file('%s'): error closing ea handle",
            name);
        return AFPERR_MISC;
    }

    if (ret != AFP_OK) {
        errno = saved_errno;
    }

    return ret;
}

/*!
 * @brief Apply the EA file modes with EPERM tolerance
 *
 * Derive modes for the EA header and each EA file from the data file mode.
 * A missing EA header or EPERM from a mode change counts as success.
 *
 * @param[in] vol   volume holding the file
 * @param[in] name  file whose EA files to change
 * @param[in] mode  new data file mode
 * @param[in] st    data file stat, unused
 * @returns AFP_OK on success, AFPERR_ACCESS when a mode change fails with
 *          EACCES, or AFPERR_MISC on any other reported failure
 */
int ea_chmod_file(const struct vol *vol, const char *name, mode_t mode,
                  struct stat *st _U_)
{
    return ea_chmod_file_impl(vol, name, mode, setfilmode);
}

/*!
 * @brief Apply the EA file modes and report EPERM from a mode change
 *
 * Derive modes for the EA header and each EA file from the data file mode.
 * A missing EA header counts as success.
 *
 * @param[in] vol   volume holding the file
 * @param[in] name  file whose EA files to change
 * @param[in] mode  new data file mode
 * @param[in] st    data file stat, unused
 * @returns AFP_OK on success, AFPERR_ACCESS when the mode setter reports
 *          EPERM or EACCES, or AFPERR_MISC on any other failure
 */
int ea_chmod_file_strict(const struct vol *vol, const char *name, mode_t mode,
                         struct stat *st _U_)
{
    return ea_chmod_file_impl(vol, name, mode, setfilmode_strict);
}

/*!
 * @brief Apply a new directory mode to the EA header file and every EA file
 *
 * The call runs as root throughout, because the .AppleDouble directory may
 * already deny the user access. The header gets ea_header_mode, and each EA
 * file gets ea_mode. A directory without an EA header needs nothing and
 * succeeds.
 *
 * @param[in] vol   volume holding the directory
 * @param[in] name  directory whose EA files to change
 * @param[in] mode  new directory mode
 * @param[in] st    unused
 * @returns AFP_OK, AFPERR_ACCESS on EPERM or EACCES, or AFPERR_MISC on any
 *          other failure
 */
int ea_chmod_dir(const struct vol *vol, const char *name, mode_t mode,
                 struct stat *st _U_)
{
    int ret = AFP_OK;
    unsigned int count = 0;
    const char *eaname;
    struct ea ea;
    LOG(log_debug, logtype_afpd, "ea_chmod_dir('%s')", name);
    /* .AppleDouble already might be inaccesible, so we must run as id 0 */
    become_root();

    /* Open EA stuff */
    if ((ea_open(vol, name, EA_RDWR, &ea)) != 0) {
        /* ENOENT --> no EA files, nothing to do */
        if (errno != ENOENT) {
            ret = AFPERR_MISC;
        }

        unbecome_root();
        return ret;
    }

    /* Set mode on EA header */
    if ((setfilmode(vol, ea_path(&ea, NULL, 0), ea_header_mode(mode), NULL)) != 0) {
        LOG(log_error, logtype_afpd, "ea_chmod_dir('%s'): %s", ea_path(&ea, NULL, 0),
            strerror(errno));

        switch (errno) {
        case EPERM:
        case EACCES:
            ret = AFPERR_ACCESS;
            goto exit;

        default:
            ret = AFPERR_MISC;
            goto exit;
        }
    }

    /* Set mode on EA files */
    while (count < ea.ea_count) {
        eaname = (*ea.ea_entries)[count].ea_name;

        if ((eaname = ea_path(&ea, eaname, 1)) == NULL) {
            ret = AFPERR_MISC;
            goto exit;
        }

        if ((setfilmode(vol, eaname, ea_mode(mode), NULL)) != 0) {
            LOG(log_error, logtype_afpd, "ea_chmod_dir('%s'): %s", eaname, strerror(errno));

            switch (errno) {
            case EPERM:
            case EACCES:
                ret = AFPERR_ACCESS;
                goto exit;

            default:
                ret = AFPERR_MISC;
                goto exit;
            }
        }

        count++;
    }

exit:
    unbecome_root();

    if ((ea_close(&ea)) != 0) {
        LOG(log_error, logtype_afpd, "ea_chmod_dir('%s'): error closing ea handle",
            name);
        return AFPERR_MISC;
    }

    return ret;
}
