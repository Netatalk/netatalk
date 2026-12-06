/*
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
 *
 * The permission notice below remains in effect for the material to which
 * it applies. It does not separately license the work of later contributors.
 *
 * Copyright (C) 1990,1993 Regents of The University of Michigan.
 * All Rights Reserved.  See COPYRIGHT.
 */

/*!
 * @file
 * @brief Volume commands: FPOpenVol, FPCloseVol, FPGetVolParms, and volume
 * space
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <bstrlib.h>

#ifdef HAVE_INIPARSER_INIPARSER_H
#include <iniparser/iniparser.h>
#else
#include <iniparser.h>
#endif

#include <atalk/adouble.h>
#include <atalk/afp.h>

#ifdef CNID_DB
#include <atalk/cnid.h>
#endif /* CNID_DB*/

#include <atalk/dsi.h>
#include <atalk/ea.h>
#include <atalk/errchk.h>
#include <atalk/fce_api.h>
#include <atalk/globals.h>

#ifdef HAVE_LDAP
#include <atalk/ldapconfig.h>
#endif /* HAVE_LDAP */

#include <atalk/logger.h>
#include <atalk/netatalk_conf.h>
#include <atalk/server_ipc.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/uuid.h>
#include <atalk/vfs.h>
#include <atalk/volume.h>

#ifdef WITH_SPOTLIGHT
#include "etc/spotlight/sl_backends.h"
#endif

#include "acls.h"
#include "dircache.h"
#include "directory.h"
#include "file.h"
#include "fork.h"
#include "hash.h"
#include "mangle.h"
#include "pfd_cache.h"
#include "unix.h"
#include "virtual_icon.h"
#include "volume.h"

/*! Time Machine cache for 60 seconds */
#define TM_USED_CACHETIME 60
#define QUOTA_CACHETIME 10
#define VOLPASSLEN  8

extern int afprun(char *cmd, int *outfd);

/*!
 * @brief Read band-size info from Info.plist XML file of an TM sparsebundle
 *
 * @param[in] bundle_fd  descriptor of the sparsebundle
 * @returns           band-size in bytes, -1 on error
 */
static long long int get_tm_bandsize(int bundle_fd)
{
    int fd = openat(bundle_fd, "Info.plist",
                    O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    FILE *file;
    char buf[512];
    long long int bandsize = -1;

    if (fd < 0) {
        return -1;
    }

    if (fstat(fd, &st) != 0) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    if (!S_ISREG(st.st_mode)) {
        close(fd);
        errno = EINVAL;
        return -1;
    }

    file = fdopen(fd, "r");

    if (file == NULL) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    while (fgets(buf, sizeof(buf), file) != NULL) {
        if (strstr(buf, "band-size") == NULL) {
            continue;
        }

        long long int parsed_bandsize;

        if (fscanf(file, " <integer>%lld</integer>", &parsed_bandsize) == 1) {
            bandsize = parsed_bandsize;
        }

        break;
    }

    int read_error = ferror(file) ? (errno != 0 ? errno : EIO) : 0;
    int close_error = fclose(file);

    if (read_error != 0) {
        errno = read_error;
        return -1;
    }

    if (close_error != 0) {
        return -1;
    }

    if (bandsize <= 0) {
        errno = EINVAL;
        return -1;
    }

    return bandsize;
}

/*!
 * @brief Return number on entries in a directory
 *
 * @param[in] bundle_fd  descriptor of the sparsebundle
 * @returns           number of entries, -1 on error
 */
static long long int get_tm_bands(int bundle_fd)
{
    int fd = openat(bundle_fd, "bands",
                    O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    long long int count = 0;
    DIR *dir;
    const struct dirent *entry;

    if (fd < 0) {
        return -1;
    }

    dir = fdopendir(fd);

    if (dir == NULL) {
        int saved_errno = errno;
        close(fd);
        errno = saved_errno;
        return -1;
    }

    errno = 0;

    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") != 0
                && strcmp(entry->d_name, "..") != 0) {
            count++;
        }

        errno = 0;
    }

    int saved_errno = errno;

    if (closedir(dir) != 0 && saved_errno == 0) {
        return -1;
    }

    if (saved_errno != 0) {
        errno = saved_errno;
        return -1;
    }

    return count;
}

/*!
 * @brief Open a sparsebundle with the current credentials
 *
 * Open relative to the volume descriptor and reject symlinks and a bundle
 * replaced between the ownership check and the open. The bundle opens for
 * search only where the system allows it, so a bundle its reader may search
 * but not list still counts, as it did when the scan opened its contents by
 * path. Opening Info.plist and bands/ through the descriptor still needs
 * search permission on the bundle.
 *
 * @param[in] volume_fd  descriptor of the volume root
 * @param[in] name       sparsebundle entry name
 * @param[in] before     bundle identity before any credential change
 * @returns the bundle descriptor, or -1 with errno set, ESTALE for a bundle
 *          that no longer matches @p before
 */
static int open_tm_bundle(int volume_fd, const char *name,
                          const struct stat *before)
{
    struct stat opened;
    int bundle_fd = openat(volume_fd, name,
                           PFD_OPEN_FLAGS | O_NOFOLLOW | O_CLOEXEC);

    if (bundle_fd < 0) {
        return -1;
    }

    if (fstat(bundle_fd, &opened) != 0) {
        int saved_errno = errno;
        close(bundle_fd);
        errno = saved_errno;
        return -1;
    }

    if (before->st_dev != opened.st_dev || before->st_ino != opened.st_ino
            || before->st_uid != opened.st_uid) {
        close(bundle_fd);
        errno = ESTALE;
        return -1;
    }

    return bundle_fd;
}

/*!
 * @brief Count an open sparsebundle with the current credentials
 *
 * Info.plist and bands/ are opened relative to the bundle descriptor, so the
 * current credentials need search permission on the bundle and read access
 * to its contents, but none on the volume root.
 *
 * @param[in] bundle_fd  descriptor of the sparsebundle
 * @param[out] bundle_used  estimated usage in bytes
 * @param[out] step      operation for error reporting
 * @returns 0 on success, -1 when the bundle cannot be counted
 */
static int count_tm_bundle(int bundle_fd, VolSpace *bundle_used,
                           const char **step)
{
    *step = "read Info.plist";
    long long int bandsize = get_tm_bandsize(bundle_fd);

    if (bandsize <= 0) {
        return -1;
    }

    *step = "read bands directory";
    long long int bands = get_tm_bands(bundle_fd);

    if (bands < 0) {
        return -1;
    }

    if (bands > 1 && (VolSpace)(bands - 1) > UINT64_MAX / (VolSpace)bandsize) {
        *step = "calculate bundle usage";
        errno = EOVERFLOW;
        return -1;
    }

    *bundle_used = bands > 0 ? (VolSpace)(bands - 1) * (VolSpace)bandsize : 0;
    return 0;
}

/*!
 * @brief Count a sparsebundle as the session user or the bundle owner
 *
 * A non-root session tries its own credentials first and retries as the
 * owner after a permission denial if the server can switch users. A root
 * session uses the owner's credentials for foreign-owned bundles.
 *
 * For the owner, root opens the bundle and the owner reads its contents
 * through that descriptor. The owner may be unable to search the volume
 * root, which the session reaches through its force group or its own groups.
 * Where root is refused, as on a root-squashed export, the owner opens the
 * bundle itself.
 *
 * @param[in] volume_fd  descriptor of the volume root
 * @param[in] name       sparsebundle entry name
 * @param[out] bundle_used  estimated usage in bytes, zero for a regular file
 * @returns 0 on success, -1 when the bundle cannot be counted
 */
