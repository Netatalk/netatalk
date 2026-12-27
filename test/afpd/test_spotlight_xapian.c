/*
 * Copyright (C) 2026 Daniel Markstedt <daniel@mindani.net>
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
 * @brief Component tests for the Xapian Spotlight backend and C++ wrapper
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#ifdef NDEBUG
#undef NDEBUG
#endif

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <membership.h>
#include <sys/acl.h>
#endif
#include <sys/stat.h>
#include <unistd.h>

#include <talloc.h>

#include <atalk/cnid.h>
#include <atalk/dalloc.h>
#include <atalk/spotlight.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#include "etc/spotlight/spotlight_private.h"
#include "etc/spotlight/xapian/sl_xapian.h"
#include "xapian_peer_helper.h"

/*
 * Stubs for afpd symbols referenced by sl_xapian.c so this test binary can
 * exercise both the C++ wrapper and sl_xapian_ops in isolation.
 */
bool sl_path_in_scope(const char *path, const char *scope)
{
    size_t slen;

    if (scope == NULL || scope[0] == '\0' || strcmp(scope, "/") == 0) {
        return true;
    }

    if (strcmp(path, scope) == 0) {
        return true;
    }

    slen = strlen(scope);
    return strncmp(path, scope, slen) == 0 && path[slen] == '/';
}

bool add_filemeta(sl_array_t *reqinfo _U_,
                  sl_array_t *fm_array _U_,
                  const char *path _U_,
                  const struct stat *sp _U_)
{
    return true;
}

void cnid_volume_reset(struct vol *vol _U_)
{
    /* No-op stub for isolated Spotlight backend unit tests. */
}

static int remove_tree(const char *path)
{
    struct stat st;

    if (lstat(path, &st) != 0) {
        return errno == ENOENT ? 0 : -1;
    }

    if (S_ISDIR(st.st_mode)) {
        DIR *dir;
        const struct dirent *de;
        (void)chmod(path, 0700);
        dir = opendir(path);

        if (dir == NULL) {
            return -1;
        }

        while ((de = readdir(dir)) != NULL) {
            char child[PATH_MAX];

            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
                continue;
            }

            snprintf(child, sizeof(child), "%s/%s", path, de->d_name);
            (void)remove_tree(child);
        }

        closedir(dir);
        return rmdir(path);
    }

    (void)chmod(path, 0600);
    return unlink(path);
}

static void write_file_mode(const char *path, const char *content, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0);

    if (content != NULL && content[0] != '\0') {
        size_t len = strlen(content);
        assert(write(fd, content, len) == (ssize_t)len);
    }

    assert(fchmod(fd, mode) == 0);
    assert(close(fd) == 0);
}

static char *make_test_root(void)
{
    char tmpl[PATH_MAX];
    char *dir;
    snprintf(tmpl, sizeof(tmpl), "%s/netatalk-xapian-test-XXXXXX", tmpdir());
    dir = mkdtemp(tmpl);
    assert(dir != NULL);
    return strdup(dir);
}

static bool paths_contain_suffix(char **paths, size_t count, const char *suffix)
{
    size_t slen = strlen(suffix);

    for (size_t i = 0; i < count; i++) {
        size_t plen = strlen(paths[i]);

        if (plen >= slen && strcmp(paths[i] + plen - slen, suffix) == 0) {
            return true;
        }
    }

    return false;
}

/*!
 * @brief Verify basic reconcile, name search, body search, and mode 0600
 *        text exclusion
 */
static void test_baseline_reconcile_and_query(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char f_pub[PATH_MAX];
    char f_priv[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(db_dir, 0700) == 0);
    snprintf(f_pub, sizeof(f_pub), "%s/public_doc.txt", vol_dir);
    snprintf(f_priv, sizeof(f_priv), "%s/private_doc.txt", vol_dir);
    write_file_mode(f_pub, "publicneedle alpha", 0644);
    write_file_mode(f_priv, "secretneedle omega", 0600);
    assert(sl_xapian_reconcile(db_dir, vol_dir, "vol-uuid-1",
                               errbuf, sizeof(errbuf)) == 0);
    assert(sl_xapian_index_ready(db_dir, vol_dir, "vol-uuid-1",
                                 errbuf, sizeof(errbuf)) == 1);
    /* Public body text is searchable */
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemTextContent==\"publicneedle\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 1);
    assert(paths_contain_suffix(paths, count, "/public_doc.txt"));
    sl_xapian_free_paths(paths, count);
    paths = NULL;
    count = 0;
    /* Mode 0600 body text is not indexed */
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemTextContent==\"secretneedle\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - baseline reconcile and query\n");
}

