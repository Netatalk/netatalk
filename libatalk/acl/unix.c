/*
 * Copyright (C) 2010 Frank Lahm <franklahm@gmail.com>
 * Copyright (C) 2011 Laura Mueller <laura-mueller@uni-duesseldorf.de>
 * Copyright (C) 2024-2026 Daniel Markstedt <daniel@mindani.net>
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
 * @brief chmod wrappers that keep explicit NFSv4 ACEs and set the POSIX ACL
 * group entry from the mode
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#ifdef HAVE_ACLS

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <atalk/acl.h>
#include <atalk/afp.h>
#include <atalk/logger.h>
#include <atalk/unix.h>
#include <atalk/util.h>

#ifdef HAVE_NFSV4_ACLS

/*!
 * @brief Read the NFSv4 ACL of a file or directory
 *
 * Symlinks and special files report 0 entries. The caller frees the returned
 * array.
 *
 * @param[in]  name     path of the object
 * @param[out] retAces  receives a newly allocated array of the entries, or NULL
 * @returns the number of entries, or -1 on error
 */
int get_nfsv4_acl(const char *name, ace_t **retAces)
{
    int ace_count = -1;
    ace_t *aces;
    struct stat st;
    *retAces = NULL;

    /* Only call acl() for regular files and directories, otherwise just return 0 */
    if (lstat(name, &st) != 0) {
        LOG(log_debug, logtype_afpd, "get_nfsv4_acl(\"%s/%s\"): %s", getcwdpath(), name,
            strerror(errno));
        return -1;
    }

    if (S_ISLNK(st.st_mode))
        /* sorry, no ACLs for symlinks */
    {
        return 0;
    }

    if (!(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) {
        LOG(log_debug, logtype_afpd, "get_nfsv4_acl(\"%s/%s\"): special", getcwdpath(),
            name);
        return 0;
    }

    if ((ace_count = acl(name, ACE_GETACLCNT, 0, NULL)) == 0) {
        LOG(log_debug, logtype_afpd, "get_nfsv4_acl(\"%s/%s\"): 0 ACEs", getcwdpath(),
            name);
        return 0;
    }

    if (ace_count == -1) {
        LOG(log_debug, logtype_afpd,
            "get_nfsv4_acl: acl('%s/%s', ACE_GETACLCNT): ace_count %i, error: %s",
            getcwdpath(), name, ace_count, strerror(errno));
        return -1;
    }

    aces = malloc(ace_count * sizeof(ace_t));

    if (aces == NULL) {
        LOG(log_error, logtype_afpd, "get_nfsv4_acl: malloc error");
        return -1;
    }

    if ((acl(name, ACE_GETACL, ace_count, aces)) == -1) {
        LOG(log_error, logtype_afpd, "get_nfsv4_acl: acl(ACE_GETACL) error");
        free(aces);
        return -1;
    }

    LOG(log_debug9, logtype_afpd, "get_nfsv4_acl: file: %s -> No. of ACEs: %d",
        name, ace_count);
    *retAces = aces;
    return ace_count;
}

/*!
 * @brief Read the NFSv4 ACL of an open file or directory
 *
 * The caller frees the returned array.
 *
 * @param[in]  fd       descriptor of the object
 * @param[out] retAces  receives a newly allocated array of the entries, or NULL
 * @returns the number of entries, or -1 on error
 */
static int fget_nfsv4_acl(int fd, ace_t **retAces)
{
    int ace_count;
    ace_t *aces;
    *retAces = NULL;

    if ((ace_count = facl(fd, ACE_GETACLCNT, 0, NULL)) <= 0) {
        return ace_count;
    }

    if ((aces = malloc(ace_count * sizeof(ace_t))) == NULL) {
        return -1;
    }

    if (facl(fd, ACE_GETACL, ace_count, aces) == -1) {
        free(aces);
        return -1;
    }

    *retAces = aces;
    return ace_count;
}

/*!
 * @brief Join two ACE arrays into a newly allocated array
 *
 * @param[in] aces1      first array
 * @param[in] ace1count  number of entries in aces1
 * @param[in] aces2      second array, appended after aces1
 * @param[in] ace2count  number of entries in aces2
 * @returns the joined array, or NULL when malloc fails
 */
ace_t *concat_aces(ace_t *aces1, int ace1count, ace_t *aces2, int ace2count)
{
    ace_t *new_aces;
    int i, j;

    /* malloc buffer for new ACL */
    if ((new_aces = malloc((ace1count + ace2count) * sizeof(ace_t))) == NULL) {
        LOG(log_error, logtype_afpd, "combine_aces: malloc %s", strerror(errno));
        return NULL;
    }

    /* Copy ACEs from buf1 */
    for (i = 0; i < ace1count;) {
        memcpy(&new_aces[i], &aces1[i], sizeof(ace_t));
        i++;
    }

    j = i;

    /* Copy ACEs from buf2 */
    for (i = 0; i < ace2count;) {
        memcpy(&new_aces[j], &aces2[i], sizeof(ace_t));
        i++;
        j++;
    }

    return new_aces;
}

/*!
 * @brief Drop the owner@, group@, and everyone@ entries from an ACE array
 *
 * On success with a nonempty input, free the old array and store the new
 * array in saces. The caller owns any remaining entries. An empty input or
 * an allocation failure leaves saces unchanged.
 *
 * @param[in,out] saces      ACE array, replaced by the remaining entries or NULL
 * @param[in]     sacecount  number of entries
 * @returns the number of remaining entries, or -1 when malloc fails
 */
int strip_trivial_aces(ace_t **saces, int sacecount)
{
    int i, j;
    int nontrivaces = 0;
    ace_t *aces = *saces;
    ace_t *new_aces;

    if (aces == NULL || sacecount <= 0) {
        return 0;
    }

    /* Count non-trivial ACEs */
    for (i = 0; i < sacecount;) {
        if (!(aces[i].a_flags & (ACE_OWNER | ACE_GROUP | ACE_EVERYONE))) {
            nontrivaces++;
        }

        i++;
    }

    if (nontrivaces == 0) {
        free(aces);
        *saces = NULL;
        return 0;
    }

    /* malloc buffer for new ACL */
    if ((new_aces = malloc(nontrivaces * sizeof(ace_t))) == NULL) {
        LOG(log_error, logtype_afpd, "strip_trivial_aces: malloc %s", strerror(errno));
        return -1;
    }

    /* Copy non-trivial ACEs */
    for (i = 0, j = 0; i < sacecount;) {
        if (!(aces[i].a_flags & (ACE_OWNER | ACE_GROUP | ACE_EVERYONE))) {
            memcpy(&new_aces[j], &aces[i], sizeof(ace_t));
            j++;
        }

        i++;
    }

    free(aces);
    *saces = new_aces;
    LOG(log_debug7, logtype_afpd, "strip_trivial_aces: non-trivial ACEs: %d",
        nontrivaces);
    return nontrivaces;
}

/*!
 * @brief Keep only the owner@, group@, and everyone@ entries of an ACE array
 *
 * The call frees the old array and stores a new one in saces.
 *
 * @param[in,out] saces      ACE array, replaced by the remaining entries
 * @param[in]     sacecount  number of entries
 * @returns the number of remaining entries, or -1 when malloc fails
 */
int strip_nontrivial_aces(ace_t **saces, int sacecount)
{
    int i, j;
    int trivaces = 0;
    ace_t *aces = *saces;
    ace_t *new_aces;

    /* Count trivial ACEs */
    for (i = 0; i < sacecount;) {
        if ((aces[i].a_flags & (ACE_OWNER | ACE_GROUP | ACE_EVERYONE))) {
            trivaces++;
        }

        i++;
    }

    /* malloc buffer for new ACL */
    if ((new_aces = malloc(trivaces * sizeof(ace_t))) == NULL) {
        LOG(log_error, logtype_afpd, "strip_nontrivial_aces: malloc %s",
            strerror(errno));
        return -1;
    }

    /* Copy trivial ACEs */
    for (i = 0, j = 0; i < sacecount;) {
        if ((aces[i].a_flags & (ACE_OWNER | ACE_GROUP | ACE_EVERYONE))) {
            memcpy(&new_aces[j], &aces[i], sizeof(ace_t));
            j++;
        }

        i++;
    }

    /* Free old ACEs */
    free(aces);
    *saces = new_aces;
    LOG(log_debug7, logtype_afpd, "strip_nontrivial_aces: trivial ACEs: %d",
        trivaces);
    return trivaces;
}

/*!
 * @brief Change a file's mode, by name or descriptor, and keep its explicit
 * NFSv4 ACEs
 *
 * A folder given by name is opened first: under the new mode "." may no longer
 * resolve for its owner. A regular file is not, as closing it would drop the
 * session's locks. The call works in 7 steps:
 *
 * 1. Read the ACL. A failed read or an empty ACL falls back to plain chmod.
 * 2. Drop the owner@, group@, and everyone@ entries, which the mode replaces.
 * 3. Run chmod with the new mode. If no explicit entries remain, chmod alone
 *    suffices, including on filesystems that synthesize an ACL from mode bits.
 * 4. Read the ACL again. Solaris up to onnv132 keeps the explicit entries here,
 *    and onnv145 and OpenIndiana drop them.
 * 5. Keep only the owner@, group@, and everyone@ entries of the new ACL.
 * 6. Join the explicit entries of the old ACL with the mode entries of the new
 *    one.
 * 7. Set the joined ACL.
 *
 * @param[in] name  path of the object, or NULL with fd
 * @param[in] fd    descriptor of the object, or -1 with name
 * @param[in] mode  new mode
 * @returns 0, or -1 with errno set
 */
int nfsv4_chmod(const char *name, int fd, mode_t mode)
{
    int ret = -1;
    int noaces, nnaces;
    int folder = -1;
    ace_t *oacl = NULL, *nacl = NULL, *cacl = NULL;
    LOG(log_debug, logtype_afpd, "nfsv4_chmod(\"%s/%s\", %04o)",
        getcwdpath(), name ? name : "(descriptor)", mode);

    if (fd < 0) {
        fd = folder = open(name, O_SEARCH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    }

    noaces = fd >= 0 ? fget_nfsv4_acl(fd, &oacl)
             : get_nfsv4_acl(name, &oacl); /* (1) */

    if (noaces > 0
            && (noaces = strip_trivial_aces(&oacl, noaces)) == -1) { /* (2) */
        goto exit;
    }

    ret = fd >= 0 ? fchmod(fd, mode) : chmod(name, mode); /* (3) */

    if (ret != 0 || noaces <= 0) {
        goto exit;
    }

    ret = -1;

    if ((nnaces = fd >= 0 ? fget_nfsv4_acl(fd, &nacl)
                  : get_nfsv4_acl(name, &nacl)) == -1) { /* (4) */
        goto exit;
    }

    if ((nnaces = strip_nontrivial_aces(&nacl, nnaces)) == -1) { /* (5) */
        goto exit;
    }

    if ((cacl = concat_aces(oacl, noaces, nacl, nnaces)) == NULL) { /* (6) */
        goto exit;
    }

    ret = fd >= 0 ? facl(fd, ACE_SETACL, noaces + nnaces, cacl)
          : acl(name, ACE_SETACL, noaces + nnaces, cacl); /* (7) */

    if (ret != 0) {
        LOG(log_error, logtype_afpd, "nfsv4_chmod: error setting acl: %s",
            strerror(errno));
    }

exit:

    if (folder >= 0) {
        const int err = errno;
        close(folder);
        errno = err;
    }

    if (oacl) {
        free(oacl);
    }

    if (nacl) {
        free(nacl);
    }

    if (cacl) {
        free(cacl);
    }

    LOG(log_debug, logtype_afpd, "nfsv4_chmod(\"%s/%s\", %04o): result: %d",
        getcwdpath(), name ? name : "(descriptor)", mode, ret);
    return ret;
}

#endif /* HAVE_NFSV4_ACLS */

#ifdef HAVE_POSIX_ACLS

#define SEARCH_GROUP_OBJ 0x01
#define SEARCH_MASK 0x02

/*!
 * @brief Change the mode of a file and keep its POSIX ACL group entry in step
 *
 * On an object with an extended ACL, chmod changes ACL_MASK instead of
 * ACL_GROUP_OBJ, as POSIX 1003.1e draft 17 section 23.1.2 defines. macOS
 * clients do not expect that. After chmod the call therefore sets
 * ACL_GROUP_OBJ from the group bits of mode and recalculates ACL_MASK. BSD
 * systems drop the bits above 0777 first, because ZFS on FreeBSD refuses the
 * setgid bit there.
 *
 * @param[in] name  path of the object
 * @param[in] mode  new mode
 * @returns 0, or -1 on error
 */
int posix_chmod(const char *name, mode_t mode)
{
    int ret = 0;
    int entry_id = ACL_FIRST_ENTRY;
    acl_entry_t entry;
    acl_entry_t group_entry;
    acl_tag_t tag;
    acl_t acl;
    uint8_t not_found = (SEARCH_GROUP_OBJ | SEARCH_MASK); /* used as flags */
    LOG(log_maxdebug, logtype_afpd, "posix_chmod(\"%s\", mode: %04o) BEGIN",
        fullpathname(name), mode);
    /* Call chmod() first because there might be some special bits to be set which
     * aren't related to access control.
     */
#ifdef BSD4_4
    /*
     * On FreeBSD chmod_acl() ends up in here too, but on
     * FreeBSD sine ~9.1 with ZFS doesn't allow setting the g+s bit.
     * Fixes PR #491.
     */
    mode &= 0777;
#endif
    ret = chmod(name, mode);

    if (ret) {
        goto done;
    }

    /* Check if the underlying filesystem supports ACLs. */
    acl = acl_get_file(name, ACL_TYPE_ACCESS);

    if (acl) {
        /* There is no need to keep iterating once we have found ACL_GROUP_OBJ and ACL_MASK. */
        while ((acl_get_entry(acl, entry_id, &entry) == 1) && not_found) {
            entry_id = ACL_NEXT_ENTRY;
            ret = acl_get_tag_type(entry, &tag);

            if (ret) {
                LOG(log_error, logtype_afpd, "posix_chmod: Failed to get tag type.");
                goto cleanup;
            }

            switch (tag) {
            case ACL_GROUP_OBJ:
                group_entry = entry;
                not_found &= ~SEARCH_GROUP_OBJ;
                break;

            case ACL_MASK:
                not_found &= ~SEARCH_MASK;
                break;

            default:
                break;
            }
        }

        if (!not_found) {
            /* The filesystem object has extended ACLs. We have to update ACL_GROUP_OBJ
             * with the group permissions.
             */
            acl_permset_t permset;
            acl_perm_t perm = 0;
            ret = acl_get_permset(group_entry, &permset);

            if (ret) {
                LOG(log_error, logtype_afpd, "posix_chmod: Can't get permset.");
                goto cleanup;
            }

            ret = acl_clear_perms(permset);

            if (ret) {
                goto cleanup;
            }

            if (mode & S_IXGRP) {
                perm |= ACL_EXECUTE;
            }

            if (mode & S_IWGRP) {
                perm |= ACL_WRITE;
            }

            if (mode & S_IRGRP) {
                perm |= ACL_READ;
            }

            ret = acl_add_perm(permset, perm);

            if (ret) {
                goto cleanup;
            }

            ret = acl_set_permset(group_entry, permset);

            if (ret) {
                LOG(log_error, logtype_afpd, "posix_chmod: Can't set permset.");
                goto cleanup;
            }

            /* also update ACL_MASK */
            ret = acl_calc_mask(&acl);

            if (ret) {
                LOG(log_error, logtype_afpd, "posix_chmod: acl_calc_mask failed.");
                goto cleanup;
            }

            ret = acl_set_file(name, ACL_TYPE_ACCESS, acl);
        }

cleanup:
        acl_free(acl);
    }

done:
    LOG(log_maxdebug, logtype_afpd, "posix_chmod(\"%s\", mode: %04o): END: %d",
        fullpathname(name), mode, ret);
    return ret;
}

/*!
 * @brief Change the mode of an open file and keep its POSIX ACL group entry in
 * step
 *
 * The call works like posix_chmod on a descriptor, without the BSD bit mask.
 *
 * @param[in] fd    descriptor of the object
 * @param[in] mode  new mode
 * @returns 0, or -1 on error
 */
int posix_fchmod(int fd, mode_t mode)
{
    int ret = 0;
    int entry_id = ACL_FIRST_ENTRY;
    acl_entry_t entry;
    acl_entry_t group_entry;
    acl_tag_t tag;
    acl_t acl;
    uint8_t not_found = (SEARCH_GROUP_OBJ | SEARCH_MASK); /* used as flags */
    /* Call chmod() first because there might be some special bits to be set which
     * aren't related to access control.
     */
    ret = fchmod(fd, mode);

    if (ret) {
        goto done;
    }

    /* Check if the underlying filesystem supports ACLs. */
    acl = acl_get_fd(fd);

    if (acl) {
        /* There is no need to keep iterating once we have found ACL_GROUP_OBJ and ACL_MASK. */
        while ((acl_get_entry(acl, entry_id, &entry) == 1) && not_found) {
            entry_id = ACL_NEXT_ENTRY;
            ret = acl_get_tag_type(entry, &tag);

            if (ret) {
                LOG(log_error, logtype_afpd, "posix_fchmod: Failed to get tag type.");
                goto cleanup;
            }

            switch (tag) {
            case ACL_GROUP_OBJ:
                group_entry = entry;
                not_found &= ~SEARCH_GROUP_OBJ;
                break;

            case ACL_MASK:
                not_found &= ~SEARCH_MASK;
                break;

            default:
                break;
            }
        }

        if (!not_found) {
            /* The filesystem object has extended ACLs. We have to update ACL_GROUP_OBJ
             * with the group permissions.
             */
            acl_permset_t permset;
            acl_perm_t perm = 0;
            ret = acl_get_permset(group_entry, &permset);

            if (ret) {
                LOG(log_error, logtype_afpd, "posix_fchmod: Can't get permset.");
                goto cleanup;
            }

            ret = acl_clear_perms(permset);

            if (ret) {
                goto cleanup;
            }

            if (mode & S_IXGRP) {
                perm |= ACL_EXECUTE;
            }

            if (mode & S_IWGRP) {
                perm |= ACL_WRITE;
            }

            if (mode & S_IRGRP) {
                perm |= ACL_READ;
            }

            ret = acl_add_perm(permset, perm);

            if (ret) {
                goto cleanup;
            }

            ret = acl_set_permset(group_entry, permset);

            if (ret) {
                LOG(log_error, logtype_afpd, "posix_fchmod: Can't set permset.");
                goto cleanup;
            }

            /* also update ACL_MASK */
            ret = acl_calc_mask(&acl);

            if (ret) {
                LOG(log_error, logtype_afpd, "posix_fchmod: acl_calc_mask failed.");
                goto cleanup;
            }

            ret = acl_set_fd(fd, acl);
        }

cleanup:
        acl_free(acl);
    }

done:
    return ret;
}

#endif /* HAVE_POSIX_ACLS */

#endif /* HAVE_ACLS */
