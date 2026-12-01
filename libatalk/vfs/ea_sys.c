/*
 * Copyright (C) 2009 Frank Lahm <franklahm@gmail.com>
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
 * @brief The sys EA backend: AFP extended attributes in native filesystem EAs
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

/**********************************************************************************
 * EA VFS funcs for storing EAs in nativa filesystem EAs
 **********************************************************************************/

/*!
 * @brief Reject a missing EA name with a log line that names the calling
 * function
 *
 * @param[in] func       name of the calling function, for the log line
 * @param[in] attruname  EA name to test
 * @returns 1 when attruname is NULL, 0 otherwise
 */
static int sys_ea_attrname_invalid(const char *func, const char *attruname)
{
    if (attruname == NULL) {
        LOG(log_error, logtype_afpd, "%s: missing EA name", func);
        return 1;
    }

    return 0;
}

/*!
 * @brief Is attruname a name the servers keep to themselves?
 *
 * @param[in] attruname  attribute name in the unix charset
 * @returns 1 for the AppleDouble metadata attribute of adouble = ea and, on
 *          Solaris, the NFS and SMB servers' view and SUNWsmb attributes;
 *          0 otherwise
 */
int sys_ea_protected(const char *attruname)
{
#if defined(SOLARIS) && defined(HAVE_SYS_ATTR_H)

    /* special attributes set by the NFS and SMB servers */
    if (!strcmp(attruname, VIEW_READONLY) || !strcmp(attruname, VIEW_READWRITE)
            || !strncmp(attruname, SMB_ATTR_PREFIX, SMB_ATTR_PREFIX_LEN)) {
        return 1;
    }

#endif
    /* the AppleDouble metadata of adouble = ea */
    return !strncmp(attruname, AD_EA_META, AD_EA_META_LEN);
}

/*!
 * @brief get size of a native EA
 *
 * @param[in] vol          current volume
 * @param[out] rbuf        DSI reply buffer
 * @param[in,out] rbuflen  current length of data in reply buffer
 * @param[in] uname        filename
 * @param[in] oflag        link and create flag
 * @param[in] attruname    name of attribute
 * @param[in] fd           file descriptor
 *
 * @returns AFP code: AFP_OK on success or appropriate AFP error code
 *
 * @note Copies EA size into rbuf in network order. Increments *rbuflen +4.
 */
int sys_get_easize(const struct vol *vol, char *rbuf, size_t *rbuflen,
                   const char *uname, int oflag, const char *attruname, int fd)
{
    ssize_t   ret;
    uint32_t  attrsize;

    if (sys_ea_attrname_invalid("sys_get_easize", attruname)) {
        return AFPERR_PARAM;
    }

    if (sys_ea_protected(attruname)) {
        return AFPERR_ACCESS;
    }

    LOG(log_debug7, logtype_afpd, "sys_getextattr_size(%s): attribute: \"%s\"",
        uname, attruname);

    /* PBaranski fix */
    if (fd != -1) {
        LOG(log_debug, logtype_afpd, "sys_get_easize(%s): file is already opened",
            uname);
        ret = sys_fgetxattr(fd, attruname, rbuf + 4, 0);
    } else {
        if (oflag & O_NOFOLLOW) {
            ret = sys_lgetxattr(uname, attruname, rbuf + 4, 0);
        } else {
            ret = sys_getxattr(uname, attruname,  rbuf + 4, 0);
        }
    }

    /* PBaranski fix */

    if (ret == -1) {
        memset(rbuf, 0, 4);
        *rbuflen += 4;

        switch (errno) {
        case OPEN_NOFOLLOW_ERRNO:
            /* its a symlink and client requested O_NOFOLLOW  */
            LOG(log_debug, logtype_afpd,
                "sys_getextattr_size(%s): symlink with kXAttrNoFollow", uname);
            return AFPERR_MISC;

        case ENOENT:
#ifndef SOLARIS
            /* the object is gone; Solaris's attribute API reports a missing
             * attribute as ENOENT too */
            return AFPERR_NOOBJ;
#endif

        case ENOATTR:
            if (vol->v_obj->afp_version >= 34) {
                return AFPERR_NOITEM;
            }

            return AFPERR_MISC;

        default:
            LOG(log_debug, logtype_afpd, "sys_getextattr_size: error: %s", strerror(errno));
            return AFPERR_MISC;
        }
    }

    if (vol->v_flags & AFPVOL_EA_SAMBA) {
        /* What can we do about xattrs that are 1 byte large? */
        if (ret < 2) {
            return ea_absent(vol, rbuf, rbuflen);
        }

        ret--;
    }

    if (ret > MAX_EA_SIZE) {
        ret = MAX_EA_SIZE;
    }

    /* Start building reply packet */
    LOG(log_debug7, logtype_afpd,
        "sys_getextattr_size(%s): attribute: \"%s\", size: %u", uname, attruname, ret);
    /* length of attribute data */
    attrsize = htonl((uint32_t)ret);
    memcpy(rbuf, &attrsize, 4);
    *rbuflen += 4;
    ret = AFP_OK;
    return ret;
}

