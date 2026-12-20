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
 * @brief Portable ACL retrieval, modification and permission helpers
 */

#ifndef ATALK_ACL_H
#define ATALK_ACL_H

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#ifdef HAVE_ACLS

#define O_NETATALK_ACL (O_NOFOLLOW << 1)
#define O_IGNORE (O_NOFOLLOW << 2)

#ifdef HAVE_SOLARIS_ACLS
#include <sys/acl.h>
#endif

#ifdef HAVE_FREEBSD_SUNACL
#include <sunacl.h>
#endif

#ifdef HAVE_NFSV4_ACLS

#define chmod_acl(name, mode) nfsv4_chmod((name), -1, (mode))
#define fchmod_acl(fd, mode) nfsv4_chmod(NULL, (fd), (mode))

extern int get_nfsv4_acl(const char *name, ace_t **retAces);
extern int remove_nfsv4_acl_vfs(const char *name);
extern int strip_trivial_aces(ace_t **saces, int sacecount);
extern int strip_nontrivial_aces(ace_t **saces, int sacecount);
extern ace_t *concat_aces(ace_t *aces1, int ace1count, ace_t *aces2,
                          int ace2count);
extern int nfsv4_chmod(const char *name, int fd, mode_t mode);

#endif  /* HAVE_NFSV4_ACLS */

#ifdef HAVE_POSIX_ACLS
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/acl.h>

#define chmod_acl posix_chmod
#define fchmod_acl posix_fchmod

extern int remove_posix_acl_vfs(const char *name);
extern int copy_posix_acl(int srcfd, int dstfd);
extern int posix_chmod(const char *name, mode_t mode);
extern int posix_fchmod(int fd, mode_t mode);

#endif /* HAVE_POSIX_ACLS */

#else /* HAVE_ACLS=no */

#define O_NETATALK_ACL 0
#define O_IGNORE 0
#define chmod_acl chmod
#define fchmod_acl fchmod

#endif /* HAVE_ACLS */

#endif /* ATALK_ACL_H */
