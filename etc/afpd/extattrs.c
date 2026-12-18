/*
 * Copyright (C) 2009 Frank Lahm <franklahm@gmail.com>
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
 * @brief The AFP extended attribute commands: FPListExtAttrs, FPGetExtAttr,
 * FPSetExtAttr, and FPRemoveExtAttr
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atalk/adouble.h>
#include <atalk/afp.h>
#include <atalk/afp_util.h>
#include <atalk/ea.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/netatalk_conf.h>
#include <atalk/server_ipc.h>
#include <atalk/util.h>
#include <atalk/vfs.h>

#include "ad_cache.h"
#include "desktop.h"
#include "dircache.h"
#include "directory.h"
#include "extattrs.h"
#include "file.h"
#include "fork.h"
#include "unix.h"
#include "volume.h"

static const char *ea_finderinfo = "com.apple.FinderInfo";
static const char *ea_resourcefork = "com.apple.ResourceFork";


/***************************************
 * AFP funcs
 ****************************************/

/*!
 * @brief FPListExtAttrs: list the extended attribute names of a file or
 * directory
 *
 * The client calls twice, first for the size of all names and then for the
 * names themselves. The dircache entry of an object the cache serves keeps
 * the names from the first read, so the second call and every later list of
 * the object read nothing until the entry sees a change.
 *
 * @param[in]     obj      session object, unused
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, or an AFPERR_* code
 */