/*!
 * @brief copy native EA into rbuf
 *
 * @param[in] vol          current volume
 * @param[out] rbuf        DSI reply buffer
 * @param[in,out] rbuflen  current length of data in reply buffer
 * @param[in] uname        filename
 * @param[in] oflag        link and create flag
 * @param[in] attruname    name of attribute
 * @param[in] maxreply     maximum EA size as of current specs/real-life
 * @param[in] fd           file descriptor
 * @returns AFP code: AFP_OK on success or appropriate AFP error code
 *
 * @note Copies EA into rbuf. Increments *rbuflen accordingly.
 */
int sys_get_eacontent(const struct vol *vol, char *rbuf, size_t *rbuflen,
                      const char *uname, int oflag, const char *attruname, int maxreply, int fd)
{
    ssize_t   ret;
    uint32_t  attrsize;
    size_t    extra = 0;

    if (sys_ea_attrname_invalid("sys_get_eacontent", attruname)) {
        return AFPERR_PARAM;
    }

    if (sys_ea_protected(attruname)) {
        return AFPERR_ACCESS;
    }

    /* Start building reply packet */

    if (maxreply <= MAX_REPLY_EXTRA_BYTES) {
        /*
         * maxreply must be at least size of xattr + MAX_REPLY_EXTRA_BYTES (6)
         * bytes. The 6 bytes are the AFP reply packets bitmap and length field.
         */
        memset(rbuf, 0, 4);
        *rbuflen += 4;
        return AFPERR_PARAM;
    }

    maxreply -= MAX_REPLY_EXTRA_BYTES;

    if (maxreply > MAX_EA_SIZE) {
        maxreply = MAX_EA_SIZE;
    }

    LOG(log_debug7, logtype_afpd,
        "sys_getextattr_content(%s): attribute: \"%s\", size: %u", uname, attruname,
        maxreply);

    if (vol->v_flags & AFPVOL_EA_SAMBA) {
        extra = 1;
    }

    /* PBaranski fix */
    if (fd != -1) {
        LOG(log_debug, logtype_afpd, "sys_get_eacontent(%s): file is already opened",
            uname);
        ret = sys_fgetxattr(fd, attruname, rbuf + 4, maxreply + extra);
    } else {
        if (oflag & O_NOFOLLOW) {
            ret = sys_lgetxattr(uname, attruname, rbuf + 4, maxreply + extra);
        } else {
            ret = sys_getxattr(uname, attruname,  rbuf + 4, maxreply + extra);
        }
    }

    /* PBaranski fix */

    if (ret == -1) {
        if (errno == ERANGE) {
            /* the value exceeds maxreply: the size word tells the client
             * what it needs; a size query that fails answers for itself */
            int err = sys_get_easize(vol, rbuf, rbuflen, uname, oflag,
                                     attruname, fd);
            return err == AFP_OK ? AFPERR_PARAM : err;
        }

        memset(rbuf, 0, 4);
        *rbuflen += 4;

        switch (errno) {
        case OPEN_NOFOLLOW_ERRNO:
            /* its a symlink and client requested O_NOFOLLOW  */
            LOG(log_debug, logtype_afpd,
                "sys_getextattr_content(%s): symlink with kXAttrNoFollow", uname);
            return AFPERR_MISC;

        case ENOENT:
#ifndef SOLARIS
            /* the object is gone; Solaris's attribute API reports a missing
             * attribute as ENOENT too */
            return AFPERR_NOOBJ;
#endif

        case ENOATTR:
            if (vol->v_obj->afp_version >= 34) {
                return AFPERR_NOITEM;
            }

            return AFPERR_MISC;

        default:
            LOG(log_debug, logtype_afpd, "sys_getextattr_content(%s): error: %s", attruname,
                strerror(errno));
            return AFPERR_MISC;
        }
    }

    if (vol->v_flags & AFPVOL_EA_SAMBA) {
        /* What can we do about xattrs that are 1 byte large? */
        if (ret < 2) {
            return ea_absent(vol, rbuf, rbuflen);
        }

        ret--;
    }

    /* remember where we must store length of attribute data in rbuf */
    *rbuflen += 4 + ret;
    attrsize = htonl((uint32_t)ret);
    memcpy(rbuf, &attrsize, 4);
    return AFP_OK;
}

