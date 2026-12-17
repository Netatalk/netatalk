/*
 * Copyright (C) 2003 the Netatalk Team
 * Copyright (C) 2003 Rafal Lewczuk <rlewczuk@pronet.pl>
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
 * @brief The CNID database front end and backend registry
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#if defined(HAVE_ACL_IS_TRIVIAL_NP) || defined(HAVE_ACL_TYPE_EXTENDED) \
    || defined(HAVE_FACL_GET)
#include <sys/acl.h>
#elif defined(__linux__)
#include <sys/xattr.h>
#endif

#include <atalk/cnid.h>
#include <atalk/cnid_private.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/sl_names.h>
#include <atalk/util.h>
#include <atalk/volume.h>

/*! Permanent registry of backend modules, kept in registration order. */
static cnid_module *modules;

/*!
 * @brief Find a registered CNID backend by name, ignoring case
 *
 * @param[in] name  backend name
 * @returns the backend module, or NULL
 */
static const cnid_module *cnid_module_named(const char *name)
{
    for (const cnid_module *module = modules; module; module = module->next) {
        if (0 == strcasecmp(module->name, name)) {
            return module;
        }
    }

    return NULL;
}

/*!
 * @brief The backend that serves a CNID scheme
 *
 * @param[in] type  scheme name, or NULL
 * @returns the backend module, DEFAULT_CNID_SCHEME's for an unknown scheme,
 *          or NULL when none serves it, as with mysql in a build without it
 */
static const cnid_module *cnid_module_serving(const char *type)
{
    const cnid_module *mod = type ? cnid_module_named(type) : NULL;
#ifndef CNID_BACKEND_MYSQL

    if (mod == NULL && type != NULL && 0 == strcasecmp(type, "mysql")) {
        return NULL;
    }

#endif
    return mod ? mod : cnid_module_named(DEFAULT_CNID_SCHEME);
}

static int prepare_state(const struct vol *vol, const cnid_module *mod);

/*!
 * @brief Tell whether cnid_register added a CNID backend of a name
 *
 * @param[in] name  backend name, compared without case
 * @returns true when cnid_module_named finds it
 */
bool cnid_scheme_registered(const char *name)
{
    return cnid_module_named(name) != NULL;
}

/*!
 * @brief Add a CNID backend to the list of registered backends
 *
 * A second backend with the same name, compared without case, only logs an
 * error. A backend cannot leave the registry again and must remain alive
 * for the lifetime of the process.
 *
 * @param[in] module  backend to add, kept by pointer
 */
void cnid_register(struct _cnid_module *module)
{
    if (cnid_module_named(module->name) != NULL) {
        LOG(log_error, logtype_afpd, "Module with name [%s] is already registered !",
            module->name);
        return;
    }

    LOG(log_info, logtype_afpd, "Registering CNID module [%s]", module->name);
    cnid_module **tail = &modules;

    while (*tail != NULL) {
        tail = &(*tail)->next;
    }

    module->next = NULL;

    *tail = module;
}

/*!
 * @brief Open the CNID database of a volume with the backend that a scheme
 * names
 *
 * An unknown scheme falls back to DEFAULT_CNID_SCHEME with a warning. A build
 * without MySQL refuses the mysql scheme instead. CNID_FLAG_NODEV in flags
 * also lands in the database flags. A caller at euid 0 opens a private
 * volume as its owner, through become_owner(), and a failed switch fails
 * the open.
 *
 * @param[in] vol    volume of the database
 * @param[in] type   CNID scheme name
 * @param[in] flags  CNID_FLAG_* open flags
 * @returns the database, or NULL when no backend fits or the open fails
 */
struct _cnid_db *cnid_open(struct vol *vol, char *type, int flags)
{
    struct _cnid_db *db;
    const cnid_module *mod = cnid_module_serving(type);

    if (NULL == mod) {
        LOG(log_error, logtype_afpd,
            "CNID backend [%s] for volume %s is not compiled in",
            type, vol->v_path);
        return NULL;
    }

    if (type == NULL || 0 != strcasecmp(mod->name, type)) {
        LOG(log_warning, logtype_afpd,
            "Unknown cnid scheme [%s] for volume %s, using [%s]",
            type, vol->v_path, mod->name);
    }

    struct cnid_open_args args =  {
        .cnid_args_flags = flags,
        .cnid_args_vol   = vol
    };

    /* a tool run as root makes a shared volume's state, as the master does */
    if (geteuid() == 0 && !(vol->v_flags & AFPVOL_PRIVATE)
            && prepare_state(vol, mod) != 0) {
        return NULL;
    }

    /* private state is its owner's, whom root becomes for the open */
    const bool as_owner = (vol->v_flags & AFPVOL_PRIVATE) && geteuid() == 0;
    gid_t egid = 0;

    if (as_owner && become_owner(vol->v_private_uid, &egid) != 0) {
        LOG(log_error, logtype_afpd,
            "cnid_open: can't open volume '%s' as its owner, uid %ju: %s",
            vol->v_path, (uintmax_t)vol->v_private_uid, strerror(errno));
        return NULL;
    }

    db = mod->cnid_open(&args);

    if (as_owner) {
        unbecome_owner(egid);
    }

    if (NULL == db) {
        LOG(log_error, logtype_afpd, "Cannot open CNID db at [%s].", vol->v_path);
        return NULL;
    }

    if (flags & CNID_FLAG_NODEV) {
        db->cnid_db_flags |= CNID_FLAG_NODEV;
    }

    return db;
}

/*!
 * @brief Open a directory below another, following a link only root could make
 *
 * macOS's /var and FreeBSD's /home are such links.
 *
 * @param[in] fd    the directory above
 * @param[in] name  one component
 * @returns the descriptor, or -1 with errno set
 */
static int open_below_trusted(int fd, const char *name)
{
    struct stat dir;
    struct stat link;
    int next = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW
                      | O_CLOEXEC);
    const int err = errno;

    if (next < 0 && fstatat(fd, name, &link, AT_SYMLINK_NOFOLLOW) == 0
            && S_ISLNK(link.st_mode) && link.st_uid == 0
            && fstat(fd, &dir) == 0 && dir.st_uid == 0
            && !(dir.st_mode & (S_IWGRP | S_IWOTH))) {
        return openat(fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    }

    errno = err;
    return next;
}

/* what open_parent() finds of every directory on the way */
/*! each passes cnid_dir_rooted() */
#define WALK_ROOTS 1
/*! every session may search each */
#define WALK_SEARCH 2

/*!
 * @brief Whether a directory's ACL may grant more than its mode shows
 *
 * A POSIX ACL's mask shows in the group bits, but not its default ACL, which
 * new entries take. A failed read counts, unless the filesystem has no ACLs.
 *
 * @param[in] fd  the directory
 * @returns true for such an ACL
 */
static bool acl_beyond_mode(int fd)
{
#if defined(HAVE_ACL_IS_TRIVIAL_NP)
    int trivial = 0;
    acl_entry_t entry;
    acl_t acl = acl_get_fd_np(fd, ACL_TYPE_NFS4);

    if (acl != NULL) {
        const bool beyond = acl_is_trivial_np(acl, &trivial) != 0 || !trivial;
        acl_free(acl);
        return beyond;
    }

    if (errno != EINVAL) {
        return errno != EOPNOTSUPP;
    }

    /* a POSIX.1e file system: a default ACL, as on Linux */
    if ((acl = acl_get_fd_np(fd, ACL_TYPE_DEFAULT)) == NULL) {
        return errno != EINVAL && errno != EOPNOTSUPP;
    }

    const bool beyond = acl_get_entry(acl, ACL_FIRST_ENTRY, &entry) == 1;
    acl_free(acl);
    return beyond;
#elif defined(HAVE_ACL_TYPE_EXTENDED)
    acl_t acl = acl_get_fd_np(fd, ACL_TYPE_EXTENDED);

    if (acl == NULL) {
        return errno != ENOENT && errno != ENOTSUP && errno != EOPNOTSUPP;
    }

    acl_free(acl);
    return true;
#elif defined(HAVE_FACL_GET)
    acl_t *acl = NULL;

    if (facl_get(fd, ACL_NO_TRIVIAL, &acl) != 0) {
        return errno != ENOSYS && errno != ENOTSUP;
    }

    if (acl == NULL) {
        return false;
    }

    acl_free(acl);
    return true;
#elif defined(__linux__)

    if (fgetxattr(fd, "system.posix_acl_default", NULL, 0) > 0) {
        return true;
    }

    return errno != ENODATA && errno != ENOTSUP && errno != EOPNOTSUPP;
#else
    (void)fd;
    return false;
#endif
}