static int get_tm_bundle_used(int volume_fd, const char *name,
                              VolSpace *bundle_used)
{
    struct stat before;
    const char *step = "stat bundle";
    int ret = -1;
    int saved_errno;

    if (fstatat(volume_fd, name, &before, AT_SYMLINK_NOFOLLOW) != 0) {
        goto out;
    }

    if (S_ISREG(before.st_mode)) {
        *bundle_used = 0;
        return 0;
    }

    if (!S_ISDIR(before.st_mode)) {
        errno = EINVAL;
        goto out;
    }

    uid_t session_uid = geteuid();
    bool other_owner = session_uid != before.st_uid;

    if (session_uid != 0 || !other_owner) {
        step = "open bundle";
        int session_fd = open_tm_bundle(volume_fd, name, &before);

        if (session_fd >= 0) {
            ret = count_tm_bundle(session_fd, bundle_used, &step);
            saved_errno = errno;
            close(session_fd);
            errno = saved_errno;
        }

        if (ret == 0 || errno != EACCES || !other_owner) {
            goto out;
        }
    }

    if (getuid() != 0) {
        errno = EACCES;
        goto out;
    }

    become_root();
    step = "open bundle";
    int bundle_fd = open_tm_bundle(volume_fd, name, &before);
    bool owner_opens = bundle_fd < 0 && errno == EACCES;

    if (bundle_fd < 0 && !owner_opens) {
        saved_errno = errno;
    } else {
        gid_t saved_egid;
        step = "switch to bundle owner";

        if (become_owner(before.st_uid, &saved_egid) == 0) {
            if (owner_opens) {
                step = "open bundle";
                bundle_fd = open_tm_bundle(volume_fd, name, &before);
            }

            if (bundle_fd >= 0) {
                ret = count_tm_bundle(bundle_fd, bundle_used, &step);
            }

            saved_errno = errno;
            unbecome_owner(saved_egid);
        } else {
            saved_errno = errno;
        }
    }

    if (bundle_fd >= 0) {
        close(bundle_fd);
    }

    unbecome_root();
    errno = saved_errno;
out:

    if (ret != 0) {
        saved_errno = errno;
        LOG(log_error, logtype_afpd, "get_tm_used(\"%s\"): %s: %s",
            name, step, strerror(saved_errno));
        errno = saved_errno;
    }

    return ret;
}

/*!
 * @brief Check whether a directory entry name is a sparsebundle name
 *
 * Requires a non-empty stem followed by the full ".sparsebundle"
 * extension, so that entries such as "foosparsebundle" or a bare
 * ".sparsebundle" are not treated as Time Machine bundles.
 *
 * @param[in] name  directory entry name
 * @returns         true if name matches "^.+\.sparsebundle$"
 */
static bool is_tm_bundle_name(const char *name)
{
    static const char suffix[] = ".sparsebundle";
    const size_t suffix_len = sizeof(suffix) - 1;
    size_t name_len = strlen(name);

    return name_len > suffix_len
           && strcmp(name + name_len - suffix_len, suffix) == 0;
}

/*!
 * @brief Calculate used size of a TimeMachine volume
 *
 * This assumes that the volume is used only for TimeMachine.
 *
 * 1. readdir(path of volume)
 * 2. for every element that matches regex "\(.+\)\.sparsebundle$" :
 * 3. parse "\1.sparsebundle/Info.plist" and read the band-size XML key integer value
 * 4. readdir "\1.sparsebundle/bands/" counting files
 * 5. calculate used size as: (file_count - 1) * band-size
 *
 * The result of the calculation is returned in "volume->v_tm_used".
 * "volume->v_appended" gets reset to 0.
 * "volume->v_tm_cachetime" is updated with the current second after a
 * successful scan.
 *
 * "volume->v_tm_used" is cached for TM_USED_CACHETIME seconds and updated by
 * "volume->v_appended". The latter is increased by X every time the client
 * appends X bytes to a file (in fork.c).
 *
 * @param vol     (rw) volume to calculate
 * @returns       0 on success, -1 on error
 */
static int get_tm_used(struct vol *vol)
{
    VolSpace used = 0;
    VolSpace bundle_used;
    DIR *dir = NULL;
    const struct dirent *entry;
    time_t now = coarse_time();

    if (vol->v_tm_cachetime
            && ((vol->v_tm_cachetime + TM_USED_CACHETIME) >= now)) {
        /* saturate: a wrapped total would report the whole limit as free */
        volspace_add(&vol->v_tm_used, vol->v_appended);
        vol->v_appended = 0;
        LOG(log_debug, logtype_afpd, "getused(\"%s\"): cached: %" PRIu64 " bytes",
            vol->v_path, vol->v_tm_used);
        return 0;
    }

    dir = opendir(vol->v_path);

    if (dir == NULL) {
        LOG(log_error, logtype_afpd, "get_tm_used(\"%s\"): %s",
            vol->v_path, strerror(errno));
        return -1;
    }

    int volume_fd = dirfd(dir);

    if (volume_fd < 0) {
        int saved_errno = errno;
        LOG(log_error, logtype_afpd, "get_tm_used(\"%s\"): dirfd: %s",
            vol->v_path, strerror(saved_errno));
        closedir(dir);
        errno = saved_errno;
        return -1;
    }

    errno = 0;

    while ((entry = readdir(dir)) != NULL) {
        if (is_tm_bundle_name(entry->d_name)) {
            if (get_tm_bundle_used(volume_fd, entry->d_name,
                                   &bundle_used) != 0) {
                closedir(dir);
                return -1;
            }

            if (bundle_used > UINT64_MAX - used) {
                LOG(log_error, logtype_afpd,
                    "get_tm_used(\"%s\"): usage overflow", vol->v_path);
                closedir(dir);
                errno = EOVERFLOW;
                return -1;
            }

            used += bundle_used;
            LOG(log_debug, logtype_afpd, "getused(\"%s/%s\"): bands: %" PRIu64
                " bytes", vol->v_path, entry->d_name, bundle_used);
        }

        errno = 0;
    }

    if (errno != 0) {
        int saved_errno = errno;
        LOG(log_error, logtype_afpd, "get_tm_used(\"%s\"): readdir: %s",
            vol->v_path, strerror(saved_errno));
        closedir(dir);
        errno = saved_errno;
        return -1;
    }

    closedir(dir);
    vol->v_tm_used = used;
    vol->v_tm_cachetime = now;
    /* the scan counts what was appended before it */
    vol->v_appended = 0;
    LOG(log_debug, logtype_afpd, "getused(\"%s\"): %" PRIu64 " bytes", vol->v_path,
        vol->v_tm_used);
    return 0;
}

#ifndef NO_QUOTA_SUPPORT
/*!
 * @brief Fetch the user's quota into vol->v_qfree and vol->v_qtotal
 *
 * Reuses an answer that arrived within the last QUOTA_CACHETIME seconds. A
 * volume that holds none fetches one: one never fetched, closed since, or
 * whose limited answer a free-space attention dropped.
 *
 * @param[in]     obj    session
 * @param[in,out] vol    volume
 * @param[in]     bsize  filesystem block size
 *
 * @returns AFP_OK, or the error of the fetch
 */
static int getvolquota(const AFPObj *obj, struct vol *vol, uint32_t bsize)
{
    time_t age = coarse_time() - vol->v_qtime;
    int ret;

    if (vol->v_qtime != 0 && age >= 0 && age < QUOTA_CACHETIME) {
        return AFP_OK;
    }

    ret = uquota_getvolspace(obj, vol, &vol->v_qfree, &vol->v_qtotal, bsize);

    if (ret == AFP_OK) {
        vol->v_qtime = coarse_time();
    }

    return ret;
}
#endif /* NO_QUOTA_SUPPORT */

/*!
 * @brief Free and total space of a volume in 32-bit and 64-bit form
 *
 * The values come from statfs, limited by the user quota when one applies,
 * and by the Time Machine size limit of the volume. The 32-bit values cap at
 * 0xffffffff, at 0x7fffffff before AFP 2.2 or with AFPVOL_LIMITSIZE, and at
 * 0x01fffe00 for a ProDOS volume.
 *
 * @param[in]     obj      session object
 * @param[in,out] vol      volume, its space source flag updated
 * @param[out]    bfree    receives the free bytes, capped to 32 bits
 * @param[out]    btotal   receives the total bytes, capped to 32 bits
 * @param[out]    xbfree   receives the free bytes
 * @param[out]    xbtotal  receives the total bytes
 * @param[out]    bsize    receives the block size
 * @returns AFP_OK, AFPERR_PARAM when statfs failed, or AFPERR_MISC when the
 *          Time Machine usage is unknown
 */