int afp_listextattr(AFPObj *obj, char *ibuf, size_t ibuflen _U_, char *rbuf,
                    size_t *rbuflen)
{
    int                 ret, oflag = 0, adflags = 0, fd = -1;
    uint16_t            vid;
    uint16_t            bitmap;
    uint32_t            did, maxreply, tmpattr;
    struct vol          *vol;
    struct dir          *dir;
    struct path         *s_path;
    struct stat         *st;
    struct adouble      ad, *adp = NULL;
    struct ofork	*opened = NULL;
    char                *uname, *FinderInfo;
    char                emptyFinderInfo[32] = { 0 };
    size_t              attrbuflen = 0;
    int                 ad_available = 0;
    char                attrnamebuf[ATTRNAMEBUFSIZ];
    struct dir          *cached;
    struct dir          *entry;
    const char          *names;
    size_t              nameslen = 0;
    *rbuflen = 0;
    ibuf += 2;
    /* Get Bitmap and MaxReplySize first */
    memcpy(&bitmap, ibuf + 6, sizeof(bitmap));
    bitmap = ntohs(bitmap);
    memcpy(&maxreply, ibuf + 14, sizeof(maxreply));
    maxreply = ntohl(maxreply);
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);
    vol = getvolbyvid(vid);

    if (vol == NULL) {
        LOG(log_debug, logtype_afpd, "afp_listextattr: getvolbyvid error: %s",
            strerror(errno));
        return AFPERR_PARAM;
    }

    memcpy(&did, ibuf, sizeof(did));
    ibuf += sizeof(did);
    dir = dirlookup(vol, did);

    if (dir == NULL) {
        LOG(log_debug, logtype_afpd, "afp_listextattr: dirlookup error: %s",
            strerror(errno));
        return afp_errno;
    }

    if (bitmap & kXAttrNoFollow) {
        oflag = O_NOFOLLOW;
    }

    /* Skip Bitmap, ReqCount, StartIndex and maxreply*/
    ibuf += 12;

    /* get name */
    if (NULL == (s_path = cname(vol, dir, &ibuf))) {
        LOG(log_debug, logtype_afpd, "afp_listextattr: cname error: %s",
            AfpErr2name(afp_errno));
        return afp_errno;
    }

    st = &s_path->st;

    if (!s_path->st_valid) {
        /* it's a dir in our cache, we didn't stat it, do it now */
        of_statdir(vol, s_path);
    }

    if (s_path->st_errno != 0) {
        return AFPERR_NOOBJ;
    }

    if (!path_isadir(s_path)
            && !file_readable(obj, s_path->u_name, &s_path->st)) {
        return AFPERR_ACCESS;
    }

    uname = s_path->u_name;
    /*
     * We have to check the FinderInfo for the file, because if they
     * aren't all 0 we must return the synthetic attribute
     * "com.apple.FinderInfo".  Note: the client will never (never
     * seen in traces) request that attribute via FPGetExtAttr !
    */
    adp = &ad;
    ad_init(adp, vol);

    if (path_isadir(s_path)) {
        LOG(log_debug, logtype_afpd, "afp_listextattr(%s): is a dir", uname);
        adflags = ADFLAGS_DIR;
    } else {
        LOG(log_debug, logtype_afpd, "afp_listextattr(%s): is a file", uname);
        opened = of_findname(vol, s_path);

        if (opened) {
            adp = opened->of_ad;
            fd = ad_meta_fileno(adp);
        }
    }

    cached = path_entry(vol, curdir, s_path);
    entry = ea_cache_entry(vol, s_path, oflag, NULL);
    /* a directory the fallback re-addressed from its parent */
    uname = s_path->u_name;

    if (opened) {
        /* Fork-owned adouble — use directly, skip cache.
         * Opportunistically populate cache if not yet loaded.
         * ad_meta_loaded(): a fork open without metadata leaves the
         * adouble's header zeroed — storing it would flip a negative
         * sentinel to a bogus positive entry. */
        ad_available = 1;

        if (cached && cached->dcache_rlen < 0 && ad_meta_loaded(adp)) {
            ad_store_to_cache(adp, cached);
        }
    } else {
        /* No open fork — use ad_metadata_cached() (non-strict) */
        if (ad_metadata_cached(uname, adflags, adp, vol, cached, false,
                               (s_path->st_errno == 0) ? &s_path->st : NULL) != 0) {
            switch (errno) {
            case ENOENT:
                break;

            case EACCES:
                LOG(log_error, logtype_afpd,
                    "afp_listextattr(%s): %s: check resource fork permission?",
                    uname, strerror(errno));
                return AFPERR_ACCESS;

            default:
                LOG(log_error, logtype_afpd, "afp_listextattr(%s): error getting metadata: %s",
                    uname, strerror(errno));
                return AFPERR_MISC;
            }
        } else {
            ad_available = 1;
            /* The ad_metadata_cached function handles ad_close() internally */
        }
    }

    if (ad_available) {
        FinderInfo = ad_entry(adp, ADEID_FINDERI);

        /* Check if FinderInfo equals default and empty FinderInfo*/
        if (FinderInfo && memcmp(FinderInfo, emptyFinderInfo, 32) != 0) {
            /* FinderInfo contains some non 0 bytes -> include "com.apple.FinderInfo" */
            strcpy(attrnamebuf, ea_finderinfo);
            attrbuflen += strlen(ea_finderinfo) + 1;
            LOG(log_debug7, logtype_afpd,
                "afp_listextattr(%s): sending com.apple.FinderInfo", uname);
        }

        /* Now check for Resource fork and add virtual EA "com.apple.ResourceFork" if size > 0 */
        LOG(log_debug7, logtype_afpd, "afp_listextattr(%s): Resource fork size: %llu",
            uname, adp->ad_rlen);

        if (adp->ad_rlen > 0) {
            LOG(log_debug7, logtype_afpd,
                "afp_listextattr(%s): sending com.apple.ResourceFork.", uname);
            strcpy(attrnamebuf + attrbuflen, ea_resourcefork);
            attrbuflen += strlen(ea_resourcefork) + 1;
        }
    }

    names = entry ? ea_cache_names(entry, &nameslen) : NULL;

    if (names) {
        memcpy(attrnamebuf + attrbuflen, names, nameslen);
        attrbuflen += nameslen;
        ret = AFP_OK;
    } else {
        size_t pseudo = attrbuflen;
        ret = vol->vfs->vfs_ea_list(vol, attrnamebuf, &attrbuflen, uname, oflag,
                                    fd);

        if (ret == AFP_OK && entry) {
            ea_cache_store_names(entry, attrnamebuf + pseudo,
                                 attrbuflen - pseudo);
        }
    }

    if (ret != AFP_OK) {
        attrbuflen = 0;

        switch (ret) {
        case AFPERR_BADTYPE:
            /* its a symlink and client requested O_NOFOLLOW */
            LOG(log_debug, logtype_afpd,
                "afp_listextattr(%s): encountered symlink with kXAttrNoFollow", uname);
            ret = AFP_OK;
            break;

        default:
            break;
        }
    }

exit:
    bitmap = htons(bitmap);
    memcpy(rbuf, &bitmap, sizeof(bitmap));
    rbuf += sizeof(bitmap);
    *rbuflen += sizeof(bitmap);
    tmpattr = htonl(attrbuflen);
    memcpy(rbuf, &tmpattr, sizeof(tmpattr));
    rbuf += sizeof(tmpattr);
    *rbuflen += sizeof(tmpattr);

    if (maxreply > 0) {
        memcpy(rbuf, attrnamebuf, attrbuflen);
        *rbuflen += attrbuflen;
    }

    return ret;
}

