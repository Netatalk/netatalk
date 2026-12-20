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
 *
 * The permission notice below remains in effect for the material to which
 * it applies. It does not separately license the work of later contributors.
 *
 * Copyright (C) 1990, 1993 Regents of The University of Michigan
 * Copyright (C) 2002 Rafal Lewczuk <rlewczuk@pronet.pl>
 * Copyright (C) 2010 Frank Lahm
 * All Rights Reserved. See COPYRIGHT
 */

/*!
 * @file
 * @brief FPCatSearch implementation
 *
 * This file contains FPCatSearch implementation. FPCatSearch performs
 * file/directory search based on specified criteria. It is used by client
 * to perform fast searches on (propably) big volumes. So, it has to be
 * pretty fast.
 *
 * This implementation bypasses most of adouble/libatalk stuff as long as
 * possible and does a standard filesystem search. It calls higher-level
 * libatalk/afpd functions only when it is really needed, mainly while
 * returning some non-UNIX information or filtering by non-UNIX criteria.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <atalk/adouble.h>
#include <atalk/afp.h>
#include <atalk/cnid.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/netatalk_conf.h>
#include <atalk/unicode.h>
#include <atalk/util.h>

#include "ad_cache.h"
#include "desktop.h"
#include "dircache.h"
#include "directory.h"
#include "file.h"
#include "filedir.h"
#include "fork.h"
#include "unix.h"
#include "volume.h"


struct finderinfo {
    uint32_t f_type;
    uint32_t creator;
    uint16_t attrs;    /*!< File attributes (high 8 bits)*/
    uint16_t label;    /*!< Label (low 8 bits )*/
    char reserved[22]; /*!< Unknown (at least for now...) */
};

typedef char packed_finder[ADEDLEN_FINDERI];

/* Known attributes:
 * 0x04 - has a custom icon
 * 0x20 - name/icon is locked
 * 0x40 - is invisible
 * 0x80 - is alias
 *
 * Known labels:
 * 0x02 - project 2
 * 0x04 - project 1
 * 0x06 - personal
 * 0x08 - cool
 * 0x0a - in progress
 * 0x0c - hot
 * 0x0e - essential
 */

/*! This is our search-criteria structure. */
struct scrit {
    uint32_t rbitmap;          /*!< Request bitmap - which values should we check ? */
    uint16_t fbitmap;          /*!< file bitmap - which values should we return ? */
    uint16_t dbitmap;          /*!< directory bitmap - which values should we return ? */
    uint16_t attr;             /*!< File attributes */
    time_t cdate;              /*!< Creation date */
    time_t mdate;              /*!< Last modification date */
    time_t bdate;              /*!< Last backup date */
    uint32_t pdid;             /*!< Parent DID */
    uint16_t offcnt;           /*!< Offspring count */
    struct finderinfo finfo;   /*!< Finder info */
    char lname[64];            /*!< Long name */
    char utf8name[514];        /*!< UTF8 or UCS2 name
                                * for convert_charset dest_len parameter +2 */
};

/*!
 * Directory tree search is recursive by its nature. But AFP specification
 * requires FPCatSearch to pause after returning n results and be able to
 * resume the search later. So we have to do recursive search using flat
 * (iterative) algorithm and remember all directories to look into in an
 * stack-like structure. The structure below is one item of directory stack.
 *
 */
struct dsitem {
    cnid_t ds_did;          /*!< CNID of this directory           */
    uint32_t ds_checked;    /*!< Have we checked this directory ? */
};


#define DS_BSIZE 128
static int save_cidx = -1; /*!< Saved index of currently scanned directory. */
static struct dsitem *dstack = NULL; /*!< Directory stack data... */
static int dssize = 0;  	         /*!< Directory stack (allocated) size... */
static int dsidx = 0;   	         /*!< First free item index... */
static struct scrit c1, c2;          /*!< search criteria */

struct catsearch_spec_layout {
    size_t fixed_len;
    size_t lname_offset;
    size_t pdinfo_offset;
    int has_lname;
    int has_pdinfo;
};

/*!
 * @brief Add to a specification length without wrapping around
 *
 * @param[in,out] len  length so far
 * @param[in]     add  bytes to add
 * @returns 0, or AFPERR_PARAM when the sum would overflow size_t
 */
static int catsearch_spec_addlen(size_t *len, size_t add)
{
    if (*len > (size_t) -1 - add) {
        return AFPERR_PARAM;
    }

    *len += add;
    return 0;
}

/*!
 * @brief Compute the fixed part of an FPCatSearch specification from the
 * request bitmap
 *
 * Each criterion bit of rbitmap adds the size of its field. The long name and
 * the UTF-8 name add their offset fields and record where those sit. The
 * offspring count bit adds a field only for a search of directories alone.
 * For files alone it means the resource fork length, which adds nothing. With
 * both bitmaps it is an error.
 *
 * @param[in]  fbitmap  file bitmap of the request
 * @param[in]  dbitmap  directory bitmap of the request
 * @param[in]  rbitmap  request bitmap of the criteria
 * @param[out] layout   fixed length and name field offsets
 * @returns 0, AFPERR_BITMAP for an offspring count with both bitmaps, or
 *          AFPERR_PARAM on overflow
 */
static int catsearch_spec_layout(uint16_t fbitmap, uint16_t dbitmap,
                                 uint32_t rbitmap,
                                 struct catsearch_spec_layout *layout)
{
    int ret;
    memset(layout, 0, sizeof(*layout));

    if (rbitmap & (1U << FILPBIT_ATTR)) {
        ret = catsearch_spec_addlen(&layout->fixed_len, sizeof(c1.attr));

        if (ret != 0) {
            return ret;
        }
    }

    if (rbitmap & (1U << FILPBIT_PDID)) {
        ret = catsearch_spec_addlen(&layout->fixed_len, sizeof(c1.pdid));

        if (ret != 0) {
            return ret;
        }
    }

    if (rbitmap & (1U << FILPBIT_CDATE)) {
        ret = catsearch_spec_addlen(&layout->fixed_len, sizeof(uint32_t));

        if (ret != 0) {
            return ret;
        }
    }

    if (rbitmap & (1U << FILPBIT_MDATE)) {
        ret = catsearch_spec_addlen(&layout->fixed_len, sizeof(uint32_t));

        if (ret != 0) {
            return ret;
        }
    }

    if (rbitmap & (1U << FILPBIT_BDATE)) {
        ret = catsearch_spec_addlen(&layout->fixed_len, sizeof(uint32_t));

        if (ret != 0) {
            return ret;
        }
    }

    if (rbitmap & (1U << FILPBIT_FINFO)) {
        ret = catsearch_spec_addlen(&layout->fixed_len, sizeof(packed_finder));

        if (ret != 0) {
            return ret;
        }
    }

    if ((rbitmap & (1U << DIRPBIT_OFFCNT)) != 0) {
        if (fbitmap == 0) {
            ret = catsearch_spec_addlen(&layout->fixed_len, sizeof(c1.offcnt));

            if (ret != 0) {
                return ret;
            }
        } else if (dbitmap != 0) {
            return AFPERR_BITMAP;
        }
    }

    if (rbitmap & (1U << FILPBIT_LNAME)) {
        layout->has_lname = 1;
        layout->lname_offset = layout->fixed_len;
        ret = catsearch_spec_addlen(&layout->fixed_len, sizeof(uint16_t));

        if (ret != 0) {
            return ret;
        }
    }