static int getvolspace(const AFPObj *obj, struct vol *vol,
                       uint32_t *bfree, uint32_t *btotal,
                       VolSpace *xbfree, VolSpace *xbtotal, uint32_t *bsize)
{
    int         rc;
    uint32_t   maxsize;
#ifndef NO_QUOTA_SUPPORT
    int         spaceflag = AFPVOL_GVSMASK & vol->v_flags;
#endif
    /* report up to 2GB if afp version is < 2.2 (4GB if not) */
    maxsize = (vol->v_flags & AFPVOL_A2VOL) ? 0x01fffe00 :
              (((obj->afp_version < 22) || (vol->v_flags & AFPVOL_LIMITSIZE))
               ? 0x7fffffffL : 0xffffffffL);

    if ((rc = ustatfs_getvolspace(vol, xbfree, xbtotal, bsize)) != AFP_OK) {
        return rc;
    }

#ifndef NO_QUOTA_SUPPORT

    if (spaceflag == AFPVOL_NONE || spaceflag == AFPVOL_UQUOTA) {
        if (getvolquota(obj, vol, *bsize) == AFP_OK) {
            vol->v_flags = (~AFPVOL_GVSMASK & vol->v_flags) | AFPVOL_UQUOTA;
            *xbfree = MIN(*xbfree, vol->v_qfree);
            *xbtotal = MIN(*xbtotal, vol->v_qtotal);
            goto getvolspace_done;
        }
    }

#endif
    vol->v_flags = (~AFPVOL_GVSMASK & vol->v_flags) | AFPVOL_USTATFS;
getvolspace_done:

    if (vol->v_limitsize) {
        if (get_tm_used(vol) != 0) {
            return AFPERR_MISC;
        }

        *xbtotal = MIN(*xbtotal, (vol->v_limitsize * 1024 * 1024));
        *xbfree = MIN(*xbfree, *xbtotal < vol->v_tm_used ? 0 : *xbtotal -
                      vol->v_tm_used);
        LOG(log_debug, logtype_afpd,
            "volparams: total: %" PRIu64 ", used: %" PRIu64 ", free: %" PRIu64 " bytes",
            *xbtotal, vol->v_tm_used, *xbfree);
    }

    *bfree = MIN(*xbfree, maxsize);
    *btotal = MIN(*xbtotal, maxsize);
    return AFP_OK;
}

/*!
 * @brief Set the creation date of a volume, unique among the configured volumes
 *
 * While another volume carries the same creation date, the date moves on by
 * one second and the search starts over.
 *
 * @param[in]     id    volume ID
 * @param[in,out] adp   AppleDouble of the volume root
 * @param[in]     date  creation date as a Unix time
 */
static void vol_setdate(uint16_t id, struct adouble *adp, time_t date)
{
    struct vol  *volume;
    struct vol  *vol = getvolumes();

    for (volume = getvolumes(); volume; volume = volume->v_next) {
        if (volume->v_vid == id) {
            vol = volume;
        } else if ((time_t)(AD_DATE_FROM_UNIX(date)) == volume->v_ctime) {
            date = date + 1;
            /* restart */
            volume = getvolumes();
        }
    }

    vol->v_ctime = AD_DATE_FROM_UNIX(date);
    ad_setdate(adp, AD_DATE_CREATE | AD_DATE_UNIX, date);
}

/*!
 * @brief Is the volume root on a read-only mount or subvolume?
 *
 * Writes nothing: the root's mtime is the volume's change mark. access()
 * judges the real uid, root in afpd, and a root-squashed export or a
 * single-user server refuses it before a read-only mount shows, so
 * statvfs() answers then.
 *
 * @param[in] vol  volume
 *
 * @returns true for a read-only mount or subvolume
 */
static bool root_readonly(const struct vol *vol)
{
    struct statvfs sv;

    if (access(vol->v_path, W_OK) == 0) {
        return false;
    }

    return errno == EROFS
           || (statvfs(vol->v_path, &sv) == 0 && (sv.f_flag & ST_RDONLY));
}

/*!
 * @brief The volume's Mac name as a C string, in the server's Mac charset
 *
 * creatvol() builds the name in that charset; FPGetVolParms sends it, and an
 * AFP 2 root entry holds it.
 *
 * @param[in]  vol  volume
 * @param[out] buf  receives the name, AFPVOL_MACNAMELEN + 1 bytes
 * @returns the name's length, or (size_t) -1 when the conversion fails
 */
size_t vol_macname(const struct vol *vol, char *buf)
{
    return ucs2_to_charset(vol->v_obj->options.maccharset, vol->v_macname,
                           buf, AFPVOL_MACNAMELEN + 1);
}

/*!
 * @brief Append the volume's Mac name to a reply as a Pascal string
 *
 * @param[in]  vol   volume
 * @param[out] data  buffer position for the length byte
 * @returns the position after the name, or NULL when the conversion fails
 */
char *set_vol_macname(const struct vol *vol, char *data)
{
    size_t len = vol_macname(vol, data + 1);

    if (len == 0 || len == (size_t) -1) {
        return NULL;
    }

    *data = (char)len;
    return data + 1 + len;
}

/*!
 * @brief Pack the volume parameters that bitmap selects into buf
 *
 * The call first converts version 2 AppleDouble data of the volume root to
 * the ea layout unless the volume disables that. It then opens or creates the
 * root metadata, and a new root metadata file gets a unique creation date. The
 * attribute word reports read-only state, file IDs, catalog search, UTF-8
 * names, UNIX privileges, Time Machine, extended attributes, ACLs, and case
 * sensitivity. The name always uses the Mac charset.
 *
 * @param[in]  obj     session object
 * @param[in]  bitmap  AFP volume bitmap, VOLPBIT_* bits
 * @param[in]  vol     volume
 * @param[in]  st      stat of the volume root
 * @param[out] buf     reply buffer receiving the parameters
 * @param[out] buflen  receives the bytes written
 * @returns AFP_OK, AFPERR_BITMAP for an unknown bit, AFPERR_PARAM when the
 *          space lookup failed, or AFPERR_MISC
 */
static int getvolparams(const AFPObj *obj, uint16_t bitmap, struct vol *vol,
                        struct stat *st, char *buf, size_t *buflen)
{
    struct adouble  ad;
    int bit = 0, isad = 1;
    uint32_t aint;
    uint16_t ashort;
    uint32_t bfree = 0, btotal = 0, bsize = 0;
    /* extended bytes */
    VolSpace xbfree = 0, xbtotal = 0;
    char *data = NULL;
    char *nameoff = NULL;
    const char *slash = NULL;
    char *ade = NULL;
    LOG(log_debug, logtype_afpd, "getvolparams: Volume '%s'", vol->v_localname);