/*!
 * @brief Phase 0 reproduction: concurrent reconcile fails on Xapian write lock
 */
static void test_repro_concurrent_reconcile_contention(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char f_one[PATH_MAX];
    char errbuf[512] = {0};
    struct xapian_peer peer = { .pid = -1 };
    int rc;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(db_dir, 0700) == 0);
    snprintf(f_one, sizeof(f_one), "%s/first.txt", vol_dir);
    write_file_mode(f_one, "hello world", 0644);
    assert(xapian_peer_hold_writer(&peer, db_dir) == 0);
    rc = sl_xapian_reconcile(db_dir, vol_dir, "vol-uuid-race",
                             errbuf, sizeof(errbuf));
    xapian_peer_release(&peer);
    /* Before Phase 2, contention fails directly with DatabaseLockError */
    assert(rc != 0);
    assert(strstr(errbuf, "lock") != NULL || strstr(errbuf, "Lock") != NULL);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - repro: concurrent reconcile fails on write lock (%s)\n",
           errbuf);
}

/*!
 * @brief Phase 0 reproduction: event during busy writer fails both upsert and
 *        mark_dirty, dropping the update
 */
static void test_repro_event_during_busy_writer(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char f_init[PATH_MAX];
    char f_new[PATH_MAX];
    char errbuf[512] = {0};
    char dirty_err[512] = {0};
    struct xapian_peer peer = { .pid = -1 };
    int upsert_rc;
    int dirty_rc;
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(db_dir, 0700) == 0);
    snprintf(f_init, sizeof(f_init), "%s/init.txt", vol_dir);
    write_file_mode(f_init, "initial", 0644);
    assert(sl_xapian_reconcile(db_dir, vol_dir, "vol-uuid-ev",
                               errbuf, sizeof(errbuf)) == 0);
    assert(xapian_peer_hold_writer(&peer, db_dir) == 0);
    snprintf(f_new, sizeof(f_new), "%s/arrived_during_lock.txt", vol_dir);
    write_file_mode(f_new, "missed update", 0644);
    upsert_rc = sl_xapian_upsert_path(db_dir, vol_dir, "vol-uuid-ev", f_new,
                                      errbuf, sizeof(errbuf));
    dirty_rc = sl_xapian_mark_dirty(db_dir, dirty_err, sizeof(dirty_err));
    xapian_peer_release(&peer);
    /* Before Phases 2-3, both fail and index still reports ready without f_new */
    assert(upsert_rc != 0);
    assert(dirty_rc != 0);
    assert(sl_xapian_index_ready(db_dir, vol_dir, "vol-uuid-ev",
                                 errbuf, sizeof(errbuf)) == 1);
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemFSName==\"arrived_during_lock*\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - repro: busy writer drops event and mark_dirty fails\n");
}

/*!
 * @brief Phase 1: unreadable matches do not consume the result limit
 */
static void test_unreadable_matches_do_not_consume_limit(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char path[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(db_dir, 0700) == 0);

    for (int i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "%s/limitneedle_unreadable_%d.txt",
                 vol_dir, i);
        write_file_mode(path, "hidden", 0000);
    }

    for (int i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/limitneedle_readable_%d.txt",
                 vol_dir, i);
        write_file_mode(path, "visible", 0644);
    }

    assert(sl_xapian_reconcile(db_dir, vol_dir, "vol-uuid-lim",
                               errbuf, sizeof(errbuf)) == 0);
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemFSName==\"limitneedle*\"cd",
                           0, 2, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 2);
    assert(more == 0);

    for (size_t i = 0; i < count; i++) {
        assert(strstr(paths[i], "limitneedle_readable_") != NULL);
    }

    sl_xapian_free_paths(paths, count);
    /* With limit = 1, only 1 readable result returns and more == 1 */
    paths = NULL;
    count = 0;
    more = 0;
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemFSName==\"limitneedle*\"cd",
                           0, 1, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 1);
    assert(more == 1);
    assert(strstr(paths[0], "limitneedle_readable_") != NULL);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - unreadable matches do not consume result limit\n");
}