    if (rbitmap & (1U << FILPBIT_PDINFO)) {
        layout->has_pdinfo = 1;
        layout->pdinfo_offset = layout->fixed_len;
        ret = catsearch_spec_addlen(&layout->fixed_len, 6);

        if (ret != 0) {
            return ret;
        }
    }

    return 0;
}

/*!
 * @brief Check that a specification record holds its fixed part and the names
 * it points to
 *
 * The long name offset must point at a length byte whose name fits in the
 * record. The UTF-8 name offset must leave room for the 4-byte encoding hint,
 * the 2-byte length, and the name. A UTF-8 name length above
 * UTF8FILELEN_EARLY counts as UTF8FILELEN_EARLY.
 *
 * @param[in] spec      specification record, past its length field
 * @param[in] spec_len  length of the record
 * @param[in] layout    layout from catsearch_spec_layout
 * @returns 0, or AFPERR_PARAM when a field lies outside the record
 */
static int catsearch_validate_spec(const unsigned char *spec, size_t spec_len,
                                   const struct catsearch_spec_layout *layout)
{
    size_t offset;
    size_t len;
    uint16_t name_offset;
    uint16_t name_len;

    if (spec_len < layout->fixed_len) {
        return AFPERR_PARAM;
    }

    if (layout->has_lname) {
        offset = spec[layout->lname_offset + 1];

        if (offset >= spec_len) {
            return AFPERR_PARAM;
        }

        len = spec[offset];

        if (len > spec_len - offset - 1) {
            return AFPERR_PARAM;
        }
    }

    if (layout->has_pdinfo) {
        memcpy(&name_offset, spec + layout->pdinfo_offset, sizeof(name_offset));
        name_offset = ntohs(name_offset);

        if ((size_t)name_offset > spec_len
                || spec_len - (size_t)name_offset < 6) {
            return AFPERR_PARAM;
        }

        memcpy(&name_len, spec + name_offset + 4, sizeof(name_len));
        name_len = ntohs(name_len);

        if (name_len > UTF8FILELEN_EARLY) {
            name_len = UTF8FILELEN_EARLY;
        }

        if ((size_t)name_len > spec_len - (size_t)name_offset - 6) {
            return AFPERR_PARAM;
        }
    }

    return 0;
}

/*! @brief Clears directory stack. */
static void clearstack(void)
{
    save_cidx = -1;

    while (dsidx > 0) {
        dsidx--;
    }
}

/*!
 * @brief Push a directory onto the search stack
 *
 * The stack grows in steps of DS_BSIZE entries. A failed growth clears the
 * stack and frees its memory.
 *
 * @param[in] uname  unused
 * @param[in] dir    directory to search later
 * @param[in] pidx   unused
 * @returns 0, or -1 when realloc fails
 */
static int addstack(char *uname _U_, struct dir *dir, int pidx _U_)
{
    struct dsitem *ds;
    struct dsitem *tmpds = NULL;

    /* check if we have some space on stack... */
    if (dsidx >= dssize) {
        dssize += DS_BSIZE;
        tmpds = realloc(dstack, dssize * sizeof(struct dsitem));

        if (tmpds == NULL) {
            clearstack();
            free(dstack);
            return -1;
        }

        dstack = tmpds;
    }

    /* Put a new directory ID on the stack. */
    ds = dstack + dsidx++;
    ds->ds_did = dir->d_did;
    ds->ds_checked = 0;
    return 0;
}

/*!
 * @brief Removes checked items from top of directory stack.
 * @returns index of the first unchecked elements or -1.
 */
static int reducestack(void)
{
    int r;

    if (save_cidx != -1) {
        r = save_cidx;
        save_cidx = -1;
        return r;
    }

    while (dsidx > 0) {
        if (dstack[dsidx - 1].ds_checked) {
            dsidx--;
        } else {
            return dsidx - 1;
        }
    }

    return -1;
}

/*!
 * @brief Get the AppleDouble metadata of a search candidate once
 *
 * A non-NULL adp means an earlier criterion loaded the metadata already. An
 * open fork of the file supplies its adouble, which also fills a dircache
 * entry without metadata. Any other candidate reads through
 * ad_metadata_cached into a static adouble.
 *
 * @param[in]     vol   volume of the search
 * @param[in,out] path  candidate with its stat result, its d_cached memo set
 * @param[in]     adp   metadata from an earlier call, or NULL
 * @returns adp, the adouble of an open fork, the static adouble, or NULL
 *          without metadata
 */
static struct adouble *adl_lkup(struct vol *vol, struct path *path,
                                struct adouble *adp)
{
    static struct adouble ad;
    struct ofork *of;
    int isdir;

    if (adp) {
        return adp;
    }

    isdir  = S_ISDIR(path->st.st_mode);

    if (!isdir && (of = of_findname(vol, path))) {
        /* Fork-owned adouble — use directly, skip cache.
         * Opportunistically populate cache if not yet loaded.
         * ad_meta_loaded(): a fork open without metadata leaves the
         * adouble's header zeroed — storing it would flip a negative
         * sentinel to a bogus positive entry. */
        adp = of->of_ad;
        struct dir *cached = path_resolve_cached_file(vol, path->d_dir, path);

        if (cached && cached->dcache_rlen < 0 && ad_meta_loaded(adp)) {
            ad_store_to_cache(adp, cached);
        }
    } else {
        ad_init(&ad, vol);
        adp = &ad;
        struct dir *cached = isdir ? path->d_dir
                             : path_resolve_cached_file(vol, path->d_dir, path);

        if (ad_metadata_cached(path->u_name, (isdir ? ADFLAGS_DIR : 0),
                               adp, vol, cached, false,
                               (path->st_errno == 0) ? &path->st : NULL) < 0) {
            adp = NULL;
        }

        /* The cached metadata reader handles ad_close() internally */
    }

    return adp;
}

/*!
 * @brief Split packed Finder info into the type, creator, flags, and label that
 * FPCatSearch compares
 *
 * The Finder flags word lands in both attrs and label, attrs masked with
 * 0xff00 and label with 0xff. The search criteria pass through the same
 * split. All fields keep their byte order.
 *
 * @param[out] finfo   unpacked fields
 * @param[in]  buffer  32-byte Finder info
 * @returns finfo
 */
static struct finderinfo *unpack_buffer(struct finderinfo *finfo, char *buffer)
{
    memcpy(&finfo->f_type,  buffer + FINDERINFO_FRTYPEOFF, sizeof(finfo->f_type));
    memcpy(&finfo->creator, buffer + FINDERINFO_FRCREATOFF, sizeof(finfo->creator));
    memcpy(&finfo->attrs,   buffer + FINDERINFO_FRFLAGOFF, sizeof(finfo->attrs));
    memcpy(&finfo->label,   buffer + FINDERINFO_FRFLAGOFF, sizeof(finfo->label));
    /* high 8 bits */
    finfo->attrs &= 0xff00;
    /* low 8 bits */
    finfo->label &= 0xff;
    return finfo;
}

/*!
 * @brief Unpack the Finder info of a search candidate, loading its metadata on
 * first use
 *
 * @param[in]     vol    volume of the search
 * @param[in,out] path   candidate, its d_cached memo set by adl_lkup
 * @param[in,out] adp    metadata of the candidate, loaded through adl_lkup
 * @param[out]    finfo  unpacked fields
 * @param[in]     islnk  nonzero for a symlink, passed to get_finderinfo
 * @returns finfo
 */