/*!
 * @brief Read the EA name field of a request and convert the name for the
 *        volume's EA backend
 *
 * The field is a 16-bit length and the name, after a pad byte that brings
 * the cursor to an even address. Native EAs take the name in the volume's
 * charset and AppleDouble EA files in UTF-8, the charsets each backend
 * lists names from.
 *
 * @param[in]     vol    volume
 * @param[in,out] ibuf   cursor at the field, past it on AFP_OK
 * @param[in]     end    end of the request
 * @param[out]    uname  the converted name, terminated
 * @param[in]     size   bytes available at uname
 *
 * @returns AFP_OK, or AFPERR_PARAM for a name over 255 bytes or past the
 *          request's end, and for one that does not convert, converts to
 *          nothing or holds a NUL byte
 */
static int ea_uname(const struct vol *vol, char **ibuf, const char *end,
                    char *uname, size_t size)
{
    const charset_t to = vol->v_vfs_ea == AFPVOL_EA_AD ? CH_UTF8
                         : vol->v_volcharset;
    char *p = *ibuf;
    uint16_t len;
    size_t ulen;

    if ((unsigned long)p & 1) {
        p++;
    }

    /* the length field, then the bytes it counts */
    if (end - p < 2) {
        return AFPERR_PARAM;
    }

    memcpy(&len, p, sizeof(len));
    len = ntohs(len);
    p += sizeof(len);

    if (len > 255 || end - p < len) {
        return AFPERR_PARAM;
    }

    ulen = convert_string(CH_UTF8_MAC, to, p, len, uname, size);

    if (ulen == 0 || ulen == (size_t) -1 || strlen(uname) != ulen) {
        return AFPERR_PARAM;
    }

    *ibuf = p + len;
    return AFP_OK;
}

/*!
 * @brief FPGetExtAttr: return the size or the content of an extended attribute
 *
 * A MaxReplySize of 0 asks for the size only. The name arrives in UTF-8 and
 * converts for the volume's EA backend. For an object the dircache serves,
 * the whole value is read once and kept in the entry, a name the cached list
 * lacks is missing without a read, and the reply is built here: the size
 * word alone for a probe or for a value over MaxReplySize, which is
 * AFPERR_PARAM, the value otherwise. An open fork of the file lends its
 * metadata descriptor to the VFS call. kXAttrNoFollow keeps the call off
 * symlink targets.
 *
 * @param[in]  obj      session object, unused
 * @param[in]  ibuf     request block
 * @param[in]  ibuflen  request block length
 * @param[out] rbuf     reply block
 * @param[out] rbuflen  reply length on return
 * @returns the VFS result, AFPERR_PARAM for an unknown volume or a name
 *          ea_uname() refuses, AFPERR_MISC on a volume without EA support,
 *          AFPERR_NOOBJ for a path that names no object, or the error of the
 *          directory or path lookup
 */
