/*
 * FPExchangeFiles regression tests
 *
 * Copyright (c) 2026 Daniel Markstedt <daniel@mindani.net>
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
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>

#include <atalk/acl.h>
#include <atalk/afp.h>
#include <atalk/cnid.h>
#include <atalk/unicode.h>
#include <atalk/volume.h>

#if defined(__linux__) && defined(HAVE_POSIX_ACLS)
#include <acl/libacl.h>
#endif

#include "afpfunc_helpers.h"
#include "file.h"
#include "subtests_exchange.h"
#include "test.h"

#if defined(__linux__) && defined(HAVE_POSIX_ACLS)
static size_t exchange_path(char *buf, const char *name)
{
    size_t len = strlen(name);
    uint32_t encoding = htonl(kTextEncodingUTF8);
    uint16_t nlen = htons((uint16_t)len);
    buf[0] = 3;
    memcpy(buf + 1, &encoding, sizeof(encoding));
    memcpy(buf + 5, &nlen, sizeof(nlen));
    memcpy(buf + 7, name, len);
    return 7 + len;
}

static int exchange_files(AFPObj *obj, struct vol *vol,
                          const char *source, const char *dest)
{
    char buf[128] = {0};
    char reply[1];
    char *p = buf + 2;
    size_t reply_len = sizeof(reply);
    uint32_t did = DIRDID_ROOT;
    memcpy(p, &vol->v_vid, sizeof(vol->v_vid));
    p += sizeof(vol->v_vid);
    memcpy(p, &did, sizeof(did));
    p += sizeof(did);
    memcpy(p, &did, sizeof(did));
    p += sizeof(did);
    p += exchange_path(p, source);
    p += exchange_path(p, dest);
    return afp_exchangefiles(obj, buf, (size_t)(p - buf), reply, &reply_len);
}
#endif

int utest_exchange_keeps_posix_acls(AFPObj *obj, struct vol *vol)
{
#if defined(__linux__) && defined(HAVE_POSIX_ACLS)
    const char *source = "xacl_source";
    const char *dest = "xacl_dest";
    char source_path[MAXPATHLEN + 1];
    char dest_path[MAXPATHLEN + 1];
    acl_t source_acl = NULL, dest_acl = NULL;
    acl_t after_source = NULL, after_dest = NULL;
    struct stat source_before, dest_before, source_after, dest_after;
    int rc = -1;
    int ret = -1;

    if (snprintf(source_path, sizeof(source_path), "%s/%s", vol->v_path,
                 source) >= (int)sizeof(source_path)
            || snprintf(dest_path, sizeof(dest_path), "%s/%s", vol->v_path,
                        dest) >= (int)sizeof(dest_path)
            || createfile(obj, vol->v_vid, DIRDID_ROOT, source) != AFP_OK
            || createfile(obj, vol->v_vid, DIRDID_ROOT, dest) != AFP_OK) {
        goto out;
    }

    source_acl = acl_from_text("user::rw-\nuser:65534:rwx\n"
                               "group::rwx\nmask::r--\nother::---");
    dest_acl = acl_from_text("user::rw-\nuser:65534:rwx\n"
                             "group::r-x\nmask::r--\nother::---");

    if (source_acl == NULL || dest_acl == NULL) {
        goto out;
    }

    if (acl_set_file(source_path, ACL_TYPE_ACCESS, source_acl) != 0) {
        if (errno == ENOTSUP) {
            ret = TEST_SKIP;
        }

        goto out;
    }

    if (acl_set_file(dest_path, ACL_TYPE_ACCESS, dest_acl) != 0
            || stat(source_path, &source_before) != 0
            || stat(dest_path, &dest_before) != 0) {
        goto out;
    }

    rc = exchange_files(obj, vol, source, dest);
    after_source = acl_get_file(source_path, ACL_TYPE_ACCESS);
    after_dest = acl_get_file(dest_path, ACL_TYPE_ACCESS);

    if (rc == AFP_OK && after_source != NULL && after_dest != NULL
            && acl_cmp(source_acl, after_source) == 0
            && acl_cmp(dest_acl, after_dest) == 0
            && stat(source_path, &source_after) == 0
            && stat(dest_path, &dest_after) == 0
            && source_after.st_ino == dest_before.st_ino
            && dest_after.st_ino == source_before.st_ino
            && (source_after.st_mode & 0777) == 0640
            && (dest_after.st_mode & 0777) == 0640) {
        ret = 0;
    } else {
        fprintf(stderr, "FPExchangeFiles ACL test: result %d or ACL/mode changed\n",
                rc);
        ret = 1;
    }

out:

    if (source_acl) {
        acl_free(source_acl);
    }

    if (dest_acl) {
        acl_free(dest_acl);
    }

    if (after_source) {
        acl_free(after_source);
    }

    if (after_dest) {
        acl_free(after_dest);
    }

    (void)delete (obj, vol->v_vid, DIRDID_ROOT, source);
    (void)delete (obj, vol->v_vid, DIRDID_ROOT, dest);
    return ret;
#else
    (void)obj;
    (void)vol;
    return TEST_SKIP;
#endif
}
