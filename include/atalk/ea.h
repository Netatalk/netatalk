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
 * @brief Portable extended attribute operations and AppleDouble EA types
 */

#ifndef ATALK_EA_H
#define ATALK_EA_H

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#if HAVE_ATTR_XATTR_H
#include <attr/xattr.h>
#elif HAVE_SYS_XATTR_H
#include <sys/xattr.h>
#endif

#ifdef HAVE_SYS_EA_H
#include <sys/ea.h>
#endif

#ifdef HAVE_SYS_EXTATTR_H
#include <sys/extattr.h>
#endif

#if defined(SOLARIS) && defined(HAVE_SYS_ATTR_H)
#include <sys/attr.h>
#endif

#ifndef ENOATTR
#define ENOATTR ENODATA
#endif

#include <atalk/vfs.h>

/*!
 * This seems to be the current limit fo HFS+, we arbitrarily force that
 *  which also safes us from buffer overflows
 */
#define MAX_EA_SIZE 3802

/*!
 * req_count has space for AFP response bitmap and length as well, so
 * 6 bytes
 */
#define MAX_REPLY_EXTRA_BYTES 6

/*!
 * Library user must provide a static buffer of size ATTRNAMEBUFSIZ.
 * It's used when listing EAs as intermediate buffer. For afpd it's
 * defined in extattrs.c.
 */
#define ATTRNAMEBUFSIZ 4096

enum {
    kXAttrNoFollow = 0x1,
    kXAttrCreate = 0x2,
    kXAttrReplace = 0x4
};

#if !defined(HAVE_SETXATTR)
#define XATTR_CREATE  0x1       /*!< set value, fail if attr already exists */
#define XATTR_REPLACE 0x2       /*!< set value, fail if attr does not exist */
#endif

#if defined(SOLARIS) && defined(HAVE_SYS_ATTR_H)
#define SMB_ATTR_PREFIX "SUNWsmb:"
#define SMB_ATTR_PREFIX_LEN (sizeof(SMB_ATTR_PREFIX) - 1)
#endif

/* Names for our Extended Attributes adouble data */
#define AD_EA_META "org.netatalk.Metadata"
#define AD_EA_META_LEN (sizeof(AD_EA_META) - 1)
#ifdef __APPLE__
#define AD_EA_RESO "com.apple.ResourceFork"
#define EA_FINFO "com.apple.FinderInfo"
#define NOT_NETATALK_EA(a) (strcmp((a), AD_EA_META) != 0) && (strcmp((a), AD_EA_RESO) != 0) && (strcmp((a), EA_FINFO) != 0)
#else
#define AD_EA_RESO "org.netatalk.ResourceFork"
#define NOT_NETATALK_EA(a) (strcmp((a), AD_EA_META) != 0) && (strcmp((a), AD_EA_RESO) != 0)
#endif

/****************************************************************************************
 * Wrappers for native EA functions taken from Samba
 ****************************************************************************************/
ssize_t sys_getxattr(const char *path, const char *name, void *value,
                     size_t size);
ssize_t sys_lgetxattr(const char *path, const char *name, void *value,
                      size_t size);
ssize_t sys_fgetxattr(int filedes, const char *name, void *value, size_t size);
ssize_t sys_listxattr(const char *path, char *list, size_t size);
ssize_t sys_llistxattr(const char *path, char *list, size_t size);
#if 0
ssize_t sys_flistxattr(int filedes, char *list, size_t size);
#endif
ssize_t sys_flistxattr(int filedes, const char *path, char *list, size_t size);
int sys_removexattr(const char *path, const char *name);
int sys_lremovexattr(const char *path, const char *name);
#if 0
int sys_fremovexattr(int filedes, const char *name);
#endif
int sys_fremovexattr(int filedes, const char *path, const char *name);
int sys_setxattr(const char *path, const char *name, const void *value,
                 size_t size, int flags);
int sys_lsetxattr(const char *path, const char *name, const void *value,
                  size_t size, int flags);
int sys_fsetxattr(int filedes, const char *name, const void *value, size_t size,
                  int flags);
int sys_copyxattr(const char *src, const char *dst);
int sys_getxattrfd(int fd, const char *uname, int oflag, ...);

/****************************************************************************************
 * Stuff for our implementation of storing EAs in files in .AppleDouble dirs
 ****************************************************************************************/

#define EA_INITED   0xea494e54  /*!< ea"INT",
                                 * for interfacing ea_open w. ea_close */
#define EA_MAGIC    0x61644541 /*!< "adEA" */
#define EA_VERSION1 0x01
#define EA_VERSION  EA_VERSION1

typedef enum {
    /* ea_open flags */
    EA_CREATE    = (1 << 1),    /*!< create if not existing on ea_open */
    EA_RDONLY    = (1 << 2),    /*!< open read only */
    EA_RDWR      = (1 << 3),    /*!< open read/write */
    /* ea_open internal flags */
    EA_DIR       = (1 << 4)     /*!< ea header file is for a dir,
                                 *ea_open adds it as appropriate */
} eaflags_t;