    /* courtesy of jallison@whistle.com:
     * For MacOS8.x support we need to create the
     * .Parent file here if it doesn't exist. */
    if (!(vol->v_flags & AFPVOL_NOV2TOEACONV)
            && ad_convert(vol->v_path, st, vol, NULL) < 0) {
        LOG(log_warning, logtype_afpd,
            "getvolparams: AppleDouble to EA conversion failed for volume '%s'",
            vol->v_localname);
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, vol->v_path,
                ADFLAGS_HF | ADFLAGS_DIR | ADFLAGS_RDWR | ADFLAGS_CREATE, 0666) != 0) {
        isad = 0;
        vol->v_ctime = AD_DATE_FROM_UNIX(st->st_mtime);
    } else if (ad_get_MD_flags(&ad) & O_CREAT) {
        slash = strrchr(vol->v_path, '/');

        if (slash) {
            slash++;
        } else {
            slash = vol->v_path;
        }

        if (ad_getentryoff(&ad, ADEID_NAME)
                && (ade = ad_entry(&ad, ADEID_NAME)) != NULL) {
            ad_setentrylen(&ad, ADEID_NAME, strlen(slash));
            memcpy(ade, slash, ad_getentrylen(&ad, ADEID_NAME));
        }

        vol_setdate(vol->v_vid, &ad, st->st_mtime);
        ad_flush(&ad);
    } else {
        if (ad_getdate(&ad, AD_DATE_CREATE, &aint) < 0) {
            vol->v_ctime = AD_DATE_FROM_UNIX(st->st_mtime);
        } else {
            vol->v_ctime = aint;
        }
    }

    if ((bitmap & ((1 << VOLPBIT_BFREE) | (1 << VOLPBIT_BTOTAL) |
                   (1 << VOLPBIT_XBFREE) | (1 << VOLPBIT_XBTOTAL) |
                   (1 << VOLPBIT_BSIZE))) != 0) {
        int space_rc = getvolspace(obj, vol, &bfree, &btotal, &xbfree,
                                   &xbtotal, &bsize);

        if (space_rc != AFP_OK) {
            if (isad) {
                ad_close(&ad, ADFLAGS_HF);
            }

            return space_rc;
        }
    }

    data = buf;

    while (bitmap != 0) {
        while ((bitmap & 1) == 0) {
            bitmap = bitmap >> 1;
            bit++;
        }

        switch (bit) {
        case VOLPBIT_ATTR :
            ashort = 0;

            /* check for read-only.
             * NOTE: we don't actually set the read-only flag unless
             *       it's passed in that way as it's possible to mount
             *       a read-write filesystem under a read-only one. */
            if ((vol->v_flags & AFPVOL_RO) || root_readonly(vol)) {
                ashort |= VOLPBIT_ATTR_RO;
            }

            /* prior 2.1 only VOLPBIT_ATTR_RO is defined */
            if (obj->afp_version > 20) {
                if (vol->v_cdb != NULL && (vol->v_cdb->cnid_db_flags & CNID_FLAG_PERSISTENT)) {
                    ashort |= VOLPBIT_ATTR_FILEID;
                }

                ashort |= VOLPBIT_ATTR_CATSEARCH;

                if (obj->afp_version >= 30) {
                    ashort |= VOLPBIT_ATTR_UTF8;

                    if (vol->v_flags & AFPVOL_UNIX_PRIV) {
                        ashort |= VOLPBIT_ATTR_UNIXPRIV;
                    }

                    if (vol->v_flags & AFPVOL_TM) {
                        ashort |= VOLPBIT_ATTR_TM;
                    }

#ifdef HAVE_LDAP

                    if (!ldap_config_valid || vol->v_flags & AFPVOL_NONETIDS) {
                        ashort |= VOLPBIT_ATTR_NONETIDS;
                    }

#else
                    ashort |= VOLPBIT_ATTR_NONETIDS;
#endif

                    if (obj->afp_version >= 32) {
                        if (vol->v_vfs_ea) {
                            ashort |= VOLPBIT_ATTR_EXT_ATTRS;
                        }

                        if (vol->v_flags & AFPVOL_ACLS) {
                            ashort |= VOLPBIT_ATTR_ACLS;
                        }

                        if (vol->v_casefold & AFPVOL_CASESENS) {
                            ashort |= VOLPBIT_ATTR_CASESENS;
                        }
                    }
                }
            }

            ashort = htons(ashort);
            memcpy(data, &ashort, sizeof(ashort));
            data += sizeof(ashort);
            break;

        case VOLPBIT_SIG :
            ashort = htons(AFPVOLSIG_DEFAULT);
            memcpy(data, &ashort, sizeof(ashort));
            data += sizeof(ashort);
            break;

        case VOLPBIT_CDATE :
            aint = vol->v_ctime;
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case VOLPBIT_MDATE :
            if (st->st_mtime > vol->v_mtime) {
                vol->v_mtime = st->st_mtime;
                vol->v_root_stamp = atalk_stat_mtime_timespec(st);
                vol->v_root_foreign = 0;
            }

            aint = AD_DATE_FROM_UNIX(vol->v_mtime);
            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case VOLPBIT_BDATE :
            if (!isad || (ad_getdate(&ad, AD_DATE_BACKUP, &aint) < 0)) {
                aint = AD_DATE_START;
            }

            memcpy(data, &aint, sizeof(aint));
            data += sizeof(aint);
            break;

        case VOLPBIT_VID :
            memcpy(data, &vol->v_vid, sizeof(vol->v_vid));
            data += sizeof(vol->v_vid);
            break;

        case VOLPBIT_BFREE :
            bfree = htonl(bfree);
            memcpy(data, &bfree, sizeof(bfree));
            data += sizeof(bfree);
            break;

        case VOLPBIT_BTOTAL :
            btotal = htonl(btotal);
            memcpy(data, &btotal, sizeof(btotal));
            data += sizeof(btotal);
            break;

        case VOLPBIT_XBFREE :
            xbfree = hton64(xbfree);
            memcpy(data, &xbfree, sizeof(xbfree));
            data += sizeof(xbfree);
            break;

        case VOLPBIT_XBTOTAL :
            xbtotal = hton64(xbtotal);
            memcpy(data, &xbtotal, sizeof(xbtotal));
            data += sizeof(xbfree);
            break;

        case VOLPBIT_NAME :
            nameoff = data;
            data += sizeof(uint16_t);
            break;

        case VOLPBIT_BSIZE:
            /* block size */
            bsize = htonl(bsize);
            memcpy(data, &bsize, sizeof(bsize));
            data += sizeof(bsize);
            break;

        default :
            if (isad) {
                ad_close(&ad, ADFLAGS_HF);
            }

            return AFPERR_BITMAP;
        }

        bitmap = bitmap >> 1;
        bit++;
    }

    if (nameoff) {
        ashort = htons(data - buf);
        memcpy(nameoff, &ashort, sizeof(ashort));

        if ((data = set_vol_macname(vol, data)) == NULL) {
            if (isad) {
                ad_close(&ad, ADFLAGS_HF);
            }

            *buflen = 0;
            return AFPERR_MISC;
        }
    }

    if (isad) {
        ad_close(&ad, ADFLAGS_HF);
    }

    *buflen = data - buf;
    return AFP_OK;
}

/*!
 * @brief Reply with the bitmap and the volume parameters it selects
 *
 * The stat of the volume root also records the device number of the volume.
 *
 * @param[in]     obj      session object
 * @param[in]     bitmap   AFP volume bitmap
 * @param[in,out] vol      volume
 * @param[out]    rbuf     reply block
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, AFPERR_PARAM when the stat failed, or the error of
 *          getvolparams
 */
static int stat_vol(const AFPObj *obj, uint16_t bitmap, struct vol *vol,
                    char *rbuf, size_t *rbuflen)
{
    struct stat st;
    int     ret;
    size_t  buflen;

    if (stat(vol->v_path, &st) < 0) {
        *rbuflen = 0;
        return AFPERR_PARAM;
    }

    /* save the volume device number */
    vol->v_dev = st.st_dev;
    buflen = *rbuflen - sizeof(bitmap);

    if ((ret = getvolparams(obj, bitmap, vol, &st,
                            rbuf + sizeof(bitmap), &buflen)) != AFP_OK) {
        *rbuflen = 0;
        return ret;
    }

    *rbuflen = buflen + sizeof(bitmap);
    bitmap = htons(bitmap);
    memcpy(rbuf, &bitmap, sizeof(bitmap));
    return AFP_OK;
}

/*!
 * @brief FPGetSrvrParms: list the volumes that the user may see, with the
 * server time
 *
 * The call reloads the volume configuration first. A volume appears when its
 * root is a directory that the user may read and search, unless the volume
 * skips that test with AFPVOL_NOSTAT. Each entry carries the password and
 * Apple II flags and the name. The list stops at 255 volumes or 4600 bytes,
 * the reply size at which clients disconnect.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block, unused
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, or AFPERR_PARAM when the server time is unavailable
 */