static struct finderinfo *
unpack_finderinfo(struct vol *vol, struct path *path, struct adouble **adp,
                  struct finderinfo *finfo, int islnk)
{
    packed_finder  buf;
    void           *ptr;
    *adp = adl_lkup(vol, path, *adp);
    ptr = get_finderinfo(vol, path->u_name, *adp, &buf, islnk);
    return unpack_buffer(finfo, ptr);
}

/*!
 * @brief Set a search candidate's Mac name and the CNID its name needs
 *
 * The file's dircache entry, memoed in the path for getfilparams(), holds the
 * CNID while the candidate's stat shows the entry's inode; any other file
 * gets it from the CNID database.
 *
 * @param[in]     vol   volume of the search
 * @param[in,out] path  candidate, receives its Mac name, and its CNID when
 *                      the name needs one
 * @param[in,out] adp   metadata of the candidate, loaded through adl_lkup
 *                      for a CNID database lookup
 * @returns 1, 0 to skip the file, or -1 when a CNID database reset makes the
 *          search fail
 */
static int crit_mac_name(struct vol *vol, struct path *path,
                         struct adouble **adp)
{
    const struct dir *cached;
    cnid_t id;

    /* first try without id (it's slow to find it) */
    if (path->m_name != NULL
            || (path->m_name = utompath(vol, path->u_name, 0,
                                        utf8_encoding(vol->v_obj))) != NULL) {
        return 1;
    }

    /* retry with the right id */
    cached = path_resolve_cached_file(vol, path->d_dir, path);

    if (cached != NULL && cached->dcache_ino == path->st.st_ino) {
        id = cached->d_did;
    } else {
        *adp = adl_lkup(vol, path, *adp);
        id = get_id(vol, *adp, &path->st, path->d_dir->d_did, path->u_name,
                    (int)strnlen(path->u_name, CNID_MAX_PATH_LEN));
    }

    if (!id) {
        if (CNID_ERRNO() == CNID_ERR_RESET) {
            /* Later entries would get reseeded CNIDs and still be
             * sent in this reply, so fail the search */
            return -1;
        }

        LOG(log_debug, logtype_afpd,
            "crit_mac_name: get_id failed for '%s', skipping file in "
            "search results", path->u_name);
        return 0;
    }

    /* save the id for getfilparm */
    path->id = id;
    path->m_name = utompath(vol, path->u_name, id, utf8_encoding(vol->v_obj));
    return 1;
}

/* -------------------- */
#define CATPBIT_PARTIAL 31
/*!
 * @brief Test a search candidate against the FPCatSearch criteria
 *
 * A directory needs a directory bitmap and a file a file bitmap. Cheap tests
 * run first, the modification date and then the names; the creation and
 * backup dates, the attributes and the Finder info, which need the
 * AppleDouble metadata, follow. A file's Mac name, which may cost a CNID
 * lookup, is made only for a name test and for a match.
 *
 * Each range test uses c1 as the lower bound and c2 as the upper one. Each
 * mask test applies the bits of c2 and expects the value in c1.
 *
 * @param[in]     vol   volume of the search
 * @param[in,out] path  candidate; a match, and a file a name test reads,
 *                      receive the Mac name, and the CNID when the name
 *                      needs one
 * @returns 1 for a match, 0 otherwise, or -1 when a CNID database reset makes
 *          the search fail
 */
static int crit_check(struct vol *vol, struct path *path)
{
    int result = 0;
    uint16_t attr, flags = CONV_PRECOMPOSE;
    struct finderinfo *finfo = NULL, finderinfo;
    struct adouble *adp = NULL;
    time_t c_date, b_date;
    uint32_t ac_date, ab_date;
    /* for convert_charset dest_len parameter +2 */
    static char convbuf[514];
    int islnk;
    int named;
    islnk = S_ISLNK(path->st.st_mode);

    if (S_ISDIR(path->st.st_mode)) {
        if (!c1.dbitmap) {
            return 0;
        }
    } else if (!c1.fbitmap) {
        return 0;
    }

    if ((unsigned)c2.mdate > 0x7fffffff) {
        c2.mdate = 0x7fffffff;
    }

    if ((unsigned)c2.cdate > 0x7fffffff) {
        c2.cdate = 0x7fffffff;
    }

    if ((unsigned)c2.bdate > 0x7fffffff) {
        c2.bdate = 0x7fffffff;
    }

    /* Check for modification date */
    if (c1.rbitmap & (1U << DIRPBIT_MDATE)) {
        if (path->st.st_mtime < c1.mdate || path->st.st_mtime > c2.mdate) {
            goto crit_check_ret;
        }
    }

    /* a name test reads the Mac name */
    if ((c1.rbitmap & ((1U << DIRPBIT_LNAME) | (1U << FILPBIT_PDINFO)))
            && (named = crit_mac_name(vol, path, &adp)) != 1) {
        return named;
    }

    /* Check for filename */
    if (c1.rbitmap & (1U << DIRPBIT_LNAME)) {
        /* m_name is in the session's encoding */
        if ((size_t)(-1) == convert_string(utf8_encoding(vol->v_obj)
                                           ? CH_UTF8_MAC
                                           : vol->v_maccharset,
                                           CH_UCS2, path->m_name, -1,
                                           convbuf, 512)) {
            goto crit_check_ret;
        }

        if (c1.rbitmap & (1U << CATPBIT_PARTIAL)) {
            if (strcasestr_w((ucs2_t *) convbuf, (ucs2_t *) c1.lname) == NULL) {
                goto crit_check_ret;
            }
        } else if (strcasecmp_w((ucs2_t *) convbuf, (ucs2_t *) c1.lname) != 0) {
            goto crit_check_ret;
        }
    }

    if (c1.rbitmap & (1U << FILPBIT_PDINFO)) {
        if ((size_t)(-1) == convert_charset(CH_UTF8_MAC, CH_UCS2, CH_UTF8,
                                            path->m_name, strlen(path->m_name),
                                            convbuf, 512, &flags)) {
            goto crit_check_ret;
        }

        if (c1.rbitmap & (1U << CATPBIT_PARTIAL)) {
            if (strcasestr_w((ucs2_t *) convbuf, (ucs2_t *)c1.utf8name) == NULL) {
                goto crit_check_ret;
            }
        } else if (strcasecmp_w((ucs2_t *)convbuf, (ucs2_t *)c1.utf8name) != 0) {
            goto crit_check_ret;
        }
    }

    /* Check for creation date... */
    if (c1.rbitmap & (1U << DIRPBIT_CDATE)) {
        c_date = path->st.st_mtime;
        adp = adl_lkup(vol, path, adp);

        if (adp && ad_getdate(adp, AD_DATE_CREATE, &ac_date) >= 0) {
            c_date = AD_DATE_TO_UNIX(ac_date);
        }

        if (c_date < c1.cdate || c_date > c2.cdate) {
            goto crit_check_ret;
        }
    }

    /* Check for backup date... */
    if (c1.rbitmap & (1U << DIRPBIT_BDATE)) {
        b_date = path->st.st_mtime;
        adp = adl_lkup(vol, path, adp);

        if (adp && ad_getdate(adp, AD_DATE_BACKUP, &ab_date) >= 0) {
            b_date = AD_DATE_TO_UNIX(ab_date);
        }

        if (b_date < c1.bdate || b_date > c2.bdate) {
            goto crit_check_ret;
        }
    }

    /* Check attributes */
    if ((c1.rbitmap & (1U << DIRPBIT_ATTR)) && c2.attr != 0) {
        if ((adp = adl_lkup(vol, path, adp))) {
            ad_getattr(adp, &attr);

            if ((attr & c2.attr) != c1.attr) {
                goto crit_check_ret;
            }
        } else {
            goto crit_check_ret;
        }
    }

    /* Check file type ID */
    if ((c1.rbitmap & (1U << DIRPBIT_FINFO)) && c2.finfo.f_type != 0) {
        finfo = unpack_finderinfo(vol, path, &adp, &finderinfo, islnk);

        if (finfo->f_type != c1.finfo.f_type) {
            goto crit_check_ret;
        }
    }

    /* Check creator ID */
    if ((c1.rbitmap & (1U << DIRPBIT_FINFO)) && c2.finfo.creator != 0) {
        if (!finfo) {
            finfo = unpack_finderinfo(vol, path, &adp, &finderinfo, islnk);
        }

        if (finfo->creator != c1.finfo.creator) {
            goto crit_check_ret;
        }
    }

    /* Check finder info attributes */
    if ((c1.rbitmap & (1U << DIRPBIT_FINFO)) && c2.finfo.attrs != 0) {
        if (!finfo) {
            finfo = unpack_finderinfo(vol, path, &adp, &finderinfo, islnk);
        }

        if ((finfo->attrs & c2.finfo.attrs) != c1.finfo.attrs) {
            goto crit_check_ret;
        }
    }

    /* Check label */
    if ((c1.rbitmap & (1U << DIRPBIT_FINFO)) && c2.finfo.label != 0) {
        if (!finfo) {
            finfo = unpack_finderinfo(vol, path, &adp, &finderinfo, islnk);
        }

        if ((finfo->label & c2.finfo.label) != c1.finfo.label) {
            goto crit_check_ret;
        }
    }

    /* FIXME: Attributes check ! */
    /* the match needs its Mac name for the reply */
    result = crit_mac_name(vol, path, &adp);
crit_check_ret:
    /* The ad_metadata_cached function closes adp internally for non-fork path.
     * Fork-owned adoubles no longer closed here — managed by of_closefork(). */
    return result;
}