/*!
 * @brief Whether only root may rename root's entries in a directory
 *
 * @param[in] fd  the directory
 * @param[in] st  its stat
 * @returns true for such a directory
 */
bool cnid_dir_rooted(int fd, const struct stat *st)
{
    return st->st_uid == 0
           && (!(st->st_mode & (S_IWGRP | S_IWOTH)) || (st->st_mode & S_ISVTX))
           && !acl_beyond_mode(fd);
}

/*!
 * @brief cnid_dir_rooted() and cnid_dir_closed() with one ACL read
 *
 * @param[in]  fd      the directory
 * @param[in]  st      its stat
 * @param[out] closed  cnid_dir_closed()'s verdict
 * @returns cnid_dir_rooted()'s verdict
 */
bool cnid_dir_trust(int fd, const struct stat *st, bool *closed)
{
    const bool rooted = cnid_dir_rooted(fd, st);
    *closed = rooted && !(st->st_mode & (S_IWGRP | S_IWOTH));
    return rooted;
}

/*!
 * @brief Whether only root may add an entry to a directory
 *
 * @param[in] fd  the directory
 * @param[in] st  its stat
 * @returns true for such a directory
 */
bool cnid_dir_closed(int fd, const struct stat *st)
{
    bool closed;
    return cnid_dir_trust(fd, st, &closed) && closed;
}

/*!
 * @brief The WALK_* bits of a directory on a walk
 *
 * @param[in] fd   the directory
 * @param[in] gid  the sessions' group
 * @returns the bits, 0 also when fstat() fails
 */
static unsigned int walk_bits(int fd, gid_t gid)
{
    struct stat st;

    if (fstat(fd, &st) != 0) {
        return 0;
    }

    const bool searched = (st.st_mode & S_IXOTH)
                          || (st.st_gid == gid && (st.st_mode & S_IXGRP));
    return (cnid_dir_rooted(fd, &st) ? WALK_ROOTS : 0)
           | (searched ? WALK_SEARCH : 0);
}

/*!
 * @brief Whether an O_NOFOLLOW open's errno says it met a link
 *
 * The errno varies by platform.
 *
 * @returns true for such an errno
 */
static bool link_errno(int err)
{
#ifdef EFTYPE

    if (err == EFTYPE) {
        return true;
    }

#endif
    return err == ELOOP || err == EMLINK;
}

/*!
 * @brief Open a path's parent directory, following no link but a trusted one
 *
 * @param[in,out] path    absolute path without a trailing slash or a . or ..
 *                        component, restored on return
 * @param[in]     follow  follow a link open_below_trusted() trusts
 * @param[in]     gid     the sessions' group, for WALK_SEARCH
 * @param[out]    last    receives its last component, inside path
 * @param[out]    seen    receives the walk_bits() every directory on the way
 *                        has
 * @param[out]    shaken  receives the length of the path of the first
 *                        directory on the way without WALK_ROOTS, or 0
 * @param[out]    closed  the same for WALK_SEARCH
 * @returns the descriptor, or -1 with errno set, EINVAL for a relative path
 */
static int open_parent(char *path, bool follow, gid_t gid, const char **last,
                       unsigned int *seen, size_t *shaken, size_t *closed)
{
    const char *name = path + 1;
    char *slash;
    int fd;

    if (*path != '/') {
        errno = EINVAL;
        return -1;
    }

    if ((fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0) {
        return -1;
    }

    *seen = walk_bits(fd, gid);
    *shaken = *seen & WALK_ROOTS ? 0 : 1;
    *closed = *seen & WALK_SEARCH ? 0 : 1;

    while ((slash = strchr(name, '/')) != NULL) {
        int next = fd;
        *slash = '\0';

        if (*name != '\0') {
            next = follow ? open_below_trusted(fd, name)
                   : openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW
                            | O_CLOEXEC);
        }

        *slash = '/';

        if (next != fd) {
            const int err = errno;
            close(fd);
            errno = err;
        }

        if (next < 0) {
            return -1;
        }

        if (next != fd) {
            const unsigned int bits = walk_bits(next, gid);

            if (*shaken == 0 && !(bits & WALK_ROOTS)) {
                *shaken = (size_t)(slash - path);
            }

            if (*closed == 0 && !(bits & WALK_SEARCH)) {
                *closed = (size_t)(slash - path);
            }

            *seen &= bits;
        }

        fd = next;
        name = slash + 1;
    }

    *last = name;
    return fd;
}

/*!
 * @brief Whether each directory above dir's real path passes cnid_dir_rooted()
 *
 * @param[in] dbpath  the 'vol dbpath' that dir leads to, for the log
 * @param[in] dir     a directory that exists
 * @returns true for such a path, or false after a LOG line
 */
static bool resolved_rooted(const char *dbpath, const char *dir)
{
    char *real = realpath_safe(dir);
    const char *last;
    unsigned int seen = 0;
    size_t shaken = 0;
    size_t closed;
    const int fd = real != NULL
                   ? open_parent(real, false, (gid_t) -1, &last, &seen,
                                 &shaken, &closed)
                   : -1;
    const bool rooted = fd >= 0 && (seen & WALK_ROOTS);

    if (fd >= 0) {
        close(fd);
    } else {
        LOG(log_error, logtype_cnid, "cnid_prepare: %s: %s", dir,
            strerror(errno));
    }

    if (fd >= 0 && !rooted) {
        LOG(log_error, logtype_cnid,
            "cnid_prepare: %s: %.*s above it is a user's, or its mode or ACL "
            "lets others write it; refused: set 'vol dbpath' below directories "
            "only root can write", dbpath, (int)shaken, real);
    }

    free(real);
    return rooted;
}

/*!
 * @brief Whether an entry is a regular file of root's with a second name
 *
 * @returns true for such an entry
 */
static bool root_file_linked(int dirfd, const char *name)
{
    struct stat st = { 0 };
    return fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0
           && S_ISREG(st.st_mode) && st.st_uid == 0 && st.st_nlink > 1;
}

/*!
 * @brief Whether an entry is none of a volume's state, even moved aside
 *
 * @returns true for such an entry
 */
static bool no_state(int dirfd, const char *name)
{
    (void)dirfd;
    return strstr(name, ".sqlite") == NULL
           && strncmp(name, ".AppleDesktop", 13) != 0
           && strncmp(name, ".AppleDB", 8) != 0
           && strcmp(name, ".") != 0 && strcmp(name, "..") != 0;
}

/*!
 * @brief Find the first entry of a directory that a test picks
 *
 * @param[in]  dirfd  the directory
 * @param[in]  pick   the test
 * @param[out] name   receives the entry's name
 * @param[in]  len    size of name
 * @returns 1 when the directory holds one, 0 when not, -1 with errno set
 *          when it cannot be read
 */
static int find_entry(int dirfd, bool (*pick)(int, const char *), char *name,
                      size_t len)
{
    const int fd = dup(dirfd);
    /* the duplicate shares the offset an earlier scan left at the end, which
     * illumos' rewinddir() of a new stream keeps */
    DIR *d = fd >= 0 && lseek(fd, 0, SEEK_SET) == 0 ? fdopendir(fd) : NULL;
    const struct dirent *de;
    int found = 0;

    if (d == NULL) {
        const int err = errno;

        if (fd >= 0) {
            close(fd);
        }

        errno = err;
        return -1;
    }

    while (!found && (de = readdir(d)) != NULL) {
        if ((found = pick(dirfd, de->d_name))) {
            snprintf(name, len, "%s", de->d_name);
        }
    }

    closedir(d);
    return found;
}

/*!
 * @brief Whether a database directory holds an earlier release's SQLite file
 *
 * @param[in] vol    shared volume
 * @param[in] dirfd  its database directory
 * @returns true for such a directory
 */
static bool holds_earlier_state(const struct vol *vol, int dirfd)
{
    char name[MAXPATHLEN];
    struct stat st = { 0 };
    return snprintf(name, sizeof(name), "%s.sqlite", vol->v_localname)
           < (int)sizeof(name)
           && fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) == 0
           && S_ISREG(st.st_mode) && st.st_uid == 0 && st.st_nlink == 1;
}