int afp_getsrvrparms(AFPObj *obj, char *ibuf _U_, size_t ibuflen _U_,
                     char *rbuf, size_t *rbuflen)
{
    struct timeval  tv;
    struct stat     st;
    struct vol      *volume;
    char    *data;
    char        name[AFPVOL_U8MNAMELEN + 1];
    int         vcnt;
    size_t      len;
    uint32_t    aint;
    load_afp_conf_vols(obj, LV_DEFAULT);
    data = rbuf + 5;

    for (vcnt = 0, volume = getvolumes(); volume
            && vcnt < 255; volume = volume->v_next) {
        if (!(volume->v_flags & AFPVOL_NOSTAT)) {
            if (stat(volume->v_path, &st) < 0) {
                LOG(log_info, logtype_afpd, "afp_getsrvrparms(%s): stat: %s",
                    volume->v_path, strerror(errno));
                /* can't access directory */
                continue;
            }

            if (!S_ISDIR(st.st_mode)) {
                /* not a dir */
                continue;
            }

            if (!accessmode_rx(obj, volume, volume->v_path, &st)) {
                /* no r-x access */
                continue;
            }
        }

        if (utf8_encoding(obj)) {
            len = ucs2_to_charset(CH_UTF8_MAC, volume->v_u8mname, name,
                                  sizeof(name));
        } else {
            len = vol_macname(volume, name);
        }

        if (len == (size_t) -1) {
            continue;
        }

        /*
         * There seems to be an undocumented limit on how big our reply can get
         * before the client chokes and closes the connection.
         * Testing with 10.8.4 found the limit at ~4600 bytes. Go figure.
         */
        if (((data + len + 3) - rbuf) > 4600) {
            break;
        }

        /* set password bit if there's a volume password */
        *data = (volume->v_password) ? (char) AFPSRVR_PASSWD : 0;
        /* Apple 2 clients running ProDOS-8 expect one volume to have
           bit 0 of this byte set.  They will not recognize anything
           on the server unless this is the case.  I have not
           completely worked this out, but it's related to booting
           from the server.  Support for that function is a ways
           off.. <shirsch@ibm.net> */
        *data |= (volume->v_flags & AFPVOL_A2VOL) ? AFPSRVR_CONFIGINFO : 0;
        /* UNIX PRIVS BIT ..., OSX doesn't seem to use it, so we don't either */
        *data++ |= 0;
        *data++ = len;
        memcpy(data, name, len);
        data += len;
        vcnt++;
    }

    *rbuflen = data - rbuf;
    data = rbuf;

    if (gettimeofday(&tv, NULL) < 0) {
        LOG(log_error, logtype_afpd, "afp_getsrvrparms: gettimeofday: %s",
            strerror(errno));
        *rbuflen = 0;
        return AFPERR_PARAM;
    }

    aint = AD_DATE_FROM_UNIX(tv.tv_sec);
    memcpy(data, &aint, sizeof(uint32_t));
    data += sizeof(uint32_t);
    *data = vcnt;
    return AFP_OK;
}

/*!
 * @brief Load the volume charset and the Mac charset of a volume
 *
 * The volume charset defaults to UTF8 and the Mac charset to the server
 * setting. A volume charset that only iconv provides logs a warning. A Mac
 * charset that is not a client charset fails.
 *
 * @param[in]     obj     session object
 * @param[in,out] volume  volume whose charsets to set
 * @returns 0, or -1 when a charset failed to load
 */
static int volume_codepage(AFPObj *obj, struct vol *volume)
{
    struct charset_functions *charset;
    /* Codepages */

    if (!volume->v_volcodepage) {
        volume->v_volcodepage = strdup("UTF8");
    }

    if ((charset_t) -1 == (volume->v_volcharset = add_charset(
                                                      volume->v_volcodepage))) {
        LOG(log_error, logtype_afpd, "Setting codepage %s as volume codepage failed",
            volume->v_volcodepage);
        return -1;
    }

    if (NULL == (charset = find_charset_functions(volume->v_volcodepage))
            || charset->flags & CHARSET_ICONV) {
        LOG(log_warning, logtype_afpd,
            "WARNING: volume encoding %s is *not* supported by netatalk, expect problems !!!!",
            volume->v_volcodepage);
    }

    if (!volume->v_maccodepage) {
        volume->v_maccodepage = strdup(obj->options.maccodepage);
    }

    if ((charset_t) -1 == (volume->v_maccharset = add_charset(
                                                      volume->v_maccodepage))) {
        LOG(log_error, logtype_afpd, "Setting codepage %s as mac codepage failed",
            volume->v_maccodepage);
        return -1;
    }

    if (NULL == (charset = find_charset_functions(volume->v_maccodepage))
            || !(charset->flags & CHARSET_CLIENT)) {
        LOG(log_error, logtype_afpd, "Fatal error: mac charset %s not supported",
            volume->v_maccodepage);
        return -1;
    }

    volume->v_kTextEncoding = htonl(charset->kTextEncoding);
    return 0;
}

/*!
 * @brief Open the CNID backend of a volume
 *
 * A volume with AFPVOL_NODEV opens it with CNID_FLAG_NODEV.
 *
 * @param[in]     obj     session object, unused
 * @param[in,out] volume  volume receiving the CNID database
 * @returns 0, or -1 when cnid_open failed
 */
static int volume_openDB(const AFPObj *obj _U_, struct vol *volume)
{
    int flags = 0;

    if (volume->v_flags & AFPVOL_NODEV) {
        flags |= CNID_FLAG_NODEV;
    }

    volume->v_cdb = cnid_open(volume, volume->v_cnidscheme, flags);

    if (! volume->v_cdb) {
        LOG(log_error, logtype_afpd, "Can't open volume \"%s\" CNID backend \"%s\" ",
            volume->v_path, volume->v_cnidscheme);
        return -1;
    }

    return (!volume->v_cdb) ? -1 : 0;
}

/*!
 * @brief Send the names of the open volumes to the master afpd
 *
 * The IPC_VOLUMES message carries the names separated by a comma and a space.
 *
 * @param[in] obj  session object
 */
static void server_ipc_volumes(AFPObj *obj)
{
    struct vol *volume, *vols;
    volume = vols = getvolumes();
    bstring openvolnames = bfromcstr("");
    bool firstvol = true;

    while (volume) {
        if (volume->v_flags & AFPVOL_OPEN) {
            if (!firstvol) {
                bcatcstr(openvolnames, ", ");
            } else {
                firstvol = false;
            }

            bcatcstr(openvolnames, volume->v_localname);
        }

        volume = volume->v_next;
    }

    ipc_child_write(obj, IPC_VOLUMES, blength(openvolnames),
                    bdata(openvolnames));
    bdestroy(openvolnames);
}

/*!
 * @brief FPOpenVol: open a volume and return its parameters
 *
 * The bitmap must include VOLPBIT_VID. The volume name comes in UTF-8 or the
 * Mac charset, and a volume password must match. An open volume only returns
 * its parameters. Otherwise the call runs the preexec command, loads the
 * charsets, creates the dircache entry of the root, holds the root open
 * where ochdir() walks below it, records whether the root's filesystem
 * ignores case, and opens the CNID and Spotlight backends. A failure closes
 * the volume again. The session runs as the user here.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, AFPERR_BITMAP, AFPERR_NOOBJ for an unknown name,
 *          AFPERR_ACCESS for a wrong password, AFPERR_PARAM, also for a
 *          name that is empty, does not convert or holds a NUL byte, or
 *          AFPERR_MISC
 */