/*!
 * @brief Append one FPCatSearch result record to the reply
 *
 * A record holds its length, the file or directory flag, a filler byte for
 * FPCatSearchExt, and the parameters of the request bitmap, padded to even.
 *
 * @param[in]     obj   session object
 * @param[in]     vol   volume of the search
 * @param[in]     path  matched file or directory
 * @param[in,out] buf   reply cursor, advanced past the record
 * @param[in]     ext   nonzero for FPCatSearchExt
 * @returns 1 for an added record, -1 for a file its user cannot read, or 0
 *          when getfilparams or getdirparams fails
 */
static int rslt_add(const AFPObj *obj, struct vol *vol, struct path *path,
                    char **buf, int ext)
{
    char 		*p = *buf;
    int 		ret;
    size_t		tbuf = 0;
    uint16_t	resultsize;
    int 		isdir = S_ISDIR(path->st.st_mode);

    if (!isdir && !file_readable(obj, path->u_name, &path->st)) {
        return -1;
    }

    /* Skip resultsize */
    if (ext) {
        p += sizeof(resultsize);
    } else {
        p++;
    }

    *p++ = isdir ? (char) FILDIRBIT_ISDIR : FILDIRBIT_ISFILE;    /* IsDir ? */

    if (ext) {
        *p++ = 0;                  /* Pad */
    }

    if (isdir) {
        ret = getdirparams(obj, vol, c1.dbitmap, path, path->d_dir, p, &tbuf);
    } else {
        /* FIXME slow if we need the file ID, we already know it, done ? */
        ret = getfilparams(obj, vol, c1.fbitmap, path, path->d_dir, p, &tbuf, 0);
    }

    if (ret != AFP_OK) {
        return 0;
    }

    /* Make sure entry length is even */
    if (tbuf & 1) {
        *p++ = 0;
        tbuf++;
    }

    if (ext) {
        resultsize = htons(tbuf);
        memcpy(*buf, &resultsize, sizeof(resultsize));
        *buf += tbuf + 4;
    } else {
        **buf = tbuf;
        *buf += tbuf + 2;
    }

    return 1;
}

#define VETO_STR \
        "./../.AppleDouble/.AppleDB/Network Trash Folder/TheVolumeSettingsFolder/TheFindByContentFolder/.AppleDesktop/.Parent/"
#define NUM_ROUNDS 200

/*!
 * @brief Count an entry of a search and tell whether the search pauses
 *
 * Mac OS 9 clients time out on slow commands, so every NUM_ROUNDS entries a
 * call pauses once the clock has left the second the call started in.
 *
 * @param[in,out] rounds  entries left before the next look at the clock
 * @param[in]     start   coarse_time() when the call started
 * @returns true when the search pauses
 */
static bool catsearch_time_up(int *rounds, time_t start)
{
    if (--*rounds > 0) {
        return false;
    }

    *rounds = NUM_ROUNDS;
    return coarse_time() != start;
}

/*!
 * @brief Search the directory tree of a volume for FPCatSearch, resuming at a
 * saved position
 *
 * The criteria come from the globals c1 and c2. A stack of directory IDs
 * replaces recursion, and the open directory and its position survive
 * between calls. A position of 0 starts a new search from dir. Any other
 * position must equal the one that the last call returned.
 *
 * A call pauses after rmatches matches or 448 bytes of results. Every 200
 * entries it also pauses once the clock moved past its start second, because
 * Mac OS 9 clients time out on slow commands. Unreadable directories drop out
 * of the search.
 *
 * @param[in]     obj       session object
 * @param[in]     vol       volume to search
 * @param[in,out] dir       directory to start from
 * @param[in]     rmatches  maximum number of matches to return
 * @param[in,out] pos       catalog position, 0 for a new search
 * @param[out]    rbuf      result records
 * @param[in,out] nrecs     match count, raised for each record added
 * @param[out]    rsize     length of the result records
 * @param[in]     ext       nonzero for FPCatSearchExt
 * @returns AFP_OK after a pause, AFPERR_EOF at the end of the tree,
 *          AFPERR_CATCHNG for a stale position, AFPERR_NFILE, or AFPERR_MISC
 */