/*!
 * @brief Phase 1: unlimited queries (limit == 0) page cleanly across >256 docs
 */
static void test_paged_unlimited_query(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char path[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(db_dir, 0700) == 0);

    for (int i = 0; i < 310; i++) {
        snprintf(path, sizeof(path), "%s/pagedfile-%03d.txt", vol_dir, i);
        write_file_mode(path, "pagedtext", 0644);
    }

    assert(sl_xapian_reconcile(db_dir, vol_dir, "vol-uuid-paged",
                               errbuf, sizeof(errbuf)) == 0);
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemFSName==\"pagedfile*\"cd",
                           0, 0, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 310);
    assert(more == 0);
    sl_xapian_free_paths(paths, count);
    paths = NULL;
    count = 0;
    more = 0;
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemTextContent==\"pagedtext\"cd",
                           0, 0, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 310);
    assert(more == 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - unlimited query pages across 310 documents\n");
}

/*!
 * @brief Phase 1: body text requires every ancestor directory up to the volume
 *        root to be world-searchable (S_IXOTH), both in reconcile and upsert
 */
static void test_ancestor_dir_mode_gates_body_text(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char priv_dir[PATH_MAX];
    char pub_dir[PATH_MAX];
    char f_in_priv[PATH_MAX];
    char f_in_pub[PATH_MAX];
    char f_upsert_priv[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", root);
    snprintf(priv_dir, sizeof(priv_dir), "%s/privdir", vol_dir);
    snprintf(pub_dir, sizeof(pub_dir), "%s/pubdir", vol_dir);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(db_dir, 0700) == 0);
    assert(mkdir(priv_dir, 0700) == 0);
    assert(mkdir(pub_dir, 0711) == 0);
    snprintf(f_in_priv, sizeof(f_in_priv), "%s/inside_priv.txt", priv_dir);
    snprintf(f_in_pub, sizeof(f_in_pub), "%s/inside_pub.txt", pub_dir);
    write_file_mode(f_in_priv, "hiddenbyancestortoken", 0644);
    write_file_mode(f_in_pub, "visiblebyancestortoken", 0644);
    assert(sl_xapian_reconcile(db_dir, vol_dir, "vol-uuid-anc",
                               errbuf, sizeof(errbuf)) == 0);
    /* Filename inside 0700 dir is still indexed, body text is NOT */
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemFSName==\"inside_priv*\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    paths = NULL;
    count = 0;
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemTextContent==\"hiddenbyancestortoken\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    /* Body text inside 0711 dir IS indexed */
    paths = NULL;
    count = 0;
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemTextContent==\"visiblebyancestortoken\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    /* Same guarantee holds for incremental upsert */
    snprintf(f_upsert_priv, sizeof(f_upsert_priv), "%s/upsert_priv.txt",
             priv_dir);
    write_file_mode(f_upsert_priv, "upserthiddenancestor", 0644);
    assert(sl_xapian_upsert_path(db_dir, vol_dir, "vol-uuid-anc",
                                 f_upsert_priv, errbuf, sizeof(errbuf)) == 0);
    paths = NULL;
    count = 0;
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemTextContent==\"upserthiddenancestor\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - ancestor directory S_IXOTH gates body text extraction\n");
}

/*!
 * @brief Phase 1: files carrying extended ACLs skip body text extraction
 */