int afp_openvol(AFPObj *obj, char *ibuf, size_t ibuflen _U_, char *rbuf,
                size_t *rbuflen)
{
    struct stat st;
    char    *volname;
    struct vol  *volume;
    struct dir  *dir;
    int     len, ret;
    size_t  namelen;
    uint16_t   bitmap;
    char        *vol_uname;
    char        *vol_mname = NULL;
    ibuf += 2;
    memcpy(&bitmap, ibuf, sizeof(bitmap));
    bitmap = ntohs(bitmap);
    ibuf += sizeof(bitmap);
    *rbuflen = 0;

    if ((bitmap & (1 << VOLPBIT_VID)) == 0) {
        return AFPERR_BITMAP;
    }

    len = (unsigned char) * ibuf++;
    volname = obj->oldtmp;

    if (utf8_encoding(obj)) {
        namelen = convert_string(CH_UTF8_MAC, CH_UCS2, ibuf, len, volname,
                                 sizeof(obj->oldtmp));
    } else {
        namelen = convert_string(obj->options.maccharset, CH_UCS2, ibuf, len, volname,
                                 sizeof(obj->oldtmp));
    }

    /* the lookup compares the name only up to its first NUL */
    if (namelen == 0 || namelen == (size_t) -1
            || strlen_w((ucs2_t *) volname) * sizeof(ucs2_t) != namelen) {
        return AFPERR_PARAM;
    }

    ibuf += len;

    /* pad to an even boundary */
    if ((len + 1) & 1) {
        ibuf++;
    }

    load_afp_conf_vols(obj, LV_DEFAULT);

    for (volume = getvolumes(); volume; volume = volume->v_next) {
        if (strcasecmp_w((ucs2_t *) volname, volume->v_name) == 0) {
            break;
        }
    }

    if (volume == NULL) {
        return AFPERR_NOOBJ;
    }

    /* check for a volume password */
    if (volume->v_password && strncmp(ibuf, volume->v_password, VOLPASSLEN)) {
        return AFPERR_ACCESS;
    }

    if (volume->v_flags & AFPVOL_OPEN) {
        /* the volume is already open */
        return stat_vol(obj, bitmap, volume, rbuf, rbuflen);
    }

    if (volume->v_preexec) {
        if ((ret = afprun(volume->v_preexec, NULL)) && volume->v_preexec_close) {
            LOG(log_error, logtype_afpd, "afp_openvol(%s): preexec : %d", volume->v_path,
                ret);
            return AFPERR_MISC;
        }
    }

    if (stat(volume->v_path, &st) < 0) {
        return AFPERR_PARAM;
    }

    volume->v_root_stamp = atalk_stat_mtime_timespec(&st);

    if (chdir(volume->v_path) < 0) {
        return AFPERR_PARAM;
    }

    if (volume_codepage(obj, volume) < 0) {
        ret = AFPERR_MISC;
        goto openvol_err;
    }

    /* initialize volume variables
     * FIXME file size
     */
    if (utf8_encoding(obj)) {
        volume->max_filename = UTF8FILELEN_EARLY;
    } else {
        volume->max_filename = MACFILELEN;
    }

    volume->v_flags |= AFPVOL_OPEN;
    volume->v_cdb = NULL;

    if (utf8_encoding(obj)) {
        len = convert_string_allocate(CH_UCS2, CH_UTF8_MAC, volume->v_u8mname, namelen,
                                      &vol_mname);
    } else {
        len = convert_string_allocate(CH_UCS2, obj->options.maccharset,
                                      volume->v_macname, namelen, &vol_mname);
    }

    if (!vol_mname || len <= 0) {
        ret = AFPERR_MISC;
        goto openvol_err;
    }

    if ((vol_uname = strrchr(volume->v_path, '/')) == NULL) {
        vol_uname = volume->v_path;
    } else if (vol_uname[1] != '\0') {
        vol_uname++;
    }

    if ((dir = dir_new(vol_mname,
                       vol_uname,
                       volume,
                       DIRDID_ROOT_PARENT,
                       DIRDID_ROOT,
                       bfromcstr(volume->v_path),
                       &st)
        ) == NULL) {
        LOG(log_error, logtype_afpd, "afp_openvol(%s): malloc: %s", volume->v_path,
            strerror(errno));
        ret = AFPERR_MISC;
        goto openvol_err;
    }

    volume->v_root = dir;
    volume->v_rootfd = vol_syml_opt(volume) ? ochdir_root(volume->v_path) : -1;
    volume->v_ignorecase = path_ignores_case(volume->v_path);

    if (volume_openDB(obj, volume) < 0) {
        LOG(log_error, logtype_afpd,
            "Fatal error: cannot open CNID or invalid CNID backend for %s: %s",
            volume->v_path, volume->v_cnidscheme);
        ret = AFPERR_MISC;
        goto openvol_err;
    }

#ifdef WITH_SPOTLIGHT

    if (volume->v_flags & AFPVOL_SPOTLIGHT) {
        const char *bname = volume->v_sl_backend_name
                            ? volume->v_sl_backend_name : "cnid";
        volume->v_sl_backend = NULL;
#ifdef SPOTLIGHT_BACKEND_CNID

        if (strcasecmp(bname, "cnid") == 0) {
            volume->v_sl_backend = &sl_cnid_ops;
        }

#endif
#ifdef SPOTLIGHT_BACKEND_LOCALSEARCH

        if (strcasecmp(bname, "localsearch") == 0) {
            volume->v_sl_backend = &sl_localsearch_ops;
        }

#endif
#ifdef SPOTLIGHT_BACKEND_XAPIAN

        if (strcasecmp(bname, "xapian") == 0) {
            volume->v_sl_backend = &sl_xapian_ops;
        }

#endif

        if (volume->v_sl_backend == NULL) {
            LOG(log_warning, logtype_afpd,
                "Unknown or unsupported Spotlight search backend \"%s\" for volume %s, "
                "Spotlight disabled for this volume",
                bname, volume->v_path);
            volume->v_flags &= ~AFPVOL_SPOTLIGHT;
        } else {
            LOG(log_info, logtype_afpd,
                "Volume %s: using \"%s\" Spotlight search backend",
                volume->v_path, volume->v_sl_backend->sbo_name);
        }
    }

#endif /* WITH_SPOTLIGHT */
    virtual_icon_init(volume);
    ret  = stat_vol(obj, bitmap, volume, rbuf, rbuflen);

    if (ret == AFP_OK) {
        /*
         * If you mount a volume twice, the second time the trash appears on
         * the desk-top.  That's because the Mac remembers the DID for the
         * trash (even for volumes in different zones, on different servers).
         * Just so this works better, we prime the DID cache with the trash,
         * fixing the trash at DID 17.
         * FIXME (RL): should it be done inside a CNID backend ? (always returning Trash DID when asked) ?
         */
        if (volume->v_cdb->cnid_db_flags & CNID_FLAG_PERSISTENT) {
            /* FIXME find db time stamp */
            if (cnid_getstamp(volume->v_cdb, volume->v_stamp,
                              sizeof(volume->v_stamp)) < 0) {
                LOG(log_error, logtype_afpd,
                    "afp_openvol(%s): Fatal error: Unable to get stamp value from CNID backend",
                    volume->v_path);
                ret = AFPERR_MISC;
                goto openvol_err;
            }
        }

        const char *msg;
        char option[MAXOPTLEN];
        snprintf(option, sizeof(option), "%s:login message", volume->v_configname);

        if ((msg = iniparser_getstring(obj->iniconfig, option,  NULL)) != NULL) {
            setmessage(msg);
        }

        {
            struct adouble ad;
            ad_init(&ad, volume);

            if (!ad_metadata(".", ADFLAGS_DIR, &ad)) {
                const char *fi = ad_entry(&ad, ADEID_FINDERI);

                if (fi) {
                    uint16_t fflags;
                    memcpy(&fflags, fi + FINDERINFO_FRFLAGOFF, sizeof(fflags));

                    if (fflags & htons(FINDERINFO_NAMELOCKED)) {
                        LOG(log_note, logtype_afpd,
                            "afp_openvol: volume root of \"%s\" has name locked FinderFlag set",
                            volume->v_localname);
                    }
                }

                ad_close(&ad, ADFLAGS_HF);
            }
        }

        /* curdir takes the root on success alone: the error exit frees it */
        curdir = dir;
        free(vol_mname);
        server_ipc_volumes(obj);
        return AFP_OK;
    }

openvol_err:

    if (volume->v_root) {
        dir_free(volume->v_root);
        volume->v_root = NULL;
    }

    if (volume->v_rootfd >= 0) {
        close(volume->v_rootfd);
        volume->v_rootfd = -1;
    }

    volume->v_flags &= ~AFPVOL_OPEN;

    if (volume->v_cdb != NULL) {
        cnid_close(volume->v_cdb);
        volume->v_cdb = NULL;
    }

    free(vol_mname);
    *rbuflen = 0;
    return ret;
}

/*!
 * @brief Identifier of the CNID table of a volume that every afpd process
 * shares
 *
 * The v_vid field differs between processes, so the same value names
 * different volumes in different children. Every child agrees on v_uuid. The
 * tag is the FNV-1a hash of v_uuid, and 0 stays reserved for no tag.
 *
 * @param[in] vol  volume, or NULL
 * @returns the tag, never 0 for a volume with a UUID, or 0 without one
 */
uint32_t cnid_volume_tag(const struct vol *vol)
{
    uint32_t hash = 2166136261u;

    if (!vol || !vol->v_uuid) {
        return 0;
    }

    for (const unsigned char *p = (const unsigned char *)vol->v_uuid; *p; p++) {
        hash ^= *p;
        hash *= 16777619u;
    }

    /* 0 is reserved for "no tag" */
    return hash ? hash : 1;
}

/*!
 * @brief Announce a CNID table reset and end this session
 *
 * Only the session that reset the table sends the hint, because a responder
 * that sent it on would loop between children. AFP has no attention for a
 * recycled ID space, since the protocol promises that IDs stay unique, so the
 * disconnect is the signal. The SIGTERM takes effect between requests, and
 * the request in flight still gets its reply.
 *
 * @param[in] vol  volume whose CNID table the session reset, or NULL
 */