static int catsearch(const AFPObj *obj,
                     struct vol *vol,
                     struct dir *dir,
                     int rmatches,
                     uint32_t *pos,
                     char *rbuf,
                     uint32_t *nrecs,
                     int *rsize,
                     int ext)
{
    static uint32_t
    /* Saved position index (ID) - used to remember "position" across FPCatSearch calls */
    cur_pos;
    static DIR
    /* UNIX structure describing currently opened directory. */
    *dirpos;
    /* struct dir of current directory */
    struct dir *currentdir;
    int cidx, r;
    struct dirent *entry;
    int result = AFP_OK;
    int ccr;
    struct path path;
    char *vpath = vol->v_path;
    char *rrbuf = rbuf;
    time_t start_time;
    int num_rounds = NUM_ROUNDS;
    int cwd = -1;
    int error;
    int unlen;

    if (*pos != 0 && *pos != cur_pos) {
        result = AFPERR_CATCHNG;
        goto catsearch_end;
    }

    /* FIXME: Category "offspring count ! */

    /* We need to initialize all mandatory structures/variables and change working directory appropriate... */
    if (*pos == 0) {
        clearstack();

        if (dirpos != NULL) {
            closedir(dirpos);
            dirpos = NULL;
        }

        if (addstack(vpath, dir, -1) == -1) {
            result = AFPERR_MISC;
            goto catsearch_end;
        }

        /* FIXME: Sometimes DID is given by client ! (correct this one above !) */
    }

    /* Save current path */
    if ((cwd = open(".", O_RDONLY)) < 0) {
        result = AFPERR_MISC;
        goto catsearch_end;
    }

    /* So we are beginning... */
    start_time = coarse_time();

    while ((cidx = reducestack()) != -1) {
        /* as a failed movecwd(): a denied folder is passed over */
        if ((currentdir = dirlookup(vol, dstack[cidx].ds_did)) == NULL) {
            errno = afp_errno == AFPERR_ACCESS ? EACCES
                    : afp_errno == AFPERR_NOOBJ ? ENOENT : EIO;
            error = -1;
        } else {
            LOG(log_debug, logtype_afpd,
                "catsearch: current struct dir: \"%s\"",
                cfrombstr(currentdir->d_fullpath));
            error = movecwd(vol, currentdir);
        }

        /* a folder movecwd() could not enter is not listed, as its names
         * would be read where the working directory is not */
        if (!error) {
            /* a self-healing movecwd() replaces a stale entry with curdir */
            currentdir = curdir;

            if (dirpos == NULL) {
                dirpos = opendir(".");
            }

            if (dirpos == NULL) {
                const char *temp = cfrombstr(currentdir->d_fullpath);
                dirpos = opendir(temp);
            }
        }

        if (error || dirpos == NULL) {
            switch (errno) {
            case EACCES:
                dstack[cidx].ds_checked = 1;

                /* the next folder lists from a listing of its own, not the
                 * one a pause left open in this folder */
                if (dirpos != NULL) {
                    closedir(dirpos);
                    dirpos = NULL;
                }

                continue;

            case EMFILE:
            case ENFILE:
            case ENOENT:
                result = AFPERR_NFILE;
                break;

            case ENOMEM:
            case ENOTDIR:
            default:
                result = AFPERR_MISC;
            } /* switch (errno) */

            goto catsearch_end;
        }

        while ((entry = readdir(dirpos)) != NULL) {
            (*pos)++;

            if (!check_dirent(vol, entry->d_name)) {
                continue;
            }

            LOG(log_debug, logtype_afpd, "catsearch(\"%s\"): dirent: \"%s\"",
                cfrombstr(currentdir->d_fullpath), entry->d_name);
            memset(&path, 0, sizeof(path));
            path.u_name = entry->d_name;

            if (of_stat(vol, &path) != 0) {
                switch (errno) {
                case EACCES:
                case ELOOP:
                case ENOENT:
                    continue;

                case ENOTDIR:
                case EFAULT:
                case ENOMEM:
                case ENAMETOOLONG:
                default:
                    result = AFPERR_MISC;
                    goto catsearch_end;
                }
            }

            switch (S_IFMT & path.st.st_mode) {
            case S_IFDIR:

                /* here we can short cut
                   i.e. if in the same loop the parent dir wasn't in the cache
                   ALL dirsearch_byname will fail.
                */
                if (!path.u_name) {
                    /* Skip directory with NULL name */
                    continue;
                }

                unlen = (int)strnlen(path.u_name, CNID_MAX_PATH_LEN);
                path.d_dir = dircache_search_at_stat(vol, currentdir,
                                                     path.u_name, unlen,
                                                     &path.st);

                /* a folder whose entry could not take its stat is left out
                 * with what it holds */
                if (path.d_dir != NULL
                        && path.d_dir->dcache_ino != path.st.st_ino) {
                    continue;
                }

                if (path.d_dir == NULL) {
                    /* path.m_name is set by adddir; the criteria and the
                     * reply read the folder's metadata next */
                    if ((path.d_dir = dir_add_fill(vol, currentdir, &path,
                                                   unlen,
                                                   (c1.rbitmap | c1.dbitmap)
                                                   & DIRPBITS_AD)) == NULL) {
                        result = AFPERR_MISC;
                        goto catsearch_end;
                    }
                }

                path.m_name = cfrombstr(path.d_dir->d_m_name);

                if (addstack(path.u_name, path.d_dir, cidx) == -1) {
                    result = AFPERR_MISC;
                    goto catsearch_end;
                }

                break;

            case S_IFREG:
                path.d_dir = currentdir;
                break;

            default:
                continue;
            }

            ccr = crit_check(vol, &path);

            if (ccr < 0) {
                result = AFPERR_MISC;
                goto catsearch_end;
            }

            /* bit 0 means that criteria has been met */
            if (ccr & 1) {
                r = rslt_add(obj, vol, &path, &rrbuf, ext);

                if (r == 0) {
                    result = AFPERR_MISC;
                    goto catsearch_end;
                }

                if (r > 0) {
                    *nrecs += r;

                    /* Number of matches limit */
                    if (--rmatches == 0) {
                        goto catsearch_pause;
                    }

                    /* Block size limit */
                    if (rrbuf - rbuf >= 448) {
                        goto catsearch_pause;
                    }
                }
            }

            if (catsearch_time_up(&num_rounds, start_time)) {
                result = AFP_OK;
                goto catsearch_pause;
            }
        } /* while ((entry=readdir(dirpos)) != NULL) */

        closedir(dirpos);
        dirpos = NULL;
        dstack[cidx].ds_checked = 1;
    } /* while (current_idx = reducestack()) != -1) */

    /* We have finished traversing our tree. Return EOF here. */
    result = AFPERR_EOF;
    goto catsearch_end;
catsearch_pause:
    cur_pos = *pos;
    save_cidx = cidx;
catsearch_end:
    /* Exiting catsearch: error condition */
    *rsize = rrbuf - rbuf;

    if (cwd != -1) {
        if ((fchdir(cwd)) != 0) {
            LOG(log_debug, logtype_afpd, "error chdiring back: %s", strerror(errno));
        }

        close(cwd);
    }

    return result;
} /* catsearch() */

unsigned int catsearch_db_max_results = 1U << 20;

/* Searches of the database a session keeps paused at once */
#define CATSEARCH_DB_SLOTS 4

/* A search of the database that a position continues */
struct catsearch_db_search {
    uint32_t gen;               /*!< its number in the position, 0 if free */
    uint32_t pos;               /*!< CNIDs taken */
    uint32_t count;             /*!< CNIDs found */
    uint16_t vid;               /*!< volume searched */
    size_t cap;                 /*!< room in cnids */
    cnid_t *cnids;              /*!< the CNIDs, in CNID order */
    char uname[MAXPATHLEN + 1]; /*!< name searched */
};

static struct catsearch_db_search catsearch_db_searches[CATSEARCH_DB_SLOTS];
/* A new search runs here until it pauses, so one that ends in its first
 * reply or walks the volume takes no paused one's slot */
static struct catsearch_db_search catsearch_db_new;
static uint32_t catsearch_db_gen;

/*!
 * @brief Free a search of the database and its slot
 *
 * @param[in,out] s  the search
 */
static void catsearch_db_drop(struct catsearch_db_search *s)
{
    free(s->cnids);
    memset(s, 0, sizeof(*s));
}

/*!
 * @brief Start a new search of the database
 *
 * @returns the search, numbered for the position, the room of its CNIDs kept
 */
static struct catsearch_db_search *catsearch_db_start(void)
{
    struct catsearch_db_search *s = &catsearch_db_new;
    cnid_t *cnids = s->cnids;
    size_t cap = s->cap;
    memset(s, 0, sizeof(*s));
    s->cnids = cnids;
    s->cap = cap;

    if (++catsearch_db_gen == 0) {
        catsearch_db_gen = 1;
    }

    s->gen = catsearch_db_gen;
    return s;
}