int afp_getextattr(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                   size_t *rbuflen)
{
    const char          *end = ibuf + ibuflen;
    int                 ret, oflag = 0, fd = -1;
    uint16_t            vid, bitmap;
    uint32_t            did, maxreply;
    uint32_t            size;
    char                attruname[256];
    const char          *value;
    size_t              vlen = 0;
    struct dir          *cached;
    struct vol          *vol;
    struct dir          *dir;
    struct path         *s_path;
    struct adouble	ad _U_, *adp = NULL;
    struct ofork	*opened = NULL;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        LOG(log_debug, logtype_afpd, "afp_getextattr: getvolbyvid error: %s",
            strerror(errno));
        return AFPERR_PARAM;
    }

    memcpy(&did, ibuf, sizeof(did));
    ibuf += sizeof(did);

    if (NULL == (dir = dirlookup(vol, did))) {
        LOG(log_debug, logtype_afpd, "afp_getextattr: dirlookup error: %s",
            strerror(errno));
        return afp_errno;
    }

    memcpy(&bitmap, ibuf, sizeof(bitmap));
    bitmap = ntohs(bitmap);
    ibuf += sizeof(bitmap);

    if (bitmap & kXAttrNoFollow) {
        oflag = O_NOFOLLOW;
    }

    /* Skip Offset and ReqCount */
    ibuf += 16;
    /* Get MaxReply */
    memcpy(&maxreply, ibuf, sizeof(maxreply));
    maxreply = ntohl(maxreply);
    ibuf += sizeof(maxreply);

    /* get name */
    if (NULL == (s_path = cname(vol, dir, &ibuf))) {
        LOG(log_debug, logtype_afpd, "afp_getextattr: cname error: %s",
            AfpErr2name(afp_errno));
        return afp_errno;
    }

    if (s_path->st_errno != 0) {
        return AFPERR_NOOBJ;
    }

    if (!path_isadir(s_path)
            && !file_readable(obj, s_path->u_name, &s_path->st)) {
        return AFPERR_ACCESS;
    }

    if ((ret = ea_uname(vol, &ibuf, end, attruname,
                        sizeof(attruname))) != AFP_OK) {
        return ret;
    }

    /* a volume without EA support runs no EA module */
    if (vol->v_vfs_ea == AFPVOL_EA_NONE) {
        return AFPERR_MISC;
    }

    LOG(log_debug, logtype_afpd, "afp_getextattr(%s): EA: %s", s_path->u_name,
        attruname);
    /* write bitmap now */
    bitmap = htons(bitmap);
    memcpy(rbuf, &bitmap, sizeof(bitmap));
    rbuf += sizeof(bitmap);
    *rbuflen += sizeof(bitmap);

    if (path_isadir(s_path)) {
        LOG(log_debug, logtype_afpd, "afp_getextattr(%s): is a dir", s_path->u_name);
    } else {
        LOG(log_debug, logtype_afpd, "afp_getextattr(%s): is a file", s_path->u_name);
        opened = of_findname(vol, s_path);

        if (opened) {
            adp = opened->of_ad;
            fd = ad_meta_fileno(adp);
        }
    }

    cached = ea_cache_entry(vol, s_path, oflag, attruname);
    value = cached ? ea_cache_value(cached, attruname, &vlen) : NULL;

    if (value) {
        size = htonl((uint32_t)vlen);
        memcpy(rbuf, &size, sizeof(size));
        memcpy(rbuf + sizeof(size), value, vlen);
        *rbuflen += sizeof(size) + vlen;
    } else if (cached && ea_cache_absent(cached, attruname)) {
        /* the fresh list lacks the name */
        return ea_absent(vol, rbuf, rbuflen);
    } else if (maxreply == 0 && cached == NULL) {
        return vol->vfs->vfs_ea_getsize(vol, rbuf, rbuflen, s_path->u_name,
                                        oflag, attruname, fd);
    } else {
        /* the whole value, within MAX_EA_SIZE: a probe's size, the fetch,
         * and the fetches after it */
        ret = vol->vfs->vfs_ea_getcontent(vol, rbuf, rbuflen, s_path->u_name,
                                          oflag, attruname,
                                          MAX_EA_SIZE + MAX_REPLY_EXTRA_BYTES,
                                          fd);

        if (ret == AFPERR_PARAM && maxreply == 0) {
            /* a value over MAX_EA_SIZE: the refusal carries the size */
            return AFP_OK;
        }

        if (ret != AFP_OK || *rbuflen < MAX_REPLY_EXTRA_BYTES) {
            return ret;
        }

        vlen = *rbuflen - MAX_REPLY_EXTRA_BYTES;

        if (cached) {
            ea_cache_store_value(cached, attruname, rbuf + sizeof(size), vlen);
        }
    }

    /* MaxReplySize, applied here alone: the size word by itself for a
     * probe, or when the value does not fit */
    if (maxreply == 0 || maxreply < vlen + MAX_REPLY_EXTRA_BYTES) {
        *rbuflen = MAX_REPLY_EXTRA_BYTES;
        return maxreply == 0 ? AFP_OK : AFPERR_PARAM;
    }

    return AFP_OK;
}

/*!
 * @brief Settle the volume and the dircache after an EA write: the
 *        entry's cached names and values go whatever the result, since
 *        ea=ad rewrites its container header on a failed write too; a
 *        successful write stamps the volume's modification time,
 *        refreshes the entry's stat and hints the siblings
 *
 * @param[in] obj     session
 * @param[in] vol     volume of the object
 * @param[in] s_path  the request's path as cname() left it
 * @param[in] ret     the backend's result
 */