void cnid_volume_reset(const struct vol *vol)
{
    extern AFPObj *AFPobj;

    if (!AFPobj || !vol) {
        return;
    }

    uint32_t tag = cnid_volume_tag(vol);

    if (tag == 0) {
        LOG(log_error, logtype_afpd,
            "cnid_volume_reset: volume '%s' has no UUID, cannot tell other "
            "sessions its CNID table was reset", vol->v_path);
    } else if (ipc_send_cache_hint(AFPobj, vol->v_vid, htonl(tag),
                                   CACHE_HINT_VOLUME_RESET) != 0) {
        LOG(log_error, logtype_afpd,
            "cnid_volume_reset: could not tell other sessions that the CNID "
            "table for volume '%s' was reset; they may serve stale CNIDs until "
            "they reconnect", vol->v_path);
    }

    LOG(log_warning, logtype_afpd,
        "cnid_volume_reset: CNID table for volume '%s' was reset, disconnecting "
        "so the client picks up the rebuilt table", vol->v_path);
    /* Both transports defer, so the session ends between requests: the request
     * in flight is still answered, and callers that could return recycled
     * CNIDs stop their own walk for that reason. */
    raise(SIGTERM);
}

/*!
 * @brief Close a volume and release everything it holds
 *
 * The call closes the forks of the volume and retires its parent descriptor
 * slots, which would otherwise pin directories and match after a reopen. It
 * then purges the dircache entries, frees the root entry, closes the CNID
 * database and the root's descriptor, and runs the postexec command.
 *
 * @param[in]     obj  session object
 * @param[in,out] vol  volume to close, or NULL
 */
void closevol(const AFPObj *obj, struct vol *vol)
{
    if (!vol) {
        return;
    }

    vol->v_flags &= ~AFPVOL_OPEN;
    of_closevol(obj, vol);

    /* the other sessions' polls see a change still due, the forks' sweep
     * included */
    if (vol->v_root_due) {
        (void)utimensat(AT_FDCWD, vol->v_path, NULL, 0);
    }

    vol->v_root_marked = 0;
    vol->v_root_due = 0;
    vol->v_root_foreign = 0;
    vol->v_root_stamp.tv_sec = 0;
    vol->v_root_stamp.tv_nsec = 0;
    vol->v_root_attn = 0;
    vol->v_qtime = 0;
    /* Retire the volume's pfd slots: their O_PATH fds would otherwise
     * outlive the close (pinning directories against unmount), and since
     * struct vol and v_vid persist across logout/re-login a surviving
     * slot would satisfy (vid, did) matches after re-open. */
    pfd_purge_vol(vol->v_vid);
    /* Before v_root is freed, so removals still have a valid volume */
    dircache_purge_vol(vol);
    dir_free(vol->v_root);
    vol->v_root = NULL;

    if (vol->v_rootfd >= 0) {
        close(vol->v_rootfd);
        vol->v_rootfd = -1;
    }

    if (vol->v_cdb != NULL) {
        cnid_close(vol->v_cdb);
        vol->v_cdb = NULL;
    }

    if (vol->v_postexec) {
        afprun(vol->v_postexec, NULL);
    }
}

/*!
 * @brief Close every open volume of the session, from the root directory
 *
 * A close script or a PAM session's close that unmounts a volume's file
 * system finds it busy while the session's working directory is in it.
 *
 * @param[in] obj  session object
 */
void close_all_vol(const AFPObj *obj)
{
    struct vol  *ovol;

    if (chdir("/") < 0) {
        LOG(log_error, logtype_afpd, "close_all_vol: chdir: %s",
            strerror(errno));
    }

    curdir = NULL;

    for (ovol = getvolumes(); ovol; ovol = ovol->v_next) {
        if (ovol->v_flags & AFPVOL_OPEN) {
            ovol->v_flags &= ~AFPVOL_OPEN;
            closevol(obj, ovol);
        }
    }
}

/*!
 * @brief FPCloseVol: close a volume
 *
 * The call moves to the root directory, finishes the deferred child scans of
 * the volume, and closes it. The master afpd then gets the new list of open
 * volumes.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, unused
 * @param[in,out] rbuflen  reply buffer capacity on entry, 0 on return
 * @returns AFP_OK, or AFPERR_PARAM for an unknown volume or a failed chdir
 */
int afp_closevol(AFPObj *obj, char *ibuf, size_t ibuflen _U_, char *rbuf _U_,
                 size_t *rbuflen)
{
    struct vol  *vol;
    uint16_t   vid;
    *rbuflen = 0;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));

    if (NULL == (vol = getvolbyvid(vid))) {
        return AFPERR_PARAM;
    }

    if (chdir("/") < 0) {
        LOG(log_error, logtype_afpd, "afp_closevol: chdir: %s", strerror(errno));
        return AFPERR_PARAM;
    }

    curdir = NULL;
    dircache_flush_deferred_for_vol(vid);
    closevol(obj, vol);
    server_ipc_volumes(obj);
    return AFP_OK;
}

/*!
 * @brief Tell whether a stat of a volume root holds a stamp, to the
 *        nanosecond
 *
 * @param[in] st     stat of the volume root
 * @param[in] stamp  stamp the session last wrote or saw
 *
 * @returns true when the stat's modification time is the stamp
 */
static bool same_stamp(const struct stat *st, const struct timespec *stamp)
{
    const struct timespec ts = atalk_stat_mtime_timespec(st);
    return atalk_timespec_eq(&ts, stamp);
}

/*!
 * @brief Tell whether the session's idle tick polls its volumes for other
 *        sessions' changes: over DSI, from AFP 2.2, with server notifications
 *
 * @param[in] obj  session
 *
 * @returns true for a session the poll serves
 */
static bool volpolls(const AFPObj *obj)
{
    return obj->proto == AFPPROTO_DSI && obj->afp_version > 21
           && (obj->options.flags & OPTION_SERVERNOTIF);
}

/*!
 * @brief Make the due root writes, then tell a client the poll serves of a
 *        root stamp that the session neither wrote nor saw, on an open volume
 *
 * An attention the socket refuses leaves the change for the next call.
 *
 * @param[in,out] obj  session object
 *
 * @returns 1 when the volume-changed attention went out, else 0
 */
int  pollvoltime(AFPObj *obj)

{
    struct vol       *vol;
    struct timeval   tv;
    struct stat      st;

    if (obj->proto == AFPPROTO_DSI) {
        obj->handle = obj->dsi;
    }

    /* the write serves the other sessions, whatever this one is told */
    (void)flushvoltime(obj);

    if (!volpolls(obj)) {
        return 0;
    }

    if (gettimeofday(&tv, NULL) < 0) {
        return 0;
    }

    for (vol = getvolumes(); vol; vol = vol->v_next) {
        if ((vol->v_flags & AFPVOL_OPEN)  && vol->v_mtime + 30 < tv.tv_sec) {
            if (!stat(vol->v_path, &st)
                    && (vol->v_root_foreign
                        || !same_stamp(&st, &vol->v_root_stamp))) {
                /* a refused attention leaves the change for the next tick */
                if (obj->attention(obj->handle,
                                   AFPATTN_NOTIFY | AFPATTN_VOLCHANGED) <= 0) {
                    return 0;
                }

                vol->v_mtime = st.st_mtime;
                vol->v_root_stamp = atalk_stat_mtime_timespec(&st);
                vol->v_root_foreign = 0;
                return 1;
            }
        }
    }

    return 0;
}

/*!
 * @brief Write a volume root's mtime for a change and read the stamp back
 *
 * A stamp the root holds before the write that the session neither wrote
 * nor saw is another session's change: v_root_foreign keeps it, and the
 * session's date behind it, until the session's poll has announced it. A
 * session without that poll keeps no flag. For a client from AFP 2.2 to
 * 3.1 with server notifications, a change to an open volume that owes the
 * free-space attention sends it, and with it drops the limited quota
 * answers of the volumes on the root's device.
 *
 * @param[in,out] obj   session object
 * @param[in,out] vol   volume that changed
 * @param[in]     now   the second the write marks
 * @param[in]     mine  the root holds a stamp of the session's own
 *
 * @returns the second the root holds after the write, or -1 when the write
 *          failed
 */