/*!
 * @brief Keep a pausing search in a slot, the oldest giving way
 *
 * A search in a slot keeps it; a new one takes a free slot, or that of the
 * search that started first.
 *
 * @param[in,out] s  the search
 * @returns its slot
 */
static struct catsearch_db_search *catsearch_db_keep(
    struct catsearch_db_search *s)
{
    struct catsearch_db_search *slot = &catsearch_db_searches[0];
    cnid_t *cnids;
    size_t cap;

    if (s != &catsearch_db_new) {
        return s;
    }

    for (int i = 1; i < CATSEARCH_DB_SLOTS && slot->gen != 0; i++) {
        if (catsearch_db_searches[i].gen < slot->gen) {
            slot = &catsearch_db_searches[i];
        }
    }

    /* the room of the search that gives way serves the next new one */
    cnids = slot->cnids;
    cap = slot->cap;
    *slot = *s;
    memset(s, 0, sizeof(*s));
    s->cnids = cnids;
    s->cap = cap;
    return slot;
}

/*!
 * @brief Search the CNID database by name for an FPCatSearch request
 *
 * A new search takes the CNIDs of uname from cnid_find_exact(), which folds
 * case and diacritics, so they hold every name crit_check() takes, growing
 * its buffer while the database holds more, up to catsearch_db_max_results;
 * a name of more files walks the volume through catsearch(), one walk a
 * session, as a partial name does. The search covers all of the volume. Each
 * call resolves, stats and tests the next CNIDs against c1 and c2, and pauses
 * after rmatches matches, 448 bytes of results, or as catsearch_time_up()
 * says. A CNID that fails to resolve, or whose file is gone, drops out. The
 * position holds the CNIDs taken and the search's number, so it continues
 * only the search of its volume and name. A search takes one of
 * CATSEARCH_DB_SLOTS slots when it first pauses, the one that started first
 * giving way, and frees it when it ends, at its last CNID or by a failure.
 *
 * @param[in]     obj       session object
 * @param[in]     vol       volume to search
 * @param[in]     uname     name on disk to look up
 * @param[in]     rmatches  maximum number of matches to return
 * @param[in,out] catpos    catalog position, all 0 for a new search
 * @param[out]    rbuf      result records
 * @param[in,out] nrecs     match count, raised for each record added
 * @param[out]    rsize     length of the result records
 * @param[in]     ext       nonzero for FPCatSearchExt
 * @returns AFP_OK after a pause, AFPERR_EOF after the last CNID, AFPERR_CATCHNG
 *          for a stale position, or AFPERR_MISC
 */
static int catsearch_db(const AFPObj *obj,
                        struct vol *vol,
                        const char *uname,
                        int rmatches,
                        uint32_t catpos[4],
                        char *rbuf,
                        uint32_t *nrecs,
                        int *rsize,
                        int ext)
{
    struct catsearch_db_search *s = NULL;
    int ccr, r;
    int result = AFP_OK;
    int num_rounds = NUM_ROUNDS;
    time_t start_time = coarse_time();
    struct path path;
    char *rrbuf = rbuf;
    LOG(log_debug, logtype_afpd, "catsearch_db(req pos: %u, search: %u): "
                                 "{name: %s}", catpos[0], catpos[1], uname);

    /* search number 0: the walk of a name with more files than a search holds */
    if (catpos[0] != 0 && catpos[1] == 0) {
        return catsearch(obj, vol, vol->v_root, rmatches, &catpos[0], rbuf,
                         nrecs, rsize, ext);
    }

    if (catpos[0] != 0) {
        for (int i = 0; i < CATSEARCH_DB_SLOTS && s == NULL; i++) {
            const struct catsearch_db_search *t = &catsearch_db_searches[i];

            if (t->gen == catpos[1] && t->pos == catpos[0]
                    && t->vid == vol->v_vid && strcmp(t->uname, uname) == 0) {
                s = &catsearch_db_searches[i];
            }
        }

        if (s == NULL) {
            result = AFPERR_CATCHNG;
            goto catsearch_end;
        }
    } else {
        size_t want = MIN(CNID_FIND_MIN_RESULTS, catsearch_db_max_results);
        bool more;
        int found = 0;
        s = catsearch_db_start();
        s->vid = vol->v_vid;
        strlcpy(s->uname, uname, sizeof(s->uname));

        do {
            if (want > s->cap) {
                cnid_t *grown = realloc(s->cnids, want * sizeof(*s->cnids));

                if (grown == NULL) {
                    result = AFPERR_MISC;
                    goto catsearch_done;
                }

                s->cnids = grown;
                s->cap = want;
            }

            AFP_CNID_START("cnid_find_exact");
            found = cnid_find_exact(vol->v_cdb, uname, strlen(uname), s->cnids,
                                    s->cap * sizeof(*s->cnids), &more);
            AFP_CNID_DONE();

            if (found == -1) {
                result = AFPERR_MISC;
                goto catsearch_done;
            }

            want = MIN(s->cap * 8, catsearch_db_max_results);
        } while (more && want > s->cap);

        if (more) {
            LOG(log_note, logtype_afpd,
                "catsearch_db: more than %u files are named \"%s\", and the "
                "search walks the volume", catsearch_db_max_results, uname);
            catsearch_db_drop(s);
            catpos[1] = 0;
            return catsearch(obj, vol, vol->v_root, rmatches, &catpos[0], rbuf,
                             nrecs, rsize, ext);
        }

        s->count = (uint32_t)found;
    }

    while (s->pos < s->count) {
        char *name;
        cnid_t cnid, did;
        char resolvebuf[12 + MAXPATHLEN + 1];
        struct dir *dir;
        cnid = s->cnids[s->pos++];
        did = cnid;
        AFP_CNID_START("cnid_resolve");
        name = cnid_resolve(vol->v_cdb, &did, resolvebuf, 12 + MAXPATHLEN + 1);
        AFP_CNID_DONE();

        if (name == NULL) {
            goto next;
        }

        LOG(log_debug, logtype_afpd, "catsearch_db: {pos: %u, name:%s, cnid: %u}",
            s->pos - 1, name, ntohl(cnid));

        if ((dir = dirlookup(vol, did)) == NULL) {
            goto next;
        }

        if (movecwd(vol, dir) < 0) {
            goto next;
        }

        /* a self-healing movecwd() replaces a stale entry with curdir */
        dir = curdir;
        memset(&path, 0, sizeof(path));
        path.u_name = name;
        path.m_name = utompath(vol, name, cnid, utf8_encoding(vol->v_obj));

        if (of_stat(vol, &path) != 0) {
            switch (errno) {
            /* a file removed outside AFP leaves its row; a walk would not
             * find it either */
            case ENOENT:
            case EACCES:
            case ELOOP:
                goto next;

            default:
                result = AFPERR_MISC;
                goto catsearch_done;
            }
        }

        /* For files path.d_dir is the parent dir, for dirs its the dir itself */
        if (S_ISDIR(path.st.st_mode)) {
            dir = dirlookup(vol, cnid);

            /* the stat was taken where the row names the folder: an entry
             * that names another place has no stat here unless it holds
             * the stat's inode, as a folder another session moved does; one
             * the stat re-keyed, let go or does not describe is not the
             * CNID's object */
            if (dir == NULL
                    || (dir->dcache_ino != path.st.st_ino
                        && (dir->d_pdid != did
                            || strcmp(cfrombstr(dir->d_u_name), name) != 0))
                    || !dir_takes_stat(vol, dir, &path.st)) {
                goto next;
            }
        }

        path.d_dir = dir;
        LOG(log_maxdebug, logtype_afpd, "catsearch_db: dir: %s, cwd: %s, name: %s",
            cfrombstr(dir->d_fullpath), getcwdpath(), path.u_name);
        /* At last we can check the search criteria */
        ccr = crit_check(vol, &path);

        if (ccr < 0) {
            result = AFPERR_MISC;
            goto catsearch_done;
        }

        if (ccr & 1) {
            LOG(log_debug, logtype_afpd, "catsearch_db: match: %s/%s",
                getcwdpath(), path.u_name);
            /* bit 1 means that criteria has been met */
            r = rslt_add(obj, vol, &path, &rrbuf, ext);

            if (r == 0) {
                result = AFPERR_MISC;
                goto catsearch_done;
            }

            if (r < 0) {
                goto next;
            }

            *nrecs += r;

            if (--rmatches == 0 || rrbuf - rbuf >= 448) {
                goto catsearch_pause;
            }
        }

next:

        if (catsearch_time_up(&num_rounds, start_time)) {
            goto catsearch_pause;
        }
    } /* while */

    result = AFPERR_EOF;
catsearch_done:
    catsearch_db_drop(s);
    goto catsearch_end;
catsearch_pause:
    s = catsearch_db_keep(s);
    catpos[0] = s->pos;
    catpos[1] = s->gen;
catsearch_end:
    /* Exiting catsearch: error condition */
    *rsize = rrbuf - rbuf;
    LOG(log_debug, logtype_afpd, "catsearch_db(req pos: %u, search: %u)",
        catpos[0], catpos[1]);
    return result;
}