/*!
 * @brief Move an entry of a shared volume's database directory aside
 *
 * @param[in] vol    shared volume
 * @param[in] dirfd  its database directory
 * @param[in] name   the entry
 * @param[in] st     the entry's stat
 * @param[in] why    what the entry is, for the log
 * @returns 0, or -1 after a LOG line
 */
int cnid_move_aside(const struct vol *vol, int dirfd, const char *name,
                    const struct stat *st, const char *why)
{
    char aside[MAXPATHLEN];
    uint32_t salt;
    int rc;
    snprintf(aside, sizeof(aside), "%s.%ju", name, (uintmax_t)st->st_ino);

    if ((rc = renameat(dirfd, name, dirfd, aside)) != 0
            && (errno == EEXIST || errno == ENOTEMPTY || errno == ENOTDIR
                || errno == EISDIR)) {
        randombytes(&salt, sizeof(salt));
        snprintf(aside, sizeof(aside), "%s.%ju.%08x", name,
                 (uintmax_t)st->st_ino, (unsigned int)salt);
        rc = renameat(dirfd, name, dirfd, aside);
    }

    if (rc != 0) {
        LOG(log_error, logtype_cnid, "cnid_prepare: %s/%s: %s",
            vol->v_dbpath, name, strerror(errno));
        return -1;
    }

    LOG(log_warning, logtype_cnid, "cnid_prepare: %s/%s, %s, moved to %s",
        vol->v_dbpath, name, why, aside);
    return 0;
}

/*!
 * @brief Give a shared volume's database directory its desktop folder
 *
 * Mode 03770 lets every session add creator folders, which take the group,
 * and remove no other session's.
 *
 * @param[in] vol    shared volume
 * @param[in] dirfd  its database directory
 * @returns 0, or -1 after a LOG line
 */