static void test_extended_acl_gates_body_text(void)
{
#if defined(__APPLE__)
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char f_acl[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    acl_t acl = acl_init(1);
    acl_entry_t entry = NULL;
    acl_permset_t perms = NULL;
    uuid_t uid_uuid;
    bool acl_applied = false;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(db_dir, 0700) == 0);
    snprintf(f_acl, sizeof(f_acl), "%s/acl_doc.txt", vol_dir);
    write_file_mode(f_acl, "aclprotectedtoken", 0644);

    if (acl != NULL
            && mbr_uid_to_uuid(geteuid(), uid_uuid) == 0
            && acl_create_entry(&acl, &entry) == 0
            && acl_set_tag_type(entry, ACL_EXTENDED_ALLOW) == 0
            && acl_set_qualifier(entry, uid_uuid) == 0
            && acl_get_permset(entry, &perms) == 0
            && acl_add_perm(perms, ACL_READ_DATA) == 0
            && acl_set_file(f_acl, ACL_TYPE_EXTENDED, acl) == 0) {
        acl_applied = true;
    }

    if (acl != NULL) {
        acl_free(acl);
    }

    if (acl_applied) {
        assert(sl_xapian_reconcile(db_dir, vol_dir, "vol-uuid-acl",
                                   errbuf, sizeof(errbuf)) == 0);
        /* Filename is indexed, but body text is skipped because of the ACL */
        assert(sl_xapian_query(db_dir, vol_dir,
                               "kMDItemFSName==\"acl_doc*\"cd",
                               0, 10, NULL, NULL, &paths, &count, &more,
                               errbuf, sizeof(errbuf)) == 0);
        assert(count == 1);
        sl_xapian_free_paths(paths, count);
        paths = NULL;
        count = 0;
        assert(sl_xapian_query(db_dir, vol_dir,
                               "kMDItemTextContent==\"aclprotectedtoken\"cd",
                               0, 10, NULL, NULL, &paths, &count, &more,
                               errbuf, sizeof(errbuf)) == 0);
        assert(count == 0);
        sl_xapian_free_paths(paths, count);
        printf("ok - extended ACL gates body text extraction\n");
    } else {
        printf("ok - extended ACL test skipped (filesystem ACL unsupported)\n");
    }

    assert(remove_tree(root) == 0);
    free(root);
#else
    printf("ok - extended ACL test (platform check)\n");
#endif
}

/*!
 * @brief Phase 1: fd-relative walk ignores symlinks to files and directories
 */
static void test_symlink_not_followed_during_walk(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char outside_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char outside_file[PATH_MAX];
    char link_dir[PATH_MAX];
    char link_file[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(outside_dir, sizeof(outside_dir), "%s/outside", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(outside_dir, 0755) == 0);
    assert(mkdir(db_dir, 0700) == 0);
    snprintf(outside_file, sizeof(outside_file), "%s/secret_out.txt",
             outside_dir);
    write_file_mode(outside_file, "escapetoken", 0644);
    snprintf(link_dir, sizeof(link_dir), "%s/linked_dir", vol_dir);
    snprintf(link_file, sizeof(link_file), "%s/linked_file.txt", vol_dir);
    assert(symlink(outside_dir, link_dir) == 0);
    assert(symlink(outside_file, link_file) == 0);
    assert(sl_xapian_reconcile(db_dir, vol_dir, "vol-uuid-sym",
                               errbuf, sizeof(errbuf)) == 0);
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemTextContent==\"escapetoken\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - fd-relative walk never follows symlinks\n");
}

/*!
 * @brief Phase 1: identity collisions are refused before every write and
 *        stale index cleanup refuses to delete another volume's index
 */