static void ea_written(AFPObj *obj, struct vol *vol, struct path *s_path,
                       int ret)
{
    struct dir *cached = path_entry(vol, curdir, s_path);
    struct stat post_st;
    cnid_t hint_cnid;

    if (cached) {
        ea_cache_free(cached);
    }

    if (ret != AFP_OK) {
        return;
    }

    setvoltime(obj, vol);

    if (ostat(s_path->u_name, &post_st, vol_syml_opt(vol)) == 0 && cached) {
        dir_modify(vol, cached, &(struct dir_modify_args) {
            .flags = DCMOD_STAT,
            .st = &post_st,
        });
    }

    hint_cnid = cached ? cached->d_did : CNID_INVALID;

    if (hint_cnid == CNID_INVALID && s_path->u_name) {
        size_t ulen = strnlen(s_path->u_name, CNID_MAX_PATH_LEN);
        hint_cnid = cnid_get(vol->v_cdb, curdir->d_did, s_path->u_name, ulen);
    }

    if (hint_cnid != CNID_INVALID) {
        ipc_send_cache_hint(obj, vol->v_vid, hint_cnid, CACHE_HINT_REFRESH);
    }
}

/*!
 * @brief FPSetExtAttr: create or replace an extended attribute
 *
 * kXAttrCreate and kXAttrReplace map to O_CREAT and O_TRUNC for the VFS call.
 * A value over MAX_EA_SIZE or past the request's end gets AFPERR_PARAM.
 * The dircache entry drops its cached EA names and values whatever the
 * write's result; after a successful write the entry takes the new stat
 * and the other sessions get a refresh hint.
 *
 * @param[in]  obj      session object
 * @param[in]  ibuf     request block
 * @param[in]  ibuflen  request block length
 * @param[out] rbuf     reply block, unused
 * @param[out] rbuflen  0 on return
 * @returns the VFS result, AFPERR_PARAM, also for a name ea_uname() refuses,
 *          AFPERR_VLOCK on a read-only volume, AFPERR_MISC on a volume
 *          without EA support, AFPERR_NOOBJ for a path that names no object,
 *          or the error of the directory or path lookup
 */
int afp_setextattr(AFPObj *obj, char *ibuf, size_t ibuflen,
                   char *rbuf _U_, size_t *rbuflen)
{
    const char          *end = ibuf + ibuflen;
    int                 oflag = 0, ret, fd = -1;
    uint16_t            vid, bitmap;
    uint32_t            did, attrsize;
    char                attruname[256];
    struct vol          *vol;
    struct dir          *dir;
    struct path         *s_path;
    struct adouble	ad _U_, *adp = NULL;
    struct ofork	*opened = NULL;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        LOG(log_debug, logtype_afpd, "afp_setextattr: getvolbyvid error: %s",
            strerror(errno));
        return AFPERR_PARAM;
    }

    if (vol->v_flags & AFPVOL_RO) {
        return AFPERR_VLOCK;
    }

    memcpy(&did, ibuf, sizeof(did));
    ibuf += sizeof(did);

    if (NULL == (dir = dirlookup(vol, did))) {
        LOG(log_debug, logtype_afpd, "afp_setextattr: dirlookup error: %s",
            strerror(errno));
        return afp_errno;
    }

    memcpy(&bitmap, ibuf, sizeof(bitmap));
    bitmap = ntohs(bitmap);
    ibuf += sizeof(bitmap);

    if (bitmap & kXAttrNoFollow) {
        oflag |= O_NOFOLLOW;
    }

    if (bitmap & kXAttrCreate) {
        oflag |= O_CREAT;
    } else if (bitmap & kXAttrReplace) {
        oflag |= O_TRUNC;
    }

    /* Skip Offset */
    ibuf += 8;

    /* get name */
    if (NULL == (s_path = cname(vol, dir, &ibuf))) {
        LOG(log_debug, logtype_afpd, "afp_setextattr: cname error: %s",
            AfpErr2name(afp_errno));
        return afp_errno;
    }

    if (s_path->st_errno != 0) {
        return AFPERR_NOOBJ;
    }

    if (path_isadir(s_path)) {
        LOG(log_debug, logtype_afpd, "afp_setextattr(%s): is a dir", s_path->u_name);
    } else if (!file_readable(obj, s_path->u_name, &s_path->st)) {
        return AFPERR_ACCESS;
    } else {
        LOG(log_debug, logtype_afpd, "afp_setextattr(%s): is a file", s_path->u_name);
        opened = of_findname(vol, s_path);

        if (opened) {
            adp = opened->of_ad;
            fd = ad_meta_fileno(adp);
        }
    }

    if ((ret = ea_uname(vol, &ibuf, end, attruname,
                        sizeof(attruname))) != AFP_OK) {
        return ret;
    }

    if (vol->v_vfs_ea == AFPVOL_EA_NONE) {
        return AFPERR_MISC;
    }

    /* get EA size */
    if ((size_t)(end - ibuf) < sizeof(attrsize)) {
        return AFPERR_PARAM;
    }

    memcpy(&attrsize, ibuf, sizeof(attrsize));
    attrsize = ntohl(attrsize);
    ibuf += sizeof(attrsize);

    /* an oversize value fails, by choice, rather than being cut */
    if (attrsize > MAX_EA_SIZE || (size_t)(end - ibuf) < attrsize) {
        return AFPERR_PARAM;
    }

    LOG(log_debug, logtype_afpd, "afp_setextattr(%s): EA: %s, size: %u",
        s_path->u_name, attruname, attrsize);
    ret = vol->vfs->vfs_ea_set(vol, s_path->u_name, attruname, ibuf, attrsize,
                               oflag, fd);
    ea_written(obj, vol, s_path, ret);
    return ret;
}