static time_t markroot(AFPObj *obj, struct vol *vol, time_t now, bool mine)
{
    struct stat st;
    time_t stamped = -1;

    if (!mine && volpolls(obj) && stat(vol->v_path, &st) == 0
            && !same_stamp(&st, &vol->v_root_stamp)) {
        vol->v_root_foreign = 1;
    }

    vol->v_root_marked = now;
    vol->v_root_due = 0;

    if (utimensat(AT_FDCWD, vol->v_path, NULL, 0) == 0
            && stat(vol->v_path, &st) == 0) {
        vol->v_root_stamp = atalk_stat_mtime_timespec(&st);
        stamped = st.st_mtime;

        if (stamped > vol->v_mtime && !vol->v_root_foreign) {
            vol->v_mtime = stamped;
        }
    }

    /* AFP 2.2-3.1 Finders poll all volumes' free space on this attention;
     * fork writes, length changes and a closing volume's sweep owe none */
    if (vol->v_root_attn && obj->afp_version > 21 && obj->afp_version < 32
            && (obj->options.flags & OPTION_SERVERNOTIF)
            && (vol->v_flags & AFPVOL_OPEN)) {
        if (obj->proto == AFPPROTO_DSI) {
            obj->handle = obj->dsi;
        }

        /* the polls refetch the filesystem's limited quota answers; an
         * unlimited one stays true whatever the session changes */
        for (struct vol *v = getvolumes(); v != NULL; v = v->v_next) {
            if (v->v_dev == vol->v_dev && v->v_qtotal != ~(VolSpace)0) {
                v->v_qtime = 0;
            }
        }

        obj->attention(obj->handle, AFPATTN_NOTIFY | AFPATTN_VOLCHANGED);
    }

    vol->v_root_attn = 0;
    return stamped;
}

/*!
 * @brief Record a change on a volume in its root's modification time
 *
 * The root is written once per second of coarse_time(). A change later in
 * a written second, or one whose write left the root stamped behind that
 * second, leaves a write due, which flushvoltime() makes once the second
 * has passed. A change to an entry of the root stamps the root itself, so
 * the root then holds the session's own stamp. From AFP 2.2 to 3.1, with
 * server notifications on, the try to write an open volume's root that
 * covers a change other than a fork write or length change also sends a
 * volume-changed attention, so the Finder refreshes the free space.
 *
 * @param[in,out] obj    session object
 * @param[in,out] vol    volume that changed
 * @param[in]     root   the change added, removed or renamed an entry of
 *                       the volume root
 * @param[in]     quiet  the change, a fork write or length change, owes no
 *                       attention
 */
static void markvol(AFPObj *obj, struct vol *vol, bool root, bool quiet)
{
    const time_t now = coarse_time();
    struct stat st;

    if (!quiet) {
        vol->v_root_attn = 1;
    }

    if (vol->v_root_marked != now) {
        const time_t stamped = markroot(obj, vol, now, root);
        vol->v_root_due = stamped != -1 && stamped < now;
    } else {
        vol->v_root_due = 1;

        if (root && stat(vol->v_path, &st) == 0) {
            vol->v_root_stamp = atalk_stat_mtime_timespec(&st);
        }
    }
}

/*!
 * @brief Record a change on a volume, telling whether it changed an entry
 *        of the root
 *
 * @param[in,out] obj   session object
 * @param[in,out] vol   volume that changed
 * @param[in]     root  the change added, removed or renamed an entry of the
 *                      volume root
 */
void setvoltime_entry(AFPObj *obj, struct vol *vol, bool root)
{
    markvol(obj, vol, root, false);
}

/*!
 * @brief Record a change on a volume that leaves the root's entries alone
 *
 * @param[in,out] obj  session object
 * @param[in,out] vol  volume that changed
 */
void setvoltime(AFPObj *obj, struct vol *vol)
{
    markvol(obj, vol, false, false);
}

/*!
 * @brief Record a fork write or length change on a volume, which owes the
 *        session's client no free-space attention
 *
 * @param[in,out] obj  session object
 * @param[in,out] vol  volume that changed
 */
void setvoltime_write(AFPObj *obj, struct vol *vol)
{
    markvol(obj, vol, false, true);
}

/*!
 * @brief Write the root of each open volume whose marked second has passed
 *        with a change of that second unwritten
 *
 * The DSI and ASP command loops call it before they wait for a request, and
 * pollvoltime() before it compares, so the change reaches other sessions'
 * polls soon after its second.
 *
 * @param[in,out] obj  session object
 *
 * @returns how long to wait for a write still due, in milliseconds, or -1
 */
int flushvoltime(AFPObj *obj)
{
    int ms = -1;

    for (struct vol *vol = getvolumes(); vol; vol = vol->v_next) {
        if ((vol->v_flags & AFPVOL_OPEN) && vol->v_root_due) {
            const time_t now = coarse_time();

            if (vol->v_root_marked != now) {
                (void)markroot(obj, vol, now, false);
            } else {
                ms = 1000;
            }
        }
    }

    return ms;
}

/*!
 * @brief FPGetVolParms: return the parameters of an open volume
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, AFPERR_PARAM for an unknown volume, or the error of stat_vol
 */
int afp_getvolparams(AFPObj *obj, char *ibuf, size_t ibuflen _U_, char *rbuf,
                     size_t *rbuflen)
{
    struct vol  *vol;
    uint16_t   vid, bitmap;
    ibuf += 2;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);
    memcpy(&bitmap, ibuf, sizeof(bitmap));
    bitmap = ntohs(bitmap);

    if (NULL == (vol = getvolbyvid(vid))) {
        *rbuflen = 0;
        return AFPERR_PARAM;
    }

    return stat_vol(obj, bitmap, vol, rbuf, rbuflen);
}

/*!
 * @brief FPSetVolParms: set the backup date of a volume
 *
 * The backup date is the only parameter that a client may set, and any other
 * bitmap fails with AFPERR_BITMAP. The date lands in the AppleDouble metadata
 * of the volume root.
 *
 * @param[in]     obj      session object
 * @param[in]     ibuf     request block
 * @param[in]     ibuflen  request block length, unused
 * @param[out]    rbuf     reply block, unused
 * @param[in,out] rbuflen  reply buffer capacity on entry, 0 on return
 * @returns AFP_OK, AFPERR_BITMAP, AFPERR_VLOCK for a read-only volume or
 *          filesystem, AFPERR_ACCESS, also for a user who cannot write the
 *          root's metadata, AFPERR_MISC when the date is not written for
 *          another reason, or AFPERR_PARAM
 */
int afp_setvolparams(AFPObj *obj, char *ibuf, size_t ibuflen _U_,
                     char *rbuf _U_,  size_t *rbuflen)
{
    struct adouble ad;
    struct vol  *vol;
    uint16_t   vid, bitmap;
    uint32_t   aint;
    int ret;
    int err;
    ibuf += 2;
    *rbuflen = 0;
    memcpy(&vid, ibuf, sizeof(vid));
    ibuf += sizeof(vid);
    memcpy(&bitmap, ibuf, sizeof(bitmap));
    bitmap = ntohs(bitmap);
    ibuf += sizeof(bitmap);

    if ((vol = getvolbyvid(vid)) == NULL) {
        return AFPERR_PARAM;
    }

    if (vol->v_flags & AFPVOL_RO) {
        return AFPERR_VLOCK;
    }

    /* we can only set the backup date. */
    if (bitmap != (1 << VOLPBIT_BDATE)) {
        return AFPERR_BITMAP;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad,  vol->v_path, ADFLAGS_HF | ADFLAGS_DIR | ADFLAGS_RDWR) < 0) {
        if (errno == EROFS) {
            return AFPERR_VLOCK;
        }

        return AFPERR_ACCESS;
    }

    memcpy(&aint, ibuf, sizeof(aint));
    ad_setdate(&ad, AD_DATE_BACKUP, aint);
    ret = ad_flush(&ad);
    err = errno;
    ad_close(&ad, ADFLAGS_HF);

    if (ret != 0) {
        switch (err) {
        case EROFS:
            return AFPERR_VLOCK;

        case EACCES:
        case EPERM:
            return AFPERR_ACCESS;

        default:
            return AFPERR_MISC;
        }
    }

    setvoltime(obj, vol);
    return AFP_OK;
}