static void test_identity_collision_and_stale_cleanup(void)
{
    char *root = make_test_root();
    char vol_a[PATH_MAX];
    char vol_b[PATH_MAX];
    char idx_root[PATH_MAX];
    char db_dir[PATH_MAX];
    char f_a[PATH_MAX];
    char f_b[PATH_MAX];
    char errbuf[512] = {0};
    struct stat st;
    snprintf(vol_a, sizeof(vol_a), "%s/vol_a", root);
    snprintf(vol_b, sizeof(vol_b), "%s/vol_b", root);
    snprintf(idx_root, sizeof(idx_root), "%s/idx", root);
    snprintf(db_dir, sizeof(db_dir), "%s/shared-id", idx_root);
    assert(mkdir(vol_a, 0755) == 0);
    assert(mkdir(vol_b, 0755) == 0);
    assert(mkdir(idx_root, 0700) == 0);
    assert(mkdir(db_dir, 0700) == 0);
    snprintf(f_a, sizeof(f_a), "%s/alpha.txt", vol_a);
    snprintf(f_b, sizeof(f_b), "%s/beta.txt", vol_b);
    write_file_mode(f_a, "alpha text", 0644);
    write_file_mode(f_b, "beta text", 0644);
    assert(sl_xapian_reconcile(db_dir, vol_a, "uuid-a",
                               errbuf, sizeof(errbuf)) == 0);
    /* Volume B trying to write to the same db_dir must be refused */
    assert(sl_xapian_upsert_path(db_dir, vol_b, "uuid-b", f_b,
                                 errbuf, sizeof(errbuf)) != 0);
    assert(strstr(errbuf, "identity mismatch") != NULL);
    assert(sl_xapian_delete_path(db_dir, vol_b, "uuid-b", f_a,
                                 errbuf, sizeof(errbuf)) != 0);
    assert(sl_xapian_reconcile(db_dir, vol_b, "uuid-b",
                               errbuf, sizeof(errbuf)) != 0);
    /* Stale cleanup for volume B must NOT delete volume A's database */
    assert(sl_xapian_cleanup_stale_index_at(idx_root, "shared-id",
                                            vol_b, "uuid-b") == 1);
    assert(stat(db_dir, &st) == 0);
    /* Stale cleanup for volume A removes it cleanly */
    assert(sl_xapian_cleanup_stale_index_at(idx_root, "shared-id",
                                            vol_a, "uuid-a") == 0);
    assert(stat(db_dir, &st) != 0 && errno == ENOENT);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - identity collisions refused and stale index cleanup verified\n");
}

/*!
 * @brief Phase 1: unix_path_readable checks readability for files and dirs
 */
static void test_unix_path_readable(void)
{
    char *root = make_test_root();
    char readable_file[PATH_MAX];
    char unreadable_file[PATH_MAX];
    char readable_dir[PATH_MAX];
    char unreadable_dir[PATH_MAX];
    struct stat sb;
    snprintf(readable_file, sizeof(readable_file), "%s/r.txt", root);
    snprintf(unreadable_file, sizeof(unreadable_file), "%s/no.txt", root);
    snprintf(readable_dir, sizeof(readable_dir), "%s/rdir", root);
    snprintf(unreadable_dir, sizeof(unreadable_dir), "%s/nodir", root);
    write_file_mode(readable_file, "ok", 0644);
    write_file_mode(unreadable_file, "no", 0000);
    assert(mkdir(readable_dir, 0755) == 0);
    assert(mkdir(unreadable_dir, 0000) == 0);
    assert(stat(readable_file, &sb) == 0);
    assert(unix_path_readable(readable_file, &sb));
    assert(stat(unreadable_file, &sb) == 0);

    if (geteuid() != 0) {
        assert(!unix_path_readable(unreadable_file, &sb));
    }

    assert(stat(readable_dir, &sb) == 0);
    assert(unix_path_readable(readable_dir, &sb));
    assert(stat(unreadable_dir, &sb) == 0);

    if (geteuid() != 0) {
        assert(!unix_path_readable(unreadable_dir, &sb));
    }

    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - unix_path_readable enforces effective-ID read checks\n");
}

int main(void)
{
    test_baseline_reconcile_and_query();
    test_repro_concurrent_reconcile_contention();
    test_repro_event_during_busy_writer();
    test_unreadable_matches_do_not_consume_limit();
    test_paged_unlimited_query();
    test_ancestor_dir_mode_gates_body_text();
    test_extended_acl_gates_body_text();
    test_symlink_not_followed_during_walk();
    test_identity_collision_and_stale_cleanup();
    test_unix_path_readable();
    return 0;
}