/*!
 * @brief FPRemoveExtAttr: remove an extended attribute
 *
 * The dircache entry drops its cached EA names and values whatever the
 * removal's result; after a successful removal the entry takes the new
 * stat and the other sessions get a refresh hint.
 *
 * @param[in]  obj      session object
 * @param[in]  ibuf     request block
 * @param[in]  ibuflen  request block length
 * @param[out] rbuf     reply block, unused
 * @param[out] rbuflen  0 on return
 * @returns the VFS result, AFPERR_PARAM, also for a name ea_uname() refuses,
 *          AFPERR_VLOCK on a read-only volume, AFPERR_MISC on a volume
 *          without EA support, AFPERR_NOOBJ for a path that names no object,
 *          or the error of the directory or path lookup
 */
int afp_remextattr(AFPObj *obj, char *ibuf, size_t ibuflen,
                   char *rbuf _U_, size_t *rbuflen)
{
    const char          *end = ibuf + ibuflen;
    int                 oflag = 0, ret, fd = -1;
    uint16_t            vid, bitmap;
    uint32_t            did;
    char                attruname[256];
    struct vol          *vol;
    struct dir          *dir;
    struct path         *s_path;
    struct adouble	ad _U_, *adp = NULL;
    struct ofork	*opened = NULL;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if (NULL == (vol = getvolbyvid(vid))) {
        LOG(log_debug, logtype_afpd, "afp_remextattr: getvolbyvid error: %s",
            strerror(errno));
        return AFPERR_PARAM;
    }

    if (vol->v_flags & AFPVOL_RO) {
        return AFPERR_VLOCK;
    }

    memcpy(&did, ibuf, sizeof(did));
    ibuf += sizeof(did);

    if (NULL == (dir = dirlookup(vol, did))) {
        LOG(log_debug, logtype_afpd, "afp_remextattr: dirlookup error: %s",
            strerror(errno));
        return afp_errno;
    }

    memcpy(&bitmap, ibuf, sizeof(bitmap));
    bitmap = ntohs(bitmap);
    ibuf += sizeof(bitmap);

    if (bitmap & kXAttrNoFollow) {
        oflag |= O_NOFOLLOW;
    }

    /* get name */
    if (NULL == (s_path = cname(vol, dir, &ibuf))) {
        LOG(log_debug, logtype_afpd, "afp_remextattr: cname error: %s",
            AfpErr2name(afp_errno));
        return afp_errno;
    }

    if (s_path->st_errno != 0) {
        return AFPERR_NOOBJ;
    }

    if (path_isadir(s_path)) {
        LOG(log_debug, logtype_afpd, "afp_remextattr(%s): is a dir", s_path->u_name);
    } else if (!file_readable(obj, s_path->u_name, &s_path->st)) {
        return AFPERR_ACCESS;
    } else {
        LOG(log_debug, logtype_afpd, "afp_remextattr(%s): is a file", s_path->u_name);
        opened = of_findname(vol, s_path);

        if (opened) {
            adp = opened->of_ad;
            fd = ad_meta_fileno(adp);
        }
    }

    if ((ret = ea_uname(vol, &ibuf, end, attruname,
                        sizeof(attruname))) != AFP_OK) {
        return ret;
    }

    if (vol->v_vfs_ea == AFPVOL_EA_NONE) {
        return AFPERR_MISC;
    }

    LOG(log_debug, logtype_afpd, "afp_remextattr(%s): EA: %s", s_path->u_name,
        attruname);
    ret = vol->vfs->vfs_ea_remove(vol, s_path->u_name, attruname, oflag, fd);
    ea_written(obj, vol, s_path, ret);
    return ret;
}