/*!
 * @brief copy names of native EAs into attrnamebuf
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
 * Increments *rbuflen accordingly.
 * We hide the adouble:ea extended attributes here, we do not
 * allow reading, writing and deleting them.
 */
int sys_list_eas(const struct vol *vol, char *attrnamebuf, size_t *buflen,
                 const char *uname, int oflag, int fd)
{
    ssize_t attrbuflen = *buflen;
    int     ret, len, nlen;
    char    *buf;
    char    *ptr;
    struct adouble ad _U_, *adp _U_;
    buf = malloc(ATTRNAMEBUFSIZ);

    if (!buf) {
        return AFPERR_MISC;
    }

    /* PBaranski fix */
    if (fd != -1) {
        LOG(log_debug, logtype_afpd, "sys_list_eas(%s): file is already opened", uname);
        ret = sys_flistxattr(fd, uname, buf, ATTRNAMEBUFSIZ);
    } else {
        if (oflag & O_NOFOLLOW) {
            ret = sys_llistxattr(uname, buf, ATTRNAMEBUFSIZ);
        } else {
            ret = sys_listxattr(uname, buf, ATTRNAMEBUFSIZ);
        }
    }

    /* PBaranski fix */

    if (ret == -1) switch (errno) {
        case OPEN_NOFOLLOW_ERRNO:
            /* its a symlink and client requested O_NOFOLLOW, we pretend 0 EAs */
            LOG(log_debug, logtype_afpd,
                "sys_list_extattr(%s): symlink with kXAttrNoFollow", uname);
            ret = AFP_OK;
            goto exit;

        default:
            LOG(log_debug, logtype_afpd,
                "sys_list_extattr(%s): error opening attribute dir: %s", uname,
                strerror(errno));
            ret = AFPERR_MISC;
            goto exit;
        }

    ptr = buf;

    while (ret > 0)  {
        len = strlen(ptr);

        if (NOT_NETATALK_EA(ptr)) {
            /* Convert name to CH_UTF8_MAC and directly store in in the reply buffer */
            if (0 >= (nlen = convert_string(vol->v_volcharset, CH_UTF8_MAC, ptr, len,
                                            attrnamebuf + attrbuflen, 256))) {
                ret = AFPERR_MISC;
                goto exit;
            }

            LOG(log_debug7, logtype_afpd, "sys_list_extattr(%s): attribute: %s", uname,
                ptr);
            attrbuflen += nlen + 1;

            if (attrbuflen > (ATTRNAMEBUFSIZ - 256)) {
                /* Next EA name could overflow, so bail out with error.
                   FIXME: evantually malloc/memcpy/realloc whatever.
                   Is it worth it ? */
                LOG(log_warning, logtype_afpd,
                    "sys_list_extattr(%s): running out of buffer for EA names", uname);
                ret = AFPERR_MISC;
                goto exit;
            }
        }

        ret -= len + 1;
        ptr += len + 1;
    }

    ret = AFP_OK;
exit:
    free(buf);
    *buflen = attrbuflen;
    return ret;
}

/*!
 * @brief set a native EA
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
 */