static int prepare_desktop(const struct vol *vol, int dirfd)
{
    const gid_t sessions = vol->v_obj->options.netatalk_gid;
    struct stat st;
    int fd;

    if (fstatat(dirfd, ".AppleDesktop", &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!S_ISDIR(st.st_mode) && st.st_uid == 0) {
            LOG(log_error, logtype_cnid,
                "cnid_prepare: %s/.AppleDesktop: root's, and no folder; "
                "refused: remove it, and the master makes the folder",
                vol->v_dbpath);
            return -1;
        }

        if (!S_ISDIR(st.st_mode)) {
            LOG(log_warning, logtype_cnid,
                "cnid_prepare: %s/.AppleDesktop: a user's, and no folder; "
                "replaced", vol->v_dbpath);

            if (unlinkat(dirfd, ".AppleDesktop", 0) != 0) {
                LOG(log_error, logtype_cnid,
                    "cnid_prepare: unlink %s/.AppleDesktop: %s", vol->v_dbpath,
                    strerror(errno));
                return -1;
            }
        } else if ((st.st_uid != 0 || (st.st_mode & 0770) != 0770)
                   && cnid_move_aside(vol, dirfd, ".AppleDesktop", &st,
                                      st.st_uid != 0 ? "a user's"
                                      : "root's but closed to its group")
                   != 0) {
            return -1;
        }
    }

    if (mkdirat(dirfd, ".AppleDesktop", 03770) != 0 && errno != EEXIST) {
        LOG(log_error, logtype_cnid, "cnid_prepare: mkdir %s/.AppleDesktop: %s",
            vol->v_dbpath, strerror(errno));
        return -1;
    }

    if ((fd = openat(dirfd, ".AppleDesktop",
                     O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) < 0
            || fstat(fd, &st) != 0) {
        LOG(log_error, logtype_cnid, "cnid_prepare: %s/.AppleDesktop: %s",
            vol->v_dbpath, strerror(errno));

        if (fd >= 0) {
            close(fd);
        }

        return -1;
    }

    if (st.st_uid != 0) {
        LOG(log_error, logtype_cnid,
            "cnid_prepare: %s/.AppleDesktop: a user's folder took the name; "
            "refused", vol->v_dbpath);
        close(fd);
        return -1;
    }

    /* the umask may narrow a new folder, and an existing one keeps its own */
    if ((st.st_gid != sessions && fchown(fd, (uid_t) -1, sessions) != 0)
            || ((st.st_mode & 07777) != 03770 && fchmod(fd, 03770) != 0)) { //NOSONAR c:S5849: set-group-ID gives each entry the sessions' group, and the sticky bit keeps entries to their owners
        LOG(log_error, logtype_cnid, "cnid_prepare: %s/.AppleDesktop: %s",
            vol->v_dbpath, strerror(errno));
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

/*!
 * @brief Make the state a shared volume's sessions cannot make
 *
 * The master calls it at euid 0 after each load of afp.conf, as does
 * cnid_open() in a tool run as root. A private volume's owner makes its own.
 *
 * @param[in] vol  volume
 * @param[in] mod  backend that serves the volume, or NULL
 * @returns 0, or -1 after a LOG line
 */
static int prepare_state(const struct vol *vol, const cnid_module *mod)
{
    char linked[MAXPATHLEN];
    char path[MAXPATHLEN];
    char parent[MAXPATHLEN];
    const char *last;
    struct stat st;
    unsigned int seen;
    size_t shaken;
    size_t closed;
    bool dir_closed;
    mode_t before;
    int parentfd;
    int dirfd;
    int linkrc;
    int ret = 0;

    if ((vol->v_flags & AFPVOL_PRIVATE) || vol->v_dbpath == NULL) {
        return 0;
    }

    const gid_t sessions = vol->v_obj->options.netatalk_gid;
    /* a trailing slash, or a . or .., lets an open follow a link */
    errno = EINVAL;

    if (snprintf(path, sizeof(path), "%s", vol->v_dbpath) >= (int)sizeof(path)
            || *(last = stripped_slashes_basename(path)) == '\0'
            || path_has_dot_component(path, 1)
            || (parentfd = open_parent(path, true, sessions, &last, &seen,
                                       &shaken, &closed)) < 0) {
        const int err = errno;
        LOG(log_error, logtype_cnid, "cnid_prepare: %s: %s%s",
            vol->v_dbpath, strerror(err), *vol->v_dbpath != '/'
            ? "; give 'vol dbpath' as an absolute path" : err == ENOENT
            ? "; make the directories above it, root's with mode 0755"
            : err == EINVAL
            ? "; name a directory below / with no . or .. component"
            : link_errno(err)
            ? "; name the directory itself in 'vol dbpath', with no link on "
            "the way" : "");
        return -1;
    }

    if (!(seen & WALK_ROOTS)) {
        LOG(log_error, logtype_cnid,
            "cnid_prepare: %s: %.*s above it is a user's, or its mode or ACL "
            "lets others write it; refused: set 'vol dbpath' below directories "
            "only root can write", vol->v_dbpath, (int)shaken, path);
        close(parentfd);
        return -1;
    }

    /* sessions reach the directory with their users' ids */
    if (!(seen & WALK_SEARCH)) {
        LOG(log_warning, logtype_cnid,
            "cnid_prepare: %s: %.*s lets neither others nor group "
            NETATALK_GROUP " search it, so other users' sessions cannot open "
            "the volume: set 'vol dbpath' below directories they may search",
            vol->v_dbpath, (int)closed, path);
    }

    /* SQLite opens the files by path, through any link the walk followed */
    snprintf(parent, sizeof(parent), "%.*s", (int)(last - path - 1), path);

    if (!resolved_rooted(vol->v_dbpath, parent[0] != '\0' ? parent : "/")) {
        close(parentfd);
        return -1;
    }

    const bool made = mkdirat(parentfd, last, 0750) == 0;

    if (!made && errno != EEXIST) {
        LOG(log_error, logtype_cnid, "cnid_prepare: mkdir %s: %s", path,
            strerror(errno));
        close(parentfd);
        return -1;
    }

    dirfd = openat(parentfd, last, O_RDONLY | O_DIRECTORY | O_NOFOLLOW
                   | O_CLOEXEC);

    if (dirfd < 0 || fstat(dirfd, &st) != 0) {
        const int err = errno;
        struct stat link;
        const bool symlink = fstatat(parentfd, last, &link,
                                     AT_SYMLINK_NOFOLLOW) == 0
                             && S_ISLNK(link.st_mode);
        LOG(log_error, logtype_cnid, "cnid_prepare: %s: %s%s", path,
            strerror(err), symlink ? "; name the directory itself in 'vol "
            "dbpath', with no link on the way" : "");

        if (dirfd >= 0) {
            close(dirfd);
        }

        close(parentfd);
        return -1;
    }

    close(parentfd);

    if (st.st_uid != 0) {
        LOG(log_error, logtype_cnid,
            "cnid_prepare: %s: owned by uid %ju, not root; refused: set 'vol "
            "dbpath' to a directory of root's", path, (uintmax_t)st.st_uid);
        close(dirfd);
        return -1;
    }

    if (!cnid_dir_trust(dirfd, &st, &dir_closed)) {
        LOG(log_error, logtype_cnid,
            "cnid_prepare: %s: mode %04o, or an ACL beyond it, lets other "
            "users rename what it holds; refused: chmod go-w it and clear its "
            "ACL", path, (unsigned int)(st.st_mode & 07777));
        close(dirfd);
        return -1;
    }

    /* an earlier release left each shared volume's directory at mode 1777,
     * holding only its state; another such, as /var/tmp, is no volume's */
    if (!dir_closed) {
        before = st.st_mode & 07777;

        if (!holds_earlier_state(vol, dirfd)) {
            LOG(log_error, logtype_cnid,
                "cnid_prepare: %s: mode %04o lets other users add entries; "
                "refused: if only this volume uses it, move it aside and the "
                "master makes it again, else set 'vol dbpath' to a directory "
                "of the volume's own", path, (unsigned int)before);
            close(dirfd);
            return -1;
        }

        if ((linkrc = find_entry(dirfd, no_state, linked, sizeof(linked)))
                != 0) {
            LOG(log_error, logtype_cnid,
                "cnid_prepare: %s: mode %04o lets other users add entries, "
                "and it holds %s, no volume's state; refused: set 'vol "
                "dbpath' to a directory of the volume's own", path,
                (unsigned int)before, linkrc < 0 ? strerror(errno) : linked);
            close(dirfd);
            return -1;
        }

        if (fchown(dirfd, (uid_t) -1, sessions) != 0
                || fchmod(dirfd, before & 0750) != 0) {
            LOG(log_error, logtype_cnid, "cnid_prepare: %s: %s", path,
                strerror(errno));
            close(dirfd);
            return -1;
        }

        /* scanned after the narrowing, when only root may add a name */
        if ((linkrc = find_entry(dirfd, root_file_linked, linked,
                                 sizeof(linked))) != 0) {
            const int err = errno;
            (void)fchmod(dirfd, before);

            if (linkrc < 0) {
                LOG(log_error, logtype_cnid, "cnid_prepare: %s: %s; refused",
                    path, strerror(err));
            } else {
                LOG(log_error, logtype_cnid,
                    "cnid_prepare: %s/%s: root's, with a second name made "
                    "while every user could write the directory; refused: "
                    "remove this name, and leave its other names alone", path,
                    linked);
            }

            close(dirfd);
            return -1;
        }

        LOG(log_note, logtype_cnid,
            "cnid_prepare: %s: mode %04o narrowed to %04o, group %s", path,
            (unsigned int)before, (unsigned int)(before & 0750),
            NETATALK_GROUP);
        st.st_mode = (st.st_mode & ~07777) | (before & 0750);
        st.st_gid = sessions;
    }

    /* sessions open the directory with their users' ids and the group */
    if (!made && (st.st_mode & (S_IROTH | S_IXOTH)) != (S_IROTH | S_IXOTH)
            && (st.st_gid != sessions
                || (st.st_mode & (S_IRGRP | S_IXGRP)) != (S_IRGRP | S_IXGRP))) {
        LOG(log_warning, logtype_cnid,
            "cnid_prepare: %s: mode %04o lets neither group %s nor other users "
            "read it, so sessions cannot open the volume: chgrp %s it, and "
            "chmod g+rx it", path, (unsigned int)(st.st_mode & 07777),
            NETATALK_GROUP, NETATALK_GROUP);
    }

    /* a tool's umask must not keep the sessions out of a new directory */
    if (made && (fchown(dirfd, (uid_t) -1, sessions) != 0
                 || ((st.st_mode & 07777) != 0750 && fchmod(dirfd, 0750) != 0))) {
        LOG(log_error, logtype_cnid, "cnid_prepare: %s: %s", path,
            strerror(errno));
        close(dirfd);
        return -1;
    }

    /* the database opens whatever the desktop folder's state */
    (void)prepare_desktop(vol, dirfd);

    if (mod != NULL && mod->cnid_prepare != NULL
            && mod->cnid_prepare(vol, dirfd) != 0) {
        ret = -1;
    }

    close(dirfd);
    return ret;
}

/*!
 * @brief Make the state a shared volume's sessions cannot make, for its backend
 *
 * @param[in] vol  volume
 * @returns 0, or -1 after a LOG line
 */
int cnid_prepare(const struct vol *vol)
{
    return prepare_state(vol, cnid_module_serving(vol->v_cnidscheme));
}

/*!
 * @brief Reject a CNID from a backend that falls in the reserved range
 *
 * An ID under CNID_START means a corrupted database. The first such ID logs
 * an error, and each one sets errno to CNID_ERR_CORRUPT. CNID_INVALID passes
 * with the errno of the backend. Callers read the CNID_ERR_* value to choose
 * between a permanent reply and a retry, and CNID_ERR_DB ends the session.
 * The logger keeps errno, so the value stays until a later call replaces it.
 *
 * @param[in] id  CNID in network order
 * @returns id, or CNID_INVALID
 */
static cnid_t valide(cnid_t id)
{
    if (id == CNID_INVALID) {
        /* the backend classified this one */
        return id;
    }

    /* id is in network byte order; comparing it raw would reject 16 valid
     * CNIDs on little-endian hosts and wave the reserved ids 1-16 through */
    if (ntohl(id) < CNID_START) {
        static int err = 0;

        if (!err) {
            err = 1;
            LOG(log_error, logtype_afpd, "Error: Invalid cnid, corrupted DB?");
        }

        errno = CNID_ERR_CORRUPT;
        return CNID_INVALID;
    }

    return id;
}

/* folder tables a database keeps: one per listing enumerate() saves, and one
 * for the volume root's listing, which no slot keeps */
#define DIRTABS 9

enum dirtab_state { DIRTAB_FREE, DIRTAB_ARMED, DIRTAB_READY, DIRTAB_OFF };

/*! a folder's row, its name kept as a hash */
struct cnid_dirrow {
    uint64_t hash;
    uint64_t dev;
    uint64_t ino;
    cnid_t id;
};

/*! the rows of one folder, indexed by name hash */
struct cnid_dirtab {
    cnid_t did;
    enum dirtab_state state;
    unsigned long armed;       /*!< arm order; the oldest makes room */
    unsigned int calls;        /*!< cnid_add calls while armed */
    time_t loaded;             /*!< the second before the load began */
    uint32_t count;
    uint32_t cap;
    struct cnid_dirrow *rows;
    uint32_t *index;           /*!< row number + 1, 0 for a free slot */
    uint32_t mask;
};

static unsigned long dirtab_clock;

/*!
 * @brief FNV-1a hash of a name
 *
 * @param[in] name  the name
 * @param[in] len   its length
 * @returns the hash
 */
static uint64_t dirtab_hash(const char *name, size_t len)
{
    uint64_t h = 14695981039346656037ULL;

    for (size_t i = 0; i < len; i++) {
        h = (h ^ (unsigned char)name[i]) * 1099511628211ULL;
    }

    return h;
}

/*!
 * @brief Free a table's rows and mark it free
 *
 * @param[in,out] t  the table
 */
static void dirtab_empty(struct cnid_dirtab *t)
{
    free(t->rows);
    free(t->index);
    memset(t, 0, sizeof(*t));
}

/*!
 * @brief The table a folder holds, or NULL
 *
 * @param[in] cdb  CNID database
 * @param[in] did  the folder
 * @returns the table, or NULL
 */
static struct cnid_dirtab *dirtab_of(const struct _cnid_db *cdb, cnid_t did)
{
    for (int i = 0; cdb->cnid_dirtabs != NULL && i < DIRTABS; i++) {
        if (cdb->cnid_dirtabs[i].state != DIRTAB_FREE
                && cdb->cnid_dirtabs[i].did == did) {
            return &cdb->cnid_dirtabs[i];
        }
    }

    return NULL;
}

/*!
 * @brief Take one row of a folder into its table
 *
 * @param[in] ctx   the table
 * @param[in] id    the row's CNID
 * @param[in] name  the row's name
 * @param[in] len   the name's length
 * @param[in] dev   the row's device
 * @param[in] ino   the row's inode
 * @returns 0, or -1 when the rows cannot grow
 */
static int dirtab_take(void *ctx, uint64_t id, const char *name, size_t len,
                       uint64_t dev, uint64_t ino)
{
    struct cnid_dirtab *t = ctx;

    /* a row a backend lookup refuses, or one without its name, stays the
     * backend's to answer */
    if (name == NULL || id == 0 || id > UINT32_MAX) {
        return 0;
    }

    if (t->count == t->cap) {
        uint32_t cap = t->cap ? t->cap * 2 : 1024;
        struct cnid_dirrow *rows = realloc(t->rows, cap * sizeof(*rows));

        if (rows == NULL) {
            return -1;
        }

        t->rows = rows;
        t->cap = cap;
    }

    t->rows[t->count].hash = dirtab_hash(name, len);
    t->rows[t->count].dev = dev;
    t->rows[t->count].ino = ino;
    t->rows[t->count].id = htonl((uint32_t)id);
    t->count++;
    return 0;
}

/*!
 * @brief Load a folder's rows from one backend query
 *
 * A failed query or allocation turns the table off, and the folder's
 * names take the backend; so does a row that finds no free slot within
 * CNID_DIRTAB_PROBES of its own, which names chosen to collide make.
 *
 * @param[in]     cdb  CNID database
 * @param[in,out] t    the folder's table
 */
static void dirtab_load(struct _cnid_db *cdb, struct cnid_dirtab *t)
{
    uint32_t slots = 16;
    t->state = DIRTAB_OFF;
    /* a file's ctime can trail time() by a clock tick */
    t->loaded = time(NULL) - 1;

    if (cdb->cnid_dirlist(cdb, t->did, CNID_DIRTAB_ROWS, dirtab_take,
                          t) != 0) {
        return;
    }

    while (slots < 2 * t->count) {
        slots *= 2;
    }

    if ((t->index = calloc(slots, sizeof(*t->index))) == NULL) {
        return;
    }

    t->mask = slots - 1;

    for (uint32_t r = 0; r < t->count; r++) {
        uint32_t s = (uint32_t)t->rows[r].hash & t->mask;
        int probes = 1;

        while (t->index[s] != 0) {
            if (probes++ == CNID_DIRTAB_PROBES) {
                return;
            }

            s = (s + 1) & t->mask;
        }

        t->index[s] = r + 1;
    }

    t->state = DIRTAB_READY;
}

/*!
 * @brief A loaded table's CNID for a name whose row holds the object's
 *        device and inode
 *
 * @param[in] t     the folder's table
 * @param[in] name  the name
 * @param[in] len   its length
 * @param[in] dev   the object's device, as the backend stores it
 * @param[in] ino   the object's inode
 * @returns the CNID, or CNID_INVALID
 */
static cnid_t dirtab_lookup(const struct cnid_dirtab *t, const char *name,
                            size_t len, uint64_t dev, uint64_t ino)
{
    uint64_t h = dirtab_hash(name, len);
    uint32_t s = (uint32_t)h & t->mask;
    uint32_t r;

    /* the load put every row within CNID_DIRTAB_PROBES slots of its own */
    for (int probes = 0; probes < CNID_DIRTAB_PROBES
            && (r = t->index[s]) != 0; probes++) {
        const struct cnid_dirrow *row = &t->rows[r - 1];

        if (row->hash == h) {
            return row->dev == dev && row->ino == ino ? row->id : CNID_INVALID;
        }

        s = (s + 1) & t->mask;
    }

    return CNID_INVALID;
}

/*!
 * @brief Turn the loaded tables off: a CNID write may have moved a row
 *
 * @param[in] cdb  CNID database
 */
static void dirtab_off(const struct _cnid_db *cdb)
{
    for (int i = 0; cdb->cnid_dirtabs != NULL && i < DIRTABS; i++) {
        if (cdb->cnid_dirtabs[i].state == DIRTAB_READY) {
            cdb->cnid_dirtabs[i].state = DIRTAB_OFF;
        }
    }
}

/*!
 * @brief Let one backend query answer a folder's cnid_add calls
 *
 * The rows load at the folder's (CNID_DIRTAB_MISSES + 1)-th call. Arming a
 * folder again drops its rows, and the least recently armed table makes
 * room.
 *
 * @param[in] cdb  CNID database, where a backend without cnid_dirlist
 *                 arms nothing
 * @param[in] did  the folder
 */
void cnid_dir_arm(struct _cnid_db *cdb, cnid_t did)
{
    struct cnid_dirtab *t;

    if (cdb == NULL || cdb->cnid_dirlist == NULL) {
        return;
    }

    if (cdb->cnid_dirtabs == NULL
            && (cdb->cnid_dirtabs = calloc(DIRTABS, sizeof(*t))) == NULL) {
        return;
    }

    if ((t = dirtab_of(cdb, did)) == NULL) {
        t = &cdb->cnid_dirtabs[0];

        for (int i = 1; i < DIRTABS && t->state != DIRTAB_FREE; i++) {
            if (cdb->cnid_dirtabs[i].state == DIRTAB_FREE
                    || cdb->cnid_dirtabs[i].armed < t->armed) {
                t = &cdb->cnid_dirtabs[i];
            }
        }
    }

    dirtab_empty(t);
    t->did = did;
    t->state = DIRTAB_ARMED;
    t->armed = ++dirtab_clock;
}

/*!
 * @brief Free a folder's table
 *
 * @param[in] cdb  CNID database, or NULL
 * @param[in] did  the folder
 */
void cnid_dir_forget(struct _cnid_db *cdb, cnid_t did)
{
    struct cnid_dirtab *t;

    if (cdb != NULL && (t = dirtab_of(cdb, did)) != NULL) {
        dirtab_empty(t);
    }
}

/*!
 * @brief Let a folder's table answer cnid_add() while its listing's batch
 *        runs, and no table outside one
 *
 * @param[in] cdb  CNID database, or NULL
 * @param[in] did  the folder, CNID_INVALID when the batch ends
 */
void cnid_dir_serve(struct _cnid_db *cdb, cnid_t did)
{
    if (cdb != NULL) {
        cdb->cnid_dirtab_did = did;
    }
}

/*!
 * @brief Close a CNID database through its backend
 *
 * @param[in] db  database, and a NULL one logs an error
 */
void cnid_close(struct _cnid_db *db)
{
    if (NULL == db) {
        LOG(log_error, logtype_afpd, "Error: cnid_close called with NULL argument !");
        return;
    }

    for (int i = 0; db->cnid_dirtabs != NULL && i < DIRTABS; i++) {
        dirtab_empty(&db->cnid_dirtabs[i]);
    }

    free(db->cnid_dirtabs);
    db->cnid_close(db);
}

/*!
 * @brief The device a CNID row records for st: 0 under CNID_FLAG_NODEV
 *
 * Every write, lookup and check of a row's device goes through it.
 *
 * @param[in] cdb  CNID database
 * @param[in] st   stat of the object
 * @returns the device
 */
uint64_t cnid_row_dev(const struct _cnid_db *cdb, const struct stat *st)
{
    return cdb->cnid_db_flags & CNID_FLAG_NODEV ? 0 : (uint64_t)st->st_dev;
}

/*!
 * @brief Add an object to the CNID database or find its existing CNID
 *
 * The call clears errno before it asks the backend, so errno reports the
 * classification of this call only. The result passes through valide.
 * While the folder's listing batch runs, its table answers for an object
 * last changed before the second preceding the table's load, whose row
 * holds the object's device and inode, unless hint names another CNID.
 *
 * @param[in] cdb   CNID database
 * @param[in] st    stat of the object, for the device and inode
 * @param[in] did   CNID of the parent directory
 * @param[in] name  name on disk
 * @param[in] len   length of name, where 0 fails with CNID_ERR_PARAM
 * @param[in] hint  CNID that the metadata of the object carries, or
 *                  CNID_INVALID
 * @returns the CNID, or CNID_INVALID with errno set to a CNID_ERR_* value or 0
 */
cnid_t cnid_add(struct _cnid_db *cdb, const struct stat *st, const cnid_t did,
                const char *name, const size_t len, cnid_t hint)
{
    cnid_t ret;

    if (len == 0) {
        errno = CNID_ERR_PARAM;
        return CNID_INVALID;
    }

    struct cnid_dirtab *t = did == cdb->cnid_dirtab_did
                            ? dirtab_of(cdb, did) : NULL;

    if (t != NULL && t->state == DIRTAB_ARMED
            && ++t->calls > CNID_DIRTAB_MISSES) {
        dirtab_load(cdb, t);
    }

    if (t != NULL && t->state == DIRTAB_READY && st->st_ctime < t->loaded) {
        uint64_t dev = cnid_row_dev(cdb, st);

        if ((ret = dirtab_lookup(t, name, len, dev, (uint64_t)st->st_ino))
                != CNID_INVALID && (hint == CNID_INVALID || hint == ret)) {
            return valide(ret);
        }
    }

    /* Cleared for every backend and caller here, so errno reads as this
     * operation's verdict. Not every backend classifies every failure. */
    errno = 0;
    ret = valide(cdb->cnid_add(cdb, st, did, name, len, hint));
    return ret;
}

/*!
 * @brief Remove a CNID from the database
 *
 * @param[in] cdb  CNID database
 * @param[in] id   CNID to remove
 * @returns the backend result, 0 on success
 */
int cnid_delete(struct _cnid_db *cdb, cnid_t id)
{
    int ret;
    errno = 0;
    dirtab_off(cdb);
    ret = cdb->cnid_delete(cdb, id);
    return ret;
}

/*!
 * @brief Remove a CNID's row if it records did, name, dev, ino
 *
 * @param[in] cdb   CNID database
 * @param[in] id    CNID to remove
 * @param[in] did   the parent the row must record
 * @param[in] name  the name the row must record, as cnid_resolve_row()
 *                  hands it back
 * @param[in] len   length of name, up to MAXPATHLEN
 * @param[in] dev   the device the row must record, as cnid_resolve_row()
 *                  hands it back
 * @param[in] ino   the inode the row must record
 * @returns 1 when the row went, 0 when no row of the CNID records them, or
 *          -1 with errno classified
 */
int cnid_delete_row(struct _cnid_db *cdb, cnid_t id, cnid_t did,
                    const char *name, size_t len, uint64_t dev, uint64_t ino)
{
    errno = 0;
    dirtab_off(cdb);
    return cdb->cnid_delete_row(cdb, id, did, name, len, dev, ino);
}

/*!
 * @brief Look up the CNID of a name in a directory
 *
 * @param[in] cdb   CNID database
 * @param[in] did   CNID of the directory
 * @param[in] name  name on disk
 * @param[in] len   length of name
 * @returns the CNID after valide, or CNID_INVALID
 */
cnid_t cnid_get(struct _cnid_db *cdb, const cnid_t did, char *name,
                const size_t len)
{
    cnid_t ret;
    errno = 0;
    ret = valide(cdb->cnid_get(cdb, did, name, len));
    return ret;
}

/*!
 * @brief Read the stamp of a CNID database
 *
 * A backend without stamps gets the current time instead, which makes every
 * cached CNID stale.
 *
 * @param[in]  cdb     CNID database
 * @param[out] buffer  receives the stamp
 * @param[in]  len     size of buffer
 * @returns the backend result, or for a backend without stamps 0, or -1 when
 *          buffer cannot hold a time_t
 */
int cnid_getstamp(struct _cnid_db *cdb,  void *buffer, const size_t len)
{
    cnid_t ret;
    time_t t;

    if (!cdb->cnid_getstamp) {
        memset(buffer, 0, len);

        /* return the current time. it will invalide cache */
        if (len < sizeof(time_t)) {
            return -1;
        }

        t = time(NULL);
        memcpy(buffer, &t, sizeof(time_t));
        return 0;
    }

    errno = 0;
    ret = cdb->cnid_getstamp(cdb, buffer, len);
    return ret;
}

/*!
 * @brief Whether the CNID table was emptied after this connection opened
 *
 * @param[in] cdb  CNID database
 * @returns 1, 0 also from a backend that cannot tell, or -1 when the backend
 *          cannot read its state
 */
int cnid_was_reset(struct _cnid_db *cdb)
{
    return cdb && cdb->cnid_was_reset ? cdb->cnid_was_reset(cdb) : 0;
}

/*!
 * @brief Look up the CNID of an object by name and parent or by device and
 * inode
 *
 * @param[in] cdb   CNID database
 * @param[in] st    stat of the object
 * @param[in] did   CNID of the parent directory
 * @param[in] name  name on disk
 * @param[in] len   length of name
 * @returns the CNID after valide, or CNID_INVALID
 */
cnid_t cnid_lookup(struct _cnid_db *cdb, const struct stat *st,
                   const cnid_t did,
                   char *name, const size_t len)
{
    cnid_t ret;
    errno = 0;
    ret = valide(cdb->cnid_lookup(cdb, st, did, name, len));
    return ret;
}

/* --------------- */
/*!
 * @brief sl_name_query_seeds() test: whether the backend narrows by a seed
 *
 * @param[in] seed  the seed
 * @param[in] ctx   the CNID database
 * @returns the backend's answer, false for a backend without the test
 */
static bool cnid_find_narrows(const struct sl_name_pattern *seed, void *ctx)
{
    struct _cnid_db *cdb = ctx;
    return cdb->cnid_find_narrows != NULL && cdb->cnid_find_narrows(cdb, seed);
}

/*!
 * @brief Find the CNIDs whose names match a query, in a directory's subtree
 *
 * Centralises parameter validation so all CNID backends behave identically
 * against bad input. A backend that narrows by every seed of the query reads
 * their candidates in one search, otherwise every name. The results are the
 * first matches of the whole query in CNID order, each once, so the buffer's
 * room counts matches. With @p scope_did other than CNID_INVALID only entries
 * beneath that directory match, the directory itself excluded, those above
 * its CNID first.
 *
 * @p more_available, when non-NULL, is false after any failure, the
 * wrapper's included, and true when more matches exist than fit.
 *
 * @param[in]  cdb            CNID database handle
 * @param[in]  query          the name comparisons
 * @param[in]  scope_did      CNID of the scope directory in network byte
 *                            order, or CNID_INVALID for the whole volume
 * @param[out] buffer         receives the CNIDs in network byte order
 * @param[in]  buflen         capacity of @p buffer in bytes, at least
 *                            CNID_FIND_MIN_BUFLEN
 * @param[out] more_available set to true when more matches exist than fit,
 *                            NULL to opt out
 * @returns number of CNIDs written to @p buffer on success, -1 on failure
 *          (errno = CNID_ERR_PARAM for invalid arguments, otherwise the
 *          backend's CNID_ERR_* classification, or 0 where it makes none)
 */
int cnid_find_scoped(struct _cnid_db *cdb, const struct sl_name_query *query,
                     cnid_t scope_did, void *buffer, size_t buflen,
                     bool *more_available)
{
    struct cnid_find_cursor *cursor = NULL;
    int ret = cnid_find_next(cdb, query, scope_did, &cursor, buffer, buflen,
                             more_available);
    cnid_find_end(cursor);
    return ret;
}

/*!
 * @brief cnid_find_scoped() in batches: each call returns the matches that
 *        follow the last call's
 *
 * The batches together hold the results of one cnid_find_scoped() call with
 * a buffer of their sum, in the same order. No statement or transaction stays
 * open between the calls.
 *
 * @param[in]     cdb            CNID database handle
 * @param[in]     query          the name comparisons, the same each call
 * @param[in]     scope_did      as for cnid_find_scoped(), the same each call
 * @param[in,out] cursor         where the search goes on, NULL before the
 *                               first call; cnid_find_end() frees it
 * @param[out]    buffer         receives the CNIDs in network byte order
 * @param[in]     buflen         capacity of @p buffer in bytes, at least
 *                               CNID_FIND_MIN_BUFLEN
 * @param[out]    more_available set to true when more matches follow, NULL to
 *                               opt out
 * @returns as cnid_find_scoped()
 */
int cnid_find_next(struct _cnid_db *cdb, const struct sl_name_query *query,
                   cnid_t scope_did, struct cnid_find_cursor **cursor,
                   void *buffer, size_t buflen, bool *more_available)
{
    const struct sl_name_pattern *seeds[CNID_FIND_MAX_SEEDS];
    int nseeds;
    int ret;

    if (more_available) {
        *more_available = false;
    }

    if (cdb == NULL || cdb->cnid_find == NULL || query == NULL
            || cursor == NULL) {
        LOG(log_error, logtype_cnid,
            "cnid_find: backend does not support cnid_find");
        errno = CNID_ERR_PARAM;
        return -1;
    }

    if (buffer == NULL || buflen < CNID_FIND_MIN_BUFLEN) {
        LOG(log_error, logtype_cnid,
            "cnid_find: buflen %zu must be >= %zu",
            buflen, (size_t)CNID_FIND_MIN_BUFLEN);
        errno = CNID_ERR_PARAM;
        return -1;
    }

    if (*cursor == NULL && (*cursor = calloc(1, sizeof(**cursor))) == NULL) {
        LOG(log_error, logtype_cnid, "cnid_find: out of memory");
        return -1;
    }

    nseeds = sl_name_query_seeds(query, seeds, CNID_FIND_MAX_SEEDS,
                                 cnid_find_narrows, cdb);
    errno = 0;
    ret = cdb->cnid_find(cdb, query, nseeds > 0 ? seeds : NULL, nseeds,
                         scope_did, *cursor, buffer, buflen, more_available);

    if (ret > 0) {
        (*cursor)->after = ((const cnid_t *)buffer)[ret - 1];
    }

    return ret;
}

/*!
 * @brief Free what a name search kept between its batches
 *
 * @param[in] cursor  the search's cursor, or NULL
 */
void cnid_find_end(struct cnid_find_cursor *cursor)
{
    if (cursor != NULL) {
        free(cursor->sc);
        free(cursor->dirs);
        free(cursor);
    }
}

/*!
 * @brief The Id range a pass of a name search reads after a cursor's CNID
 *
 * A folder search reads the Ids above its folder's first, then the rest, so
 * the CNID a batch ends on tells its pass.
 *
 * @param[in]  scope_did  the search's folder, or CNID_INVALID
 * @param[in]  after      the cursor's CNID, CNID_INVALID before the first
 * @param[in]  pass       0 or 1
 * @param[out] lo         receives the Id the range's rows lie above
 * @param[out] hi         receives the Id they reach at most
 * @returns true when the search reads the pass from the cursor on
 */
bool cnid_find_range(cnid_t scope_did, cnid_t after, int pass, uint32_t *lo,
                     uint32_t *hi)
{
    const uint32_t scope = ntohl(scope_did);
    const uint32_t from = ntohl(after);

    if (scope_did == CNID_INVALID) {
        *lo = from;
        *hi = UINT32_MAX;
        return pass == 0;
    }

    if (pass == 0) {
        *lo = MAX(scope, from);
        *hi = UINT32_MAX;
        return from == 0 || from > scope;
    }

    *lo = from <= scope ? from : 0;
    *hi = scope;
    return pass == 1;
}

/*!
 * @brief Tell whether an entry's folder is the search's folder or under it
 *
 * The walk climbs to the search's folder, the root or a kept verdict; a
 * missing or corrupt row, or a loop, leaves the entry outside.
 *
 * @param[in]     cdb  CNID database
 * @param[in,out] sc   the search's folder and the verdicts, zeroed but for
 *                     the folder before the first call
 * @param[in]     did  CNID of the entry's folder, in network order
 * @returns 1 when the entry lies under the search's folder, 0 when outside,
 *          -1 when a resolve fails otherwise, errno classified
 */
int cnid_find_under(struct _cnid_db *cdb, struct cnid_find_scope *sc,
                    cnid_t did)
{
    cnid_t path[MAXPATHLEN / 2];
    char name[12 + MAXPATHLEN + 1];
    size_t n = 0;
    bool under = false;
    bool known = false;

    /* a loop in the table ends at the deepest path MAXPATHLEN holds */
    while (!known && n < MAXPATHLEN / 2) {
        const size_t slot = ntohl(did) % CNID_FIND_SCOPE_CACHE;

        if (did == sc->scope || ntohl(did) < CNID_START) {
            under = did == sc->scope;
            known = true;
        } else if (sc->seen[slot].did == did) {
            under = sc->seen[slot].under;
            known = true;
        } else {
            path[n++] = did;

            /* a rename deletes a row before it adds one: no verdict kept */
            if (cnid_resolve(cdb, &did, name, sizeof(name)) == NULL) {
                return CNID_ERRNO() == CNID_ERR_NOTFOUND
                       || CNID_ERRNO() == CNID_ERR_CORRUPT ? 0 : -1;
            }
        }
    }

    for (size_t i = 0; i < n; i++) {
        const size_t slot = ntohl(path[i]) % CNID_FIND_SCOPE_CACHE;
        sc->seen[slot].did = path[i];
        sc->seen[slot].under = under;
    }

    return under;
}

/*!
 * @brief Order two lines of a schema description
 *
 * @param[in] a  a line
 * @param[in] b  another
 * @returns as strcmp()
 */
static int cnid_schema_order(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/*!
 * @brief Tell whether a table's schema differs from the wanted one, and how
 *
 * The order of the lines does not count; both arrays are sorted in place.
 *
 * @param[in,out] live   the volume's table's lines
 * @param[in]     nlive  their number
 * @param[in,out] want   the lines of the table this netatalk creates
 * @param[in]     nwant  their number
 * @param[out]    what   receives the first difference, for the log
 * @param[in]     size   room in what
 * @returns true when the descriptions differ
 */
bool cnid_schema_differ(char **live, int nlive, char **want, int nwant,
                        char *what, size_t size)
{
    qsort(live, (size_t)nlive, sizeof(*live), cnid_schema_order);
    qsort(want, (size_t)nwant, sizeof(*want), cnid_schema_order);

    for (int i = 0; i < nlive || i < nwant; i++) {
        int order;

        if (i == nlive) {
            order = 1;
        } else if (i == nwant) {
            order = -1;
        } else {
            order = strcmp(live[i], want[i]);
        }

        if (order > 0) {
            snprintf(what, size, "missing %s", want[i]);
            return true;
        }

        if (order < 0) {
            snprintf(what, size, "unexpected %s", live[i]);
            return true;
        }
    }

    return false;
}

/*!
 * @brief Log that a volume's CNID database needs a rebuild, and the command
 *
 * The command names the config file that afpd or dbd read, quoted for a shell.
 *
 * @param[in] vol   the volume
 * @param[in] what  the reason, for the log
 */
void cnid_log_rebuild(const struct vol *vol, const char *what)
{
    const char *conf = vol->v_obj != NULL ? vol->v_obj->options.configfile
                       : NULL;
    char *qconf = conf != NULL ? shell_quote(conf) : NULL;
    char *qpath = shell_quote(vol->v_path);
    LOG(log_error, logtype_cnid,
        "Volume '%s' needs a CNID rebuild: %s. Run: dbd -f%s%s %s",
        vol->v_localname, what, qconf != NULL ? " -F " : "",
        qconf != NULL ? qconf : "", qpath != NULL ? qpath : vol->v_path);
    free(qconf);
    free(qpath);
}

/*!
 * @brief Find the CNIDs for a name string, within names or as whole names
 *
 * @param[in]  cdb            CNID database handle
 * @param[in]  name           the name in the volume's charset, UTF-8 for a
 *                            handle without a volume, NUL-terminated
 * @param[in]  namelen        bytes in @p name, range 1..MAXPATHLEN
 * @param[in]  exact          match whole names, the name's wildcards escaped
 * @param[in]  flags          SL_NAMES_CASE and SL_NAMES_DIACRITIC bits
 * @param[out] buffer         receives the CNIDs in network byte order
 * @param[in]  buflen         capacity of @p buffer in bytes
 * @param[out] more_available set to true when more matches exist than fit,
 *                            NULL to opt out
 * @returns the number of CNIDs, or -1 as cnid_find_scoped() fails
 */
static int cnid_find_string(struct _cnid_db *cdb, const char *name,
                            size_t namelen, bool exact, unsigned int flags,
                            void *buffer, size_t buflen, bool *more_available)
{
    struct sl_name_query *query;
    int ret;

    if (more_available) {
        *more_available = false;
    }

    if (name == NULL || namelen == 0
            || namelen > (size_t)MAXPATHLEN) {
        LOG(log_error, logtype_cnid,
            "cnid_find: invalid name (namelen=%zu, max=%zu)",
            namelen, (size_t)MAXPATHLEN);
        errno = CNID_ERR_PARAM;
        return -1;
    }

    /* the name and the names it matches come in the volume's charset */
    if ((query = sl_name_query_term_in(name, namelen, exact, flags,
                                       cdb != NULL && cdb->cnid_db_vol != NULL
                                       ? cdb->cnid_db_vol->v_volcharset
                                       : CH_UTF8)) == NULL) {
        errno = CNID_ERR_BUSY;
        return -1;
    }

    ret = cnid_find_scoped(cdb, query, CNID_INVALID, buffer, buflen,
                           more_available);
    sl_name_query_free(query);
    return ret;
}

/*!
 * @brief Search the CNID database for entries whose name contains a term
 *
 * The term follows Spotlight's value syntax: '*' matches any run of
 * characters, '?' one character, and a backslash makes the next character
 * literal; a backslash at the end means itself. Letters match without regard
 * to case. Centralises parameter validation so all CNID backends behave
 * identically against bad input.
 *
 * @p more_available, when non-NULL, is false after any failure, the
 * wrapper's included, and true when more matches exist than fit.
 *
 * @param[in]  cdb            CNID database handle
 * @param[in]  name           term to search for in the volume's charset,
 *                            UTF-8 for a handle without a volume,
 *                            NUL-terminated
 * @param[in]  namelen        bytes in @p name, range 1..MAXPATHLEN
 * @param[out] buffer         receives the CNIDs in network byte order
 * @param[in]  buflen         capacity of @p buffer in bytes, at least
 *                            CNID_FIND_MIN_BUFLEN
 * @param[out] more_available set to true when more matches exist than fit,
 *                            NULL to opt out
 * @returns number of CNIDs written to @p buffer on success, -1 on failure
 *          (errno = CNID_ERR_PARAM for invalid arguments, CNID_ERR_BUSY
 *          when the term does not parse, otherwise the backend's CNID_ERR_*
 *          classification, or 0 where it makes none)
 */
int cnid_find(struct _cnid_db *cdb, const char *name, size_t namelen,
              void *buffer, size_t buflen, bool *more_available)
{
    return cnid_find_string(cdb, name, namelen, false, SL_NAMES_CASE, buffer,
                            buflen, more_available);
}

/*!
 * @brief cnid_find() for whole names, every character of the name literal
 *
 * Letters match without regard to case or diacritics, so the result holds
 * every name that a comparison without regard to case takes, I with dot
 * above against i included, for a caller such as Catalog Search that
 * compares each name itself.
 *
 * @param[in]  cdb            CNID database handle
 * @param[in]  name           name to search for in the volume's charset,
 *                            UTF-8 for a handle without a volume,
 *                            NUL-terminated
 * @param[in]  namelen        bytes in @p name, range 1..MAXPATHLEN
 * @param[out] buffer         receives the CNIDs in network byte order
 * @param[in]  buflen         capacity of @p buffer in bytes, at least
 *                            CNID_FIND_MIN_BUFLEN
 * @param[out] more_available set to true when more matches exist than fit,
 *                            NULL to opt out
 * @returns the number of CNIDs, or -1 as cnid_find() fails
 */
int cnid_find_exact(struct _cnid_db *cdb, const char *name, size_t namelen,
                    void *buffer, size_t buflen, bool *more_available)
{
    return cnid_find_string(cdb, name, namelen, true,
                            SL_NAMES_CASE | SL_NAMES_DIACRITIC, buffer, buflen,
                            more_available);
}

/*!
 * @brief Resolve a CNID to the name, parent, device and inode its row records
 *
 * A stored name of "." or ".." means a corrupted database, and the call then
 * fails with CNID_ERR_CORRUPT.
 *
 * @param[in]     cdb     CNID database
 * @param[in,out] id      CNID to resolve, receives the parent CNID or
 *                        CNID_INVALID
 * @param[out]    buffer  work buffer for the name
 * @param[in]     len     size of buffer
 * @param[out]    dev     receives the row's device, for cnid_row_holds()
 * @param[out]    ino     receives the row's inode
 * @returns the name inside buffer, or NULL
 */
char *cnid_resolve_row(struct _cnid_db *cdb, cnid_t *id, void *buffer,
                       size_t len, uint64_t *dev, uint64_t *ino)
{
    char *ret;
    errno = 0;
    ret = cdb->cnid_resolve(cdb, id, buffer, len, dev, ino);

    if (ret && (!strcmp(ret, ".") || !strcmp(ret, ".."))) {
        LOG(log_error, logtype_afpd,
            "cnid_resolve: name is '%s', corrupted db? ", ret);
        /* Match the backend failure contract: without these the caller reads
         * a stale errno and *id still holds the parent DID the backend wrote */
        *id = CNID_INVALID;
        errno = CNID_ERR_CORRUPT;
        ret = NULL;
    }

    return ret;
}

/*!
 * @brief Resolve a CNID to its name and parent directory
 *
 * @param[in]     cdb     CNID database
 * @param[in,out] id      CNID to resolve, receives the parent CNID or
 *                        CNID_INVALID
 * @param[out]    buffer  work buffer for the name
 * @param[in]     len     size of buffer
 * @returns the name inside buffer, or NULL, as cnid_resolve_row() answers
 */
char *cnid_resolve(struct _cnid_db *cdb, cnid_t *id, void *buffer, size_t len)
{
    uint64_t dev;
    uint64_t ino;
    return cnid_resolve_row(cdb, id, buffer, len, &dev, &ino);
}

/*!
 * @brief Tell whether st shows the device and inode a CNID row records
 *
 * @param[in] cdb  CNID database
 * @param[in] dev  the row's device, as cnid_resolve_row() hands it back
 * @param[in] ino  the row's inode
 * @param[in] st   the stat
 * @returns true when cnid_row_dev() of st and st's inode are the row's
 */
bool cnid_row_holds(const struct _cnid_db *cdb, uint64_t dev, uint64_t ino,
                    const struct stat *st)
{
    return dev == cnid_row_dev(cdb, st) && ino == (uint64_t)st->st_ino;
}

/*!
 * @brief Update the name, parent, and stat of a CNID entry
 *
 * @param[in] cdb   CNID database
 * @param[in] id    CNID to update
 * @param[in] st    new stat of the object
 * @param[in] did   new parent CNID
 * @param[in] name  new name on disk
 * @param[in] len   length of name
 * @returns the backend result, 0 on success
 */
int cnid_update(struct _cnid_db *cdb, const cnid_t id, const struct stat *st,
                const cnid_t did, char *name, const size_t len)
{
    int ret;
    errno = 0;
    dirtab_off(cdb);
    ret = cdb->cnid_update(cdb, id, st, did, name, len);
    return ret;
}

/*!
 * @brief Give a CNID's row st's dev and ino if it records did, name, dev, ino
 *
 * The backend holds the row from the check to the update, except on a MySQL
 * table that the open did not read as InnoDB and that its user may not lock,
 * where only the update's own condition guards the row. Under a hold, another
 * session's conditional delete or update of the row waits and then finds it
 * as the update left it, and that session's queries that only read wait only
 * under MySQL's table lock. The update drops as stale another row that
 * records the stat's device and inode.
 *
 * @param[in] cdb      CNID database
 * @param[in] id       CNID whose row changes
 * @param[in] did      the parent the row must record
 * @param[in] name     the name the row must record, as cnid_resolve_row()
 *                     hands it back
 * @param[in] len      length of name, up to MAXPATHLEN
 * @param[in] dev      the device the row must record, as cnid_resolve_row()
 *                     hands it back
 * @param[in] ino      the inode the row must record
 * @param[in] st       stat of the object whose device and inode the row takes
 * @param[in] replace  replaces the object at the name once the row matched,
 *                     inside the hold if any, or NULL
 * @param[in] arg      replace's argument
 * @returns 1 when the row changed, 0 when no row of the CNID records them or,
 *          on MySQL after replace ran, when the row already records the
 *          stat's device and inode or changed after a check without a hold,
 *          or -1 with errno classified, or replace's errno when replace failed
 */
int cnid_update_row(struct _cnid_db *cdb, cnid_t id, cnid_t did,
                    const char *name, size_t len, uint64_t dev, uint64_t ino,
                    const struct stat *st, cnid_replace_fn replace, void *arg)
{
    errno = 0;
    dirtab_off(cdb);
    return cdb->cnid_update_row(cdb, id, did, name, len, dev, ino, st, replace,
                                arg);
}

/*!
 * @brief Drop and recreate the volume's CNID table
 *
 * A backend without a wipe function leaves the database unchanged and
 * reports success.
 *
 * @param[in] cdb  CNID database
 * @returns the backend result, 0 on success
 */
int cnid_wipe(struct _cnid_db *cdb)
{
    int ret = 0;
    errno = 0;
    dirtab_off(cdb);

    if (cdb->cnid_wipe) {
        ret = cdb->cnid_wipe(cdb);
    }

    return ret;
}