#define EA_MAGIC_OFF   0
#define EA_MAGIC_LEN   4
#define EA_VERSION_OFF (EA_MAGIC_OFF + EA_MAGIC_LEN)
#define EA_VERSION_LEN 2
#define EA_COUNT_OFF   (EA_VERSION_OFF + EA_VERSION_LEN)
#define EA_COUNT_LEN   2
#define EA_HEADER_SIZE (EA_MAGIC_LEN + EA_VERSION_LEN + EA_COUNT_LEN)

/*
 * structs describing the layout of the Extended Attributes bookkeeping file.
 * This isn't really an AppleDouble structure, it's just a binary blob that
 * lives in our .AppleDouble directory too.
 */

struct ea_entry {
    size_t       ea_namelen; /*!< len of ea_name without terminating 0
                              * i.e. strlen(ea_name)*/
    size_t       ea_size;    /*!< size of EA*/
    char         *ea_name;   /*!< name of the EA */
};

/* We read the on-disk data into *ea_data and parse it into this*/
struct ea {
    uint32_t         ea_inited;       /*!< needed for interfacing ea_open
                                       * w. ea_close */
    const struct vol *vol;            /*!< vol handle, ea_close needs it */
    int              dirfd;           /*!< for *at (cf openat) semantics,
                                       * -1 means ignore */
    char             *filename;       /*!< name of file,
                                       * needed by ea_close too */
    unsigned int     ea_count;        /*!< number of EAs in ea_entries array */
    struct ea_entry(*ea_entries)[];   /*!< malloced and realloced
                                       * as needed by ea_count */
    int              ea_fd;           /*!< open fd for ea_data */
    eaflags_t        ea_flags;        /*!< flags */
    size_t           ea_size;         /*!< size of header file = size of
                                       * ea_data buffer */
    char             *ea_data;        /*!< pointer to buffer into that we
                                       * actually read the disc file into */
};

/* On-disk format, just for reference ! */
#if 0
struct ea_entry_ondisk {
    uint32_t ea_size;
    /* zero terminated string */
    char ea_name[];
};

struct ea_ondisk {
    uint32_t ea_magic;
    uint16_t ea_version;
    uint16_t ea_count;
    struct ea_entry_ondisk ea_entries[ea_count];
};
#endif /* 0 */

/* VFS inderected funcs ... : */

/* the reply for an attribute the object lacks, shared by both backends */
extern int ea_absent(const struct vol *vol, char *rbuf, size_t *rbuflen);

/* the names the native backend refuses, shared with afpd's EA cache */
extern int sys_ea_protected(const char *attruname);

/* Default adouble EAs */
extern int get_easize(const struct vol *vol, char *rbuf, size_t *rbuflen,
                      const char *uname, int oflag, const char *attruname, int fd);
extern int get_eacontent(const struct vol *vol, char *rbuf, size_t *rbuflen,
                         const char *uname, int oflag, const char *attruname, int maxreply, int fd);
extern int list_eas(const struct vol *vol, char *attrnamebuf, size_t *buflen,
                    const char *uname, int oflag, int fd);
extern int set_ea(const struct vol *vol, const char *uname,
                  const char *attruname, const char *ibuf, size_t attrsize, int oflag, int fd);
extern int remove_ea(const struct vol *vol, const char *uname,
                     const char *attruname, int oflag, int fd);
/* ... EA VFS funcs that deal with file/dir cp/mv/rm */
extern int ea_deletefile(const struct vol *vol, int dirfd, const char *file);
extern int ea_renamefile(const struct vol *vol, int dirfd, const char *src,
                         const char *dst);
extern int ea_copyfile(const struct vol *vol, int sfd, const char *src,
                       const char *dst);
extern int ea_chown(const struct vol *vol, const char *path, uid_t uid,
                    gid_t gid);
extern int ea_chmod_file(const struct vol *vol, const char *name, mode_t mode,
                         struct stat *st);
extern int ea_chmod_file_strict(const struct vol *vol, const char *name,
                                mode_t mode, struct stat *st);
extern int ea_chmod_dir(const struct vol *vol, const char *name, mode_t mode,
                        struct stat *st);

/* native EAs */
extern int sys_get_easize(const struct vol *vol, char *rbuf, size_t *rbuflen,
                          const char *uname, int oflag, const char *attruname, int fd);
extern int sys_get_eacontent(const struct vol *vol, char *rbuf, size_t *rbuflen,
                             const char *uname, int oflag, const char *attruname, int maxreply, int fd);
extern int sys_list_eas(const struct vol *vol, char *attrnamebuf,
                        size_t *buflen, const char *uname, int oflag, int fd);
extern int sys_set_ea(const struct vol *vol, const char *uname,
                      const char *attruname, const char *ibuf, size_t attrsize, int oflag, int fd);
extern int sys_remove_ea(const struct vol *vol, const char *uname,
                         const char *attruname, int oflag, int fd);
/* native EA VFSfile/dir cp/mv/rm */
extern int sys_ea_copyfile(const struct vol *vol, int sfd, const char *src,
                           const char *dst);

/* dbd needs access to these */
extern int ea_open(const struct vol *vol,
                   const char *uname,
                   eaflags_t eaflags,
                   struct ea *ea);
extern int ea_openat(const struct vol *vol,
                     int dirfd,
                     const char *uname,
                     eaflags_t eaflags,
                     struct ea *ea);
extern int ea_close(struct ea *ea);
extern char *ea_path(const struct ea *ea, const char *eaname, int macname);

#endif /* ATALK_EA_H */