int sys_set_ea(const struct vol *vol, const char *uname, const char *attruname,
               const char *ibuf, size_t attrsize, int oflag, int fd)
{
    int attr_flag;
    int ret;
    char *eabuf;

    if (sys_ea_attrname_invalid("sys_set_ea", attruname)) {
        return AFPERR_PARAM;
    }

#if defined(SOLARIS) && defined(HAVE_SYS_ATTR_H)

    /* Protect special attributes set by NFS server */
    if (!strcmp(attruname, VIEW_READONLY) || !strcmp(attruname, VIEW_READWRITE)) {
        return AFPERR_ACCESS;
    }

    /* Protect special attributes set by SMB server */
    if (!strncmp(attruname, SMB_ATTR_PREFIX, SMB_ATTR_PREFIX_LEN)) {
        return AFPERR_ACCESS;
    }

#endif

    /* Protect special attributes set by Netatalk server. Silently fail in order for file copies to work */
    if (!strncmp(attruname, AD_EA_META, AD_EA_META_LEN)) {
        return AFP_OK;
    }

    /*
     * Buffer for a copy of the xattr plus one byte in case
     * AFPVOL_EA_SAMBA is used
     */
    eabuf = malloc(attrsize + 1);

    if (eabuf == NULL) {
        return AFPERR_MISC;
    }

    memcpy(eabuf, ibuf, attrsize);
    eabuf[attrsize] = 0;
    attr_flag = 0;

    if (oflag & O_CREAT) {
        attr_flag |= XATTR_CREATE;
    } else if (oflag & O_TRUNC) {
        attr_flag |= XATTR_REPLACE;
    }

    if (vol->v_flags & AFPVOL_EA_SAMBA) {
        attrsize++;
    }

    /* PBaranski fix */
    if (fd != -1) {
        LOG(log_debug, logtype_afpd, "sys_set_ea(%s): file is already opened", uname);
        ret = sys_fsetxattr(fd, attruname, eabuf, attrsize, attr_flag);
    } else {
        if (oflag & O_NOFOLLOW) {
            ret = sys_lsetxattr(uname, attruname, eabuf, attrsize, attr_flag);
        } else {
            ret = sys_setxattr(uname, attruname, eabuf, attrsize, attr_flag);
        }
    }

    /* PBaranski fix */
    free(eabuf);

    if (ret == -1) {
        switch (errno) {
        case OPEN_NOFOLLOW_ERRNO:
            /* its a symlink and client requested O_NOFOLLOW  */
            LOG(log_debug, logtype_afpd,
                "sys_set_ea(\"%s\", ea:'%s'): symlink with kXAttrNoFollow",
                uname, attruname);
            return AFP_OK;

        case EEXIST:
            LOG(log_debug, logtype_afpd,
                "sys_set_ea(\"%s/%s\", ea:'%s'): EA already exists",
                getcwdpath(), uname, attruname);
            return AFPERR_EXIST;

        case ENOATTR:
        case ENOENT:
            if ((attr_flag & XATTR_REPLACE) && (vol->v_obj->afp_version >= 34)) {
                return AFPERR_NOITEM;
            }

            return AFPERR_MISC;

        default:
            LOG(log_debug, logtype_afpd,
                "sys_set_ea(\"%s/%s\", ea:'%s', size: %u, flags: %s|%s|%s): %s",
                getcwdpath(), uname, attruname, attrsize,
                oflag & O_CREAT ? "XATTR_CREATE" : "-",
                oflag & O_TRUNC ? "XATTR_REPLACE" : "-",
                oflag & O_NOFOLLOW ? "O_NOFOLLOW" : "-",
                strerror(errno));
            return AFPERR_MISC;
        }
    }

    return AFP_OK;
}