/*!
 * @brief Parse an FPCatSearch or FPCatSearchExt request and run the search
 *
 * The request carries the volume, the match limit, the catalog position, the
 * file and directory bitmaps, the request bitmap, and 2 specification records.
 * The first record holds the values and range minimums, the second the range
 * maximums and masks. FPCatSearch returns only the name and the parent ID. A
 * full UTF-8 name search on a volume with AFPVOL_SEARCHDB uses the CNID
 * database, and every other search walks the tree. The reply starts with the
 * new catalog position, the bitmaps, and the match count.
 *
 * @param[in]  obj      session object
 * @param[in]  ibuf     request block
 * @param[in]  ibuflen  request block length
 * @param[out] rbuf     reply block
 * @param[out] rbuflen  reply length on return
 * @param[in]  ext      nonzero for FPCatSearchExt
 * @returns the search result, AFPERR_BITMAP, or AFPERR_PARAM
 */
static int catsearch_afp(AFPObj *obj _U_, char *ibuf, size_t ibuflen,
                         char *rbuf, size_t *rbuflen, int ext)
{
    struct vol *vol;
    const char *ibuf_start = ibuf;
    uint16_t   vid;
    uint16_t   spec_len;
    uint32_t   rmatches, reserved;
    uint32_t	catpos[4];
    uint32_t   pdid = 0;
    uint32_t   ad_date;
    int ret, rsize;
    uint32_t nrecs = 0;
    unsigned char *spec1, *spec2, *bspec1;
    size_t	len;
    size_t spec_area_len;
    size_t spec2_area_len;
    size_t min_header_len;
    uint16_t spec2_len;
    uint16_t	namelen;
    uint16_t	flags;
    struct catsearch_spec_layout spec_layout;
    char  	    tmppath[256];
    const char  *uname = NULL;
    *rbuflen = 0;
    /*
     * Minimum bytes read before the spec area: fixed header plus the first
     * spec length field (16 bits for CatSearchExt, 8 bits for CatSearch).
     */
    min_header_len = 36 + (ext ? sizeof(spec_len) : 1);

    if (ibuflen < min_header_len) {
        return AFPERR_PARAM;
    }

    memset(&c1, 0, sizeof(c1));
    memset(&c2, 0, sizeof(c2));
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);

    if ((vol = getvolbyvid(vid)) == NULL) {
        return AFPERR_PARAM;
    }

    memcpy(&rmatches, ibuf, sizeof(rmatches));
    rmatches = ntohl(rmatches);
    ibuf += sizeof(rmatches);
    /* FIXME: (rl) should we check if reserved == 0 ? */
    ibuf += sizeof(reserved);
    memcpy(catpos, ibuf, sizeof(catpos));
    ibuf += sizeof(catpos);
    memcpy(&c1.fbitmap, ibuf, sizeof(c1.fbitmap));
    c1.fbitmap = c2.fbitmap = ntohs(c1.fbitmap);
    ibuf += sizeof(c1.fbitmap);
    memcpy(&c1.dbitmap, ibuf, sizeof(c1.dbitmap));
    c1.dbitmap = c2.dbitmap = ntohs(c1.dbitmap);
    ibuf += sizeof(c1.dbitmap);
    memcpy(&c1.rbitmap, ibuf, sizeof(c1.rbitmap));
    c1.rbitmap = c2.rbitmap = ntohl(c1.rbitmap);
    ibuf += sizeof(c1.rbitmap);

    if (!(c1.fbitmap || c1.dbitmap)) {
        return AFPERR_BITMAP;
    }

    if (ext) {
        memcpy(&spec_len, ibuf, sizeof(spec_len));
        spec_len = ntohs(spec_len);
    } else {
        /* with catsearch only name and parent id are allowed */
        c1.fbitmap &= (1U << FILPBIT_LNAME) | (1U << FILPBIT_PDID);
        c1.dbitmap &= (1U << DIRPBIT_LNAME) | (1U << DIRPBIT_PDID);
        spec_len = *(unsigned char *) ibuf;
    }

    len = (size_t)(ibuf - ibuf_start);

    if (len > ibuflen) {
        return AFPERR_PARAM;
    }

    spec_area_len = ibuflen - len;

    if (spec_area_len < sizeof(spec_len)
            || (size_t)spec_len > spec_area_len - sizeof(spec_len)) {
        return AFPERR_PARAM;
    }

    spec2 = (unsigned char *) ibuf + sizeof(spec_len) + spec_len;
    spec2_area_len = spec_area_len - sizeof(spec_len) - spec_len;

    if (spec2_area_len < sizeof(spec2_len)) {
        return AFPERR_PARAM;
    }

    if (ext) {
        memcpy(&spec2_len, spec2, sizeof(spec2_len));
        spec2_len = ntohs(spec2_len);
    } else {
        spec2_len = *spec2;
    }

    if ((size_t)spec2_len > spec2_area_len - sizeof(spec2_len)) {
        return AFPERR_PARAM;
    }

    ret = catsearch_spec_layout(c1.fbitmap, c1.dbitmap, c1.rbitmap, &spec_layout);

    if (ret != 0) {
        return ret;
    }

    ret = catsearch_validate_spec((unsigned char *) ibuf + sizeof(spec_len),
                                  spec_len, &spec_layout);

    if (ret != 0) {
        return ret;
    }

    ret = catsearch_validate_spec(spec2 + sizeof(spec2_len), spec2_len,
                                  &spec_layout);

    if (ret != 0) {
        return AFPERR_PARAM;
    }

    /* Parse file specifications */
    spec1 = (unsigned char *) ibuf;
    spec2 = (unsigned char *) ibuf + spec_len + 2;
    spec1 += 2;
    spec2 += 2;
    bspec1 = spec1;

    /* File attribute bits... */
    if (c1.rbitmap & (1U << FILPBIT_ATTR)) {
        memcpy(&c1.attr, spec1, sizeof(c1.attr));
        spec1 += sizeof(c1.attr);
        memcpy(&c2.attr, spec2, sizeof(c2.attr));
        spec2 += sizeof(c1.attr);
    }

    /* Parent DID */
    if (c1.rbitmap & (1U << FILPBIT_PDID)) {
        memcpy(&c1.pdid, spec1, sizeof(pdid));
        spec1 += sizeof(c1.pdid);
        memcpy(&c2.pdid, spec2, sizeof(pdid));
        spec2 += sizeof(c2.pdid);
    } /* FIXME: PDID - do we demarshall this argument ? */

    /* Creation date */
    if (c1.rbitmap & (1U << FILPBIT_CDATE)) {
        memcpy(&ad_date, spec1, sizeof(ad_date));
        spec1 += sizeof(ad_date);
        c1.cdate = AD_DATE_TO_UNIX(ad_date);
        memcpy(&ad_date, spec2, sizeof(ad_date));
        spec2 += sizeof(ad_date);
        c2.cdate = AD_DATE_TO_UNIX(ad_date);
    }

    /* Modification date */
    if (c1.rbitmap & (1U << FILPBIT_MDATE)) {
        memcpy(&ad_date, spec1, sizeof(ad_date));
        c1.mdate = AD_DATE_TO_UNIX(ad_date);
        spec1 += sizeof(ad_date);
        memcpy(&ad_date, spec2, sizeof(ad_date));
        c2.mdate = AD_DATE_TO_UNIX(ad_date);
        spec2 += sizeof(ad_date);
    }

    /* Backup date */
    if (c1.rbitmap & (1U << FILPBIT_BDATE)) {
        memcpy(&ad_date, spec1, sizeof(ad_date));
        spec1 += sizeof(ad_date);
        c1.bdate = AD_DATE_TO_UNIX(ad_date);
        memcpy(&ad_date, spec2, sizeof(ad_date));
        spec2 += sizeof(ad_date);
        c2.bdate = AD_DATE_TO_UNIX(ad_date);
    }

    /* Finder info */
    if (c1.rbitmap & (1U << FILPBIT_FINFO)) {
        packed_finder buf;
        memcpy(buf, spec1, sizeof(buf));
        unpack_buffer(&c1.finfo, buf);
        spec1 += sizeof(buf);
        memcpy(buf, spec2, sizeof(buf));
        unpack_buffer(&c2.finfo, buf);
        spec2 += sizeof(buf);
    } /* Finder info */

    if ((c1.rbitmap & (1U << DIRPBIT_OFFCNT)) != 0) {
        /* Offspring count - only directories */
        if (c1.fbitmap == 0) {
            memcpy(&c1.offcnt, spec1, sizeof(c1.offcnt));
            c1.offcnt = ntohs(c1.offcnt);
            memcpy(&c2.offcnt, spec2, sizeof(c2.offcnt));
            spec2 += sizeof(c2.offcnt);
            c2.offcnt = ntohs(c2.offcnt);
        } else if (c1.dbitmap == 0) {
            /* resource fork length */
        } else {
            /* error */
            return AFPERR_BITMAP;
        }
    } /* Offspring count/resource fork length */

    /* Long name */
    if (c1.rbitmap & (1U << FILPBIT_LNAME)) {
        /* Get the long filename */
        len = bspec1[spec_layout.lname_offset + 1];
        namelen = bspec1[len];
        memcpy(tmppath, bspec1 + len + 1, namelen);
        tmppath[namelen] = 0;
        len = convert_string(vol->v_maccharset, CH_UCS2, tmppath, -1, c1.lname,
                             sizeof(c1.lname));

        if (len == (size_t)(-1)) {
            return AFPERR_PARAM;
        }
    }

    /* UTF8 Name */
    if (c1.rbitmap & (1U << FILPBIT_PDINFO)) {
        /* offset */
        spec1 = bspec1 + spec_layout.pdinfo_offset;
        memcpy(&namelen, spec1, sizeof(namelen));
        namelen = ntohs(namelen);
        /* Skip Unicode Hint */
        spec1 = bspec1 + namelen + 4;
        /* length */
        memcpy(&namelen, spec1, sizeof(namelen));
        namelen = ntohs(namelen);

        /* Safeguard */
        if (namelen > UTF8FILELEN_EARLY) {
            namelen = UTF8FILELEN_EARLY;
        }

        memcpy(c1.utf8name, spec1 + 2, namelen);
        c1.utf8name[namelen] = 0;

        if ((uname = mtoupath(vol, c1.utf8name, CNID_INVALID,
                              utf8_encoding(obj))) == NULL) {
            return AFPERR_PARAM;
        }

        /* convert charset */
        flags = CONV_PRECOMPOSE;
        len = convert_charset(CH_UTF8_MAC, CH_UCS2, CH_UTF8, c1.utf8name, namelen,
                              c1.utf8name, 512, &flags);

        if (len == (size_t)(-1)) {
            return AFPERR_PARAM;
        }
    }

    /* Call search */
    *rbuflen = 24;

    if ((c1.rbitmap & (1U << FILPBIT_PDINFO))
            && !(c1.rbitmap & (1U << CATPBIT_PARTIAL))
            && (vol->v_flags & AFPVOL_SEARCHDB)) {
        ret = catsearch_db(obj, vol, uname, rmatches, catpos, rbuf + 24,
                           &nrecs, &rsize, ext);
    } else {
        ret = catsearch(obj, vol, vol->v_root, rmatches, &catpos[0], rbuf + 24, &nrecs,
                        &rsize, ext);
    }

    memcpy(rbuf, catpos, sizeof(catpos));
    rbuf += sizeof(catpos);
    c1.fbitmap = htons(c1.fbitmap);
    memcpy(rbuf, &c1.fbitmap, sizeof(c1.fbitmap));
    rbuf += sizeof(c1.fbitmap);
    c1.dbitmap = htons(c1.dbitmap);
    memcpy(rbuf, &c1.dbitmap, sizeof(c1.dbitmap));
    rbuf += sizeof(c1.dbitmap);
    nrecs = htonl(nrecs);
    memcpy(rbuf, &nrecs, sizeof(nrecs));
    rbuf += sizeof(nrecs);
    *rbuflen += rsize;
    return ret;
} /* catsearch_afp */