/*!
 * @brief remove a native EA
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
int sys_remove_ea(const struct vol *vol _U_, const char *uname,
                  const char *attruname, int oflag, int fd)
{
    int ret;

    if (sys_ea_attrname_invalid("sys_remove_ea", attruname)) {
        return AFPERR_PARAM;
    }

    if (sys_ea_protected(attruname)) {
        return AFPERR_ACCESS;
    }

    /* PBaranski fix */
    if (fd != -1) {
        LOG(log_debug, logtype_afpd, "sys_remove_ea(%s): file is already opened",
            uname);
        ret = sys_fremovexattr(fd, uname, attruname);
    } else {
        if (oflag & O_NOFOLLOW) {
            ret = sys_lremovexattr(uname, attruname);
        } else {
            ret = sys_removexattr(uname, attruname);
        }
    }

    /* PBaranski fix */

    if (ret == -1) {
        switch (errno) {
        case OPEN_NOFOLLOW_ERRNO:
            /* its a symlink and client requested O_NOFOLLOW  */
            LOG(log_debug, logtype_afpd,
                "sys_remove_ea(%s/%s): symlink with kXAttrNoFollow", uname);
            return AFP_OK;

        default:
            LOG(log_debug, logtype_afpd, "sys_remove_ea(%s/%s): error: %s", uname,
                attruname, strerror(errno));
            return AFPERR_MISC;
        }
    }

    return AFP_OK;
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
int sys_ea_copyfile(const struct vol *vol _U_, int sfd, const char *src,
                    const char *dst)
{
    int ret = 0;
    int cwd = -1;
    ssize_t size;
    size_t names_capacity;
    size_t names_length;
    char *names = NULL, *end_names, *name, *value = NULL;
    unsigned int setxattr_ENOTSUP = 0;

    if (sfd != -1) {
        if ((cwd = open(".", O_RDONLY)) == -1) {
            LOG(log_error, logtype_afpd, "sys_ea_copyfile: can't open cwd: %s",
                strerror(errno));
            ret = -1;
            goto getout;
        }
    }

    if (sfd != -1) {
        if (fchdir(sfd) == -1) {
            LOG(log_error, logtype_afpd, "sys_ea_copyfile: can't chdir to sfd: %s",
                strerror(errno));
            ret = -1;
            goto getout;
        }
    }

    size = sys_listxattr(src, NULL, 0);

    if (size < 0) {
        if (errno != ENOSYS && errno != ENOTSUP) {
            ret = -1;
        }

        goto getout;
    }

    names_capacity = (size_t)size;
    names = malloc(names_capacity + 1);

    if (names == NULL) {
        ret = -1;
        goto getout;
    }

    /* a zero size is a length query */
    if (size > 0) {
        size = sys_listxattr(src, names, names_capacity);
    }

    if (size < 0) {
        ret = -1;
        goto getout;
    }

    /* A successful list call must not report more bytes than we allocated. */
    names_length = (size_t)size;

    if (names_length > names_capacity) {
        errno = ERANGE;
        ret = -1;
        goto getout;
    }

    names[names_length] = '\0';
    end_names = names + names_length;

    if (sfd != -1) {
        if (fchdir(cwd) == -1) {
            LOG(log_error, logtype_afpd, "sys_ea_copyfile: can't chdir to cwd: %s",
                strerror(errno));
            ret = -1;
            goto getout;
        }
    }

    for (name = names; name != end_names; name = strchr(name, '\0') + 1) {
        void *old_value;

        /* check if this attribute shall be preserved */
        if (!*name) {
            continue;
        }

        /* Skip the Netatalk metadata EA: the caller (copyfile) creates the
         * destination's own header via ad_open(ADFLAGS_CREATE) and stamps its
         * identity with ad_setid/ad_flush afterwards.  Copying the source's
         * EA here would only plant the source's CNID/dev/ino on the dest to
         * be overwritten again.  Exact match: a user EA that merely shares
         * the prefix (e.g. "org.netatalk.Metadata.backup") must still copy. */
        if (!strcmp(name, AD_EA_META)) {
            continue;
        }

#if defined(SOLARIS) && defined(HAVE_SYS_ATTR_H)

        /* Skip special attributes set by NFS server */
        if (!strcmp(name, VIEW_READONLY) || !strcmp(name, VIEW_READWRITE)) {
            continue;
        }

        /* Skip special attributes set by SMB server */
        if (!strncmp(name, SMB_ATTR_PREFIX, SMB_ATTR_PREFIX_LEN)) {
            continue;
        }

#endif

        if (sfd != -1) {
            if (fchdir(sfd) == -1) {
                LOG(log_error, logtype_afpd, "sys_ea_copyfile: can't chdir to sfd: %s",
                    strerror(errno));
                ret = -1;
                goto getout;
            }
        }

        size = sys_getxattr(src, name, NULL, 0);

        if (size < 0) {
            ret = -1;
            continue;
        }

        /* a zero size is a length query, and unportable for realloc() */
        if (size > 0) {
            value = realloc(old_value = value, size);

            if (value == NULL) {
                free(old_value);
                ret = -1;
            }

            size = sys_getxattr(src, name, value, size);
        }

        if (size < 0) {
            ret = -1;
            continue;
        }

        if (sfd != -1) {
            if (fchdir(cwd) == -1) {
                LOG(log_error, logtype_afpd, "sys_ea_copyfile: can't chdir to cwd: %s",
                    strerror(errno));
                ret = -1;
                goto getout;
            }
        }

        if (sys_setxattr(dst, name, value, size, 0) != 0) {
            if (errno == ENOTSUP) {
                setxattr_ENOTSUP++;
            } else {
                if (errno == ENOSYS) {
                    ret = -1;
                    /* no hope of getting any further */
                    break;
                } else {
                    ret = -1;
                }
            }
        }
    }

    if (setxattr_ENOTSUP) {
        errno = ENOTSUP;
        ret = -1;
    }

getout:

    if (cwd != -1) {
        if (fchdir(cwd) == -1) {
            LOG(log_error, logtype_afpd,
                "sys_ea_copyfile: can't chdir to cwd: %s", strerror(errno));
            ret = -1;
        }

        close(cwd);
    }

    free(value);
    free(names);

    if (ret == -1) {
        switch (errno) {
        case ENOENT:
            /* no attribute */
            break;

        case EACCES:
            LOG(log_debug, logtype_afpd, "sys_ea_copyfile(%s, %s): error: %s", src, dst,
                strerror(errno));
            return AFPERR_ACCESS;

        default:
            LOG(log_error, logtype_afpd, "sys_ea_copyfile(%s, %s): error: %s", src, dst,
                strerror(errno));
            return AFPERR_MISC;
        }
    }

    return AFP_OK;
}