/*!
 * @brief FPCatSearch: search a volume for files and directories that match the
 * criteria
 *
 * @param[in]  obj      session object
 * @param[in]  ibuf     request block
 * @param[in]  ibuflen  request block length
 * @param[out] rbuf     reply block
 * @param[out] rbuflen  reply length on return
 * @returns the result of catsearch_afp
 */
int afp_catsearch(AFPObj *obj, char *ibuf, size_t ibuflen,
                  char *rbuf, size_t *rbuflen)
{
    return catsearch_afp(obj, ibuf, ibuflen, rbuf, rbuflen, 0);
}

/*!
 * @brief FPCatSearchExt: search a volume for matching files and directories,
 * with the full result bitmaps
 *
 * @param[in]  obj      session object
 * @param[in]  ibuf     request block
 * @param[in]  ibuflen  request block length
 * @param[out] rbuf     reply block
 * @param[out] rbuflen  reply length on return
 * @returns the result of catsearch_afp
 */
int afp_catsearch_ext(AFPObj *obj, char *ibuf, size_t ibuflen,
                      char *rbuf, size_t *rbuflen)
{
    return catsearch_afp(obj, ibuf, ibuflen, rbuf, rbuflen, 1);
}

/* FIXME: we need a clean separation between afp stubs and 'real' implementation */
/* (so, all buffer packing/unpacking should be done in stub, everything else
   should be done in other functions) */
