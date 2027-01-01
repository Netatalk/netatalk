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
 * @brief Component, privacy, concurrency, and crash-recovery tests for the
 *        Xapian Spotlight backend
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
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__APPLE__)
#include <membership.h>
#include <sys/acl.h>
#endif
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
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
#include "etc/spotlight/xapian/sl_xapian_lock.h"
#include "etc/spotlight/xapian/sl_xapian_queue.h"
#include "xapian_peer_helper.h"

/*
 * Stubs for afpd symbols referenced by sl_xapian.c so this test binary can
 * exercise the C++ wrapper, lock, queue, and engine in isolation.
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
    snprintf(tmpl, sizeof(tmpl), "%s/netatalk-xapian-test-XXXXXX", tmpdir());
    const char *dir = mkdtemp(tmpl);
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

static int cmp_str_ptr(const void *a, const void *b)
{
    const char *const *sa = a;
    const char *const *sb = b;
    return strcmp(*sa, *sb);
}

static size_t count_dir_entries_with_prefix(const char *dirpath,
                                            const char *prefix)
{
    DIR *dir = opendir(dirpath);
    const struct dirent *de;
    size_t n = 0;
    size_t plen = strlen(prefix);

    if (dir == NULL) {
        return 0;
    }

    while ((de = readdir(dir)) != NULL) {
        if (strncmp(de->d_name, prefix, plen) == 0) {
            n++;
        }
    }

    closedir(dir);
    return n;
}

/* Helper: run one full reconcile directly through the writer-scoped API. */
static sl_xapian_status_t run_direct_reconcile(const char *db_dir,
                                               const char *vol_dir,
                                               const char *uuid,
                                               bool *partial_out,
                                               char *errbuf,
                                               size_t errlen)
{
    sl_xapian_writer_t *w = NULL;
    sl_xapian_status_t st;
    st = sl_xapian_writer_open(db_dir, vol_dir, uuid, true, &w,
                               errbuf, errlen);

    if (st != SL_XAPIAN_OK) {
        return st;
    }

    st = sl_xapian_writer_reconcile(w, partial_out, errbuf, errlen);

    if (st == SL_XAPIAN_OK || st == SL_XAPIAN_PARTIAL) {
        sl_xapian_status_t cst = sl_xapian_writer_commit(w, errbuf, errlen);

        if (cst != SL_XAPIAN_OK) {
            st = cst;
        }
    }

    sl_xapian_writer_close(w);
    return st;
}

/* =========================================================================
 * Phase 1 tests: privacy, ACLs, ancestor gating, paging, identity, cleanup
 * ========================================================================= */

static void test_baseline_reconcile_and_query(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char f_pub[PATH_MAX];
    char f_priv[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);
    snprintf(f_pub, sizeof(f_pub), "%s/public_doc.txt", vol_dir);
    snprintf(f_priv, sizeof(f_priv), "%s/private_doc.txt", vol_dir);
    write_file_mode(f_pub, "publicneedle alpha", 0644);
    write_file_mode(f_priv, "secretneedle omega", 0600);
    assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-1", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"publicneedle\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    assert(paths_contain_suffix(paths, count, "/public_doc.txt"));
    sl_xapian_free_paths(paths, count);
    paths = NULL;
    count = 0;
    assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-1", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"secretneedle\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - baseline reconcile and query\n");
}

static void test_unreadable_matches_do_not_consume_limit(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char path[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);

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

    assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-lim", false,
                                  vol_dir, "kMDItemFSName==\"limitneedle*\"cd",
                                  0, 2, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 2);
    assert(more == 0);

    for (size_t i = 0; i < count; i++) {
        assert(strstr(paths[i], "limitneedle_readable_") != NULL);
    }

    sl_xapian_free_paths(paths, count);
    paths = NULL;
    count = 0;
    more = 0;
    assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-lim", false,
                                  vol_dir, "kMDItemFSName==\"limitneedle*\"cd",
                                  0, 1, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    assert(more == 1);
    assert(strstr(paths[0], "limitneedle_readable_") != NULL);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - unreadable matches do not consume result limit\n");
}

static void test_paged_unlimited_query(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char path[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);

    for (int i = 0; i < 310; i++) {
        snprintf(path, sizeof(path), "%s/pagedfile-%03d.txt", vol_dir, i);
        write_file_mode(path, "pagedtext", 0644);
    }

    assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-paged", false,
                                  vol_dir, "kMDItemTextContent==\"pagedtext\"cd",
                                  0, 0, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 310);
    assert(more == 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - unlimited query pages across 310 documents\n");
}

static void test_ancestor_dir_mode_gates_body_text(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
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
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    snprintf(priv_dir, sizeof(priv_dir), "%s/privdir", vol_dir);
    snprintf(pub_dir, sizeof(pub_dir), "%s/pubdir", vol_dir);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);
    assert(mkdir(priv_dir, 0700) == 0);
    assert(mkdir(pub_dir, 0711) == 0);
    assert(chmod(pub_dir, 0711) == 0);
    snprintf(f_in_priv, sizeof(f_in_priv), "%s/inside_priv.txt", priv_dir);
    snprintf(f_in_pub, sizeof(f_in_pub), "%s/inside_pub.txt", pub_dir);
    write_file_mode(f_in_priv, "hiddenbyancestortoken", 0644);
    write_file_mode(f_in_pub, "visiblebyancestortoken", 0644);
    assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-anc", false,
                                  vol_dir, "kMDItemFSName==\"inside_priv*\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    paths = NULL;
    count = 0;
    assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-anc", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"hiddenbyancestortoken\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    paths = NULL;
    count = 0;
    assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-anc", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"visiblebyancestortoken\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    snprintf(f_upsert_priv, sizeof(f_upsert_priv), "%s/upsert_priv.txt",
             priv_dir);
    write_file_mode(f_upsert_priv, "upserthiddenancestor", 0644);
    assert(sl_xapian_engine_event(state_dir, vol_dir, "vol-uuid-anc",
                                  SL_INDEX_FILE_CREATE, f_upsert_priv, NULL,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    paths = NULL;
    count = 0;
    assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-anc", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"upserthiddenancestor\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - ancestor directory S_IXOTH gates body text extraction\n");
}

static void test_extended_acl_gates_body_text(void)
{
#if defined(__APPLE__)
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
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
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);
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
        assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-acl", false,
                                      vol_dir, "kMDItemFSName==\"acl_doc*\"cd",
                                      0, 10, NULL, NULL, &paths, &count, &more,
                                      errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
        assert(count == 1);
        sl_xapian_free_paths(paths, count);
        paths = NULL;
        count = 0;
        assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-acl", false,
                                      vol_dir,
                                      "kMDItemTextContent==\"aclprotectedtoken\"cd",
                                      0, 10, NULL, NULL, &paths, &count, &more,
                                      errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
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

static void test_symlink_not_followed_during_walk(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char outside_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char outside_file[PATH_MAX];
    char link_dir[PATH_MAX];
    char link_file[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(outside_dir, sizeof(outside_dir), "%s/outside", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(outside_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);
    snprintf(outside_file, sizeof(outside_file), "%s/secret_out.txt",
             outside_dir);
    write_file_mode(outside_file, "escapetoken", 0644);
    snprintf(link_dir, sizeof(link_dir), "%s/linked_dir", vol_dir);
    snprintf(link_file, sizeof(link_file), "%s/linked_file.txt", vol_dir);
    assert(symlink(outside_dir, link_dir) == 0);
    assert(symlink(outside_file, link_file) == 0);
    assert(sl_xapian_engine_query(state_dir, vol_dir, "vol-uuid-sym", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"escapetoken\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - fd-relative walk never follows symlinks\n");
}

static void test_identity_collision_and_stale_cleanup(void)
{
    char *root = make_test_root();
    char vol_a[PATH_MAX];
    char vol_a_swap[PATH_MAX];
    char vol_b[PATH_MAX];
    char idx_root[PATH_MAX];
    char state_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char lock_file[PATH_MAX];
    char f_a[PATH_MAX];
    char f_b[PATH_MAX];
    char errbuf[512] = {0};
    struct xapian_peer peer = { .pid = -1 };
    struct stat st;
    snprintf(vol_a, sizeof(vol_a), "%s/vol_a", root);
    snprintf(vol_a_swap, sizeof(vol_a_swap), "%s/vol_a_orig", root);
    snprintf(vol_b, sizeof(vol_b), "%s/vol_b", root);
    snprintf(idx_root, sizeof(idx_root), "%s/idx", root);
    snprintf(state_dir, sizeof(state_dir), "%s/shared-id", idx_root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", state_dir);
    snprintf(lock_file, sizeof(lock_file), "%s/maint.lock", state_dir);
    assert(mkdir(vol_a, 0755) == 0);
    assert(mkdir(vol_b, 0755) == 0);
    assert(mkdir(idx_root, 0700) == 0);
    assert(mkdir(state_dir, 0700) == 0);
    snprintf(f_a, sizeof(f_a), "%s/alpha.txt", vol_a);
    snprintf(f_b, sizeof(f_b), "%s/beta.txt", vol_b);
    write_file_mode(f_a, "alpha text", 0644);
    write_file_mode(f_b, "beta text", 0644);
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_a, "uuid-a", false,
                                         0, 60, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    /* Volume B trying to write or query the same state_dir must be refused */
    assert(sl_xapian_engine_event(state_dir, vol_b, "uuid-b",
                                  SL_INDEX_FILE_CREATE, f_b, NULL,
                                  errbuf, sizeof(errbuf))
           == SL_XAPIAN_IDENTITY_MISMATCH);
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_b, "uuid-b", false,
                                         0, 60, 1000, errbuf, sizeof(errbuf))
           == SL_XAPIAN_IDENTITY_MISMATCH);
    /* Stale cleanup for volume B must NOT delete volume A's state */
    assert(sl_xapian_cleanup_stale_index_at(idx_root, "shared-id",
                                            vol_b, "uuid-b") == 1);
    assert(stat(db_dir, &st) == 0);
    /* Stale cleanup defers while another session holds maint.lock */
    assert(xapian_peer_hold_maint_lock(&peer, state_dir) == 0);
    assert(sl_xapian_cleanup_stale_index_at(idx_root, "shared-id",
                                            vol_a, "uuid-a") == 1);
    assert(stat(db_dir, &st) == 0);
    xapian_peer_release(&peer);
    /* Stale cleanup refuses when a replacement root (different dev/ino) is
     * mounted at the same path with the same UUID */
    assert(rename(vol_a, vol_a_swap) == 0);
    assert(mkdir(vol_a, 0755) == 0);
    assert(sl_xapian_cleanup_stale_index_at(idx_root, "shared-id",
                                            vol_a, "uuid-a") == 1);
    assert(stat(db_dir, &st) == 0);
    assert(rmdir(vol_a) == 0);
    assert(rename(vol_a_swap, vol_a) == 0);
    /* Stale cleanup for original volume A removes db/ and preserves maint.lock */
    assert(sl_xapian_cleanup_stale_index_at(idx_root, "shared-id",
                                            vol_a, "uuid-a") == 0);
    assert(stat(db_dir, &st) != 0 && errno == ENOENT);
    assert(stat(lock_file, &st) == 0);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - identity collisions refused and stale index cleanup verified\n");
}

static void test_unix_path_readable(void)
{
    char *root = make_test_root();
    char readable_file[PATH_MAX];
    char unreadable_file[PATH_MAX];
    char readable_dir[PATH_MAX];
    char unreadable_dir[PATH_MAX];
    char readable_dir_link[PATH_MAX];
    char unreadable_dir_link[PATH_MAX];
    struct stat sb;
    snprintf(readable_file, sizeof(readable_file), "%s/r.txt", root);
    snprintf(unreadable_file, sizeof(unreadable_file), "%s/no.txt", root);
    snprintf(readable_dir, sizeof(readable_dir), "%s/rdir", root);
    snprintf(unreadable_dir, sizeof(unreadable_dir), "%s/nodir", root);
    snprintf(readable_dir_link, sizeof(readable_dir_link), "%s/rdir_link",
             root);
    snprintf(unreadable_dir_link, sizeof(unreadable_dir_link), "%s/nodir_link",
             root);
    write_file_mode(readable_file, "ok", 0644);
    write_file_mode(unreadable_file, "no", 0000);
    assert(mkdir(readable_dir, 0755) == 0);
    assert(mkdir(unreadable_dir, 0000) == 0);
    assert(symlink(readable_dir, readable_dir_link) == 0);
    assert(symlink(unreadable_dir, unreadable_dir_link) == 0);
    assert(stat(readable_file, &sb) == 0);
    assert(unix_path_readable(readable_file, &sb));
    assert(stat(unreadable_file, &sb) == 0);

    if (geteuid() != 0) {
        assert(!unix_path_readable(unreadable_file, &sb));
    }

    assert(stat(readable_dir, &sb) == 0);
    assert(unix_path_readable(readable_dir, &sb));
    assert(stat(readable_dir_link, &sb) == 0);
    assert(unix_path_readable(readable_dir_link, &sb));
    assert(stat(unreadable_dir, &sb) == 0);

    if (geteuid() != 0) {
        assert(!unix_path_readable(unreadable_dir, &sb));
        assert(stat(unreadable_dir_link, &sb) == 0);
        assert(!unix_path_readable(unreadable_dir_link, &sb));
    }

    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - unix_path_readable enforces effective-ID read checks\n");
}

/* =========================================================================
 * Phase 2 tests: per-volume lock, close/fork semantics, writer-scoped API
 * ========================================================================= */

static void test_lock_semantics_per_volume_close_and_fork(void)
{
    char *root = make_test_root();
    char state_a[PATH_MAX];
    char state_b[PATH_MAX];
    char lock_file_a[PATH_MAX];
    char errbuf[256] = {0};
    sl_xapian_lock_t lock_a = SL_XAPIAN_LOCK_INIT;
    sl_xapian_lock_t lock_b = SL_XAPIAN_LOCK_INIT;
    struct xapian_peer peer = { .pid = -1 };
    int fd_flags;
    int unrelated_fd;
    pid_t child;
    int status = 0;
    snprintf(state_a, sizeof(state_a), "%s/state_a", root);
    snprintf(state_b, sizeof(state_b), "%s/state_b", root);
    snprintf(lock_file_a, sizeof(lock_file_a), "%s/maint.lock", state_a);
    assert(mkdir(state_a, 0700) == 0);
    assert(mkdir(state_b, 0700) == 0);
    /* Peer holds lock on A; parent is busy on A but can lock B concurrently */
    assert(xapian_peer_hold_maint_lock(&peer, state_a) == 0);
    assert(sl_xapian_lock_try(state_a, &lock_a, errbuf, sizeof(errbuf))
           == SL_XAPIAN_BUSY);
    assert(sl_xapian_lock_try(state_b, &lock_b, errbuf, sizeof(errbuf))
           == SL_XAPIAN_OK);
    sl_xapian_lock_release(&lock_b);
    xapian_peer_release(&peer);
    /* Parent acquires lock on A; verify O_CLOEXEC */
    assert(sl_xapian_lock_try(state_a, &lock_a, errbuf, sizeof(errbuf))
           == SL_XAPIAN_OK);
    fd_flags = fcntl(lock_a.fd, F_GETFD);
    assert(fd_flags >= 0 && (fd_flags & FD_CLOEXEC) != 0);
    assert(xapian_peer_try_maint_lock(state_a) == 0);
    /* Opening & closing an unrelated fd on maint.lock must NOT drop the lock */
    unrelated_fd = open(lock_file_a, O_RDONLY | O_CLOEXEC);
    assert(unrelated_fd >= 0);
    close(unrelated_fd);
    assert(xapian_peer_try_maint_lock(state_a) == 0);
    /* Forking a child must close the inherited lock fd in the child while
     * keeping the parent's lock held */
    child = fork();
    assert(child >= 0);

    if (child == 0) {
        /* Child must not inherit lock_a.fd open (atfork closed it) */
        if (fcntl(lock_a.fd, F_GETFD) != -1 || errno != EBADF) {
            _exit(2);
        }

        _exit(0);
    }

    assert(waitpid(child, &status, 0) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* Parent still holds lock after child exited */
    assert(xapian_peer_try_maint_lock(state_a) == 0);
    sl_xapian_lock_release(&lock_a);
    assert(xapian_peer_try_maint_lock(state_a) == 1);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - lock semantics (%s): per-volume, CLOEXEC, close & fork safe\n",
           sl_xapian_lock_mechanism());
}

static void test_compound_moves_and_lstat_error_classification(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char old_f[PATH_MAX];
    char new_f[PATH_MAX];
    char old_d[PATH_MAX];
    char new_d[PATH_MAX];
    char old_sub[PATH_MAX];
    char new_sub[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    sl_xapian_fault_hooks_t hooks;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);
    snprintf(old_f, sizeof(old_f), "%s/mv_before.txt", vol_dir);
    snprintf(new_f, sizeof(new_f), "%s/mv_after.txt", vol_dir);
    snprintf(old_d, sizeof(old_d), "%s/dir_before", vol_dir);
    snprintf(new_d, sizeof(new_d), "%s/dir_after", vol_dir);
    assert(mkdir(old_d, 0755) == 0);
    snprintf(old_sub, sizeof(old_sub), "%s/nested.txt", old_d);
    snprintf(new_sub, sizeof(new_sub), "%s/nested.txt", new_d);
    write_file_mode(old_f, "movetoken", 0644);
    write_file_mode(old_sub, "dirmovetoken", 0644);
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-mv", false,
                                         0, 60, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    /* Atomic file move in one transaction */
    assert(rename(old_f, new_f) == 0);
    assert(sl_xapian_engine_event(state_dir, vol_dir, "uuid-mv",
                                  SL_INDEX_FILE_MOVE, new_f, old_f,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(sl_xapian_engine_query(state_dir, vol_dir, "uuid-mv", false,
                                  vol_dir, "kMDItemFSName==\"mv_after*\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    /* Atomic directory move in one transaction */
    assert(rename(old_d, new_d) == 0);
    assert(sl_xapian_engine_event(state_dir, vol_dir, "uuid-mv",
                                  SL_INDEX_DIR_MOVE, new_d, old_d,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    paths = NULL;
    count = 0;
    assert(sl_xapian_engine_query(state_dir, vol_dir, "uuid-mv", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"dirmovetoken\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    assert(strcmp(paths[0], new_sub) == 0);
    sl_xapian_free_paths(paths, count);
    /* EIO on upsert must KEEP existing document and publish recovery request */
    memset(&hooks, 0, sizeof(hooks));
    hooks.walk_fail_suffix = "/mv_after.txt";
    hooks.walk_fail_errno = EIO;
    sl_xapian_set_fault_hooks(&hooks);
    assert(sl_xapian_engine_event(state_dir, vol_dir, "uuid-mv",
                                  SL_INDEX_FILE_MODIFY, new_f, NULL,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_PARTIAL);
    sl_xapian_set_fault_hooks(NULL);
    assert(sl_xapian_queue_has_work(state_dir));
    /* Existing document for mv_after.txt is preserved (not deleted) */
    paths = NULL;
    count = 0;
    assert(sl_xapian_query(
    (char[PATH_MAX]) {
        0
    }, vol_dir, "kMDItemFSName==\"mv_after*\"cd",
    0, 10, NULL, NULL, &paths, &count, &more, errbuf,
    sizeof(errbuf)) != SL_XAPIAN_OK);
    char db_dir[PATH_MAX];
    snprintf(db_dir, sizeof(db_dir), "%s/db", state_dir);
    assert(sl_xapian_query(db_dir, vol_dir, "kMDItemFSName==\"mv_after*\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    /* ENOENT on upsert deletes the document */
    assert(unlink(new_f) == 0);
    assert(sl_xapian_engine_event(state_dir, vol_dir, "uuid-mv",
                                  SL_INDEX_FILE_MODIFY, new_f, NULL,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    /* Incremental success must NEVER acknowledge the pending full rescan */
    assert(sl_xapian_queue_has_work(state_dir));
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - atomic moves, EIO/ENOENT classification, and incremental ack rule\n");
}

/* =========================================================================
 * Phase 3 tests: persistent recovery requests, producer exit, scan survival,
 *                external lock, ENOSPC
 * ========================================================================= */

struct scan_publish_ctx {
    const char *state_dir;
    bool published;
};

static void hook_publish_during_scan(void *vctx)
{
    struct scan_publish_ctx *ctx = vctx;
    pid_t p = fork();
    assert(p >= 0);

    if (p == 0) {
        char errbuf[256] = {0};

        if (sl_xapian_queue_publish(ctx->state_dir, errbuf,
                                    sizeof(errbuf)) != 0) {
            _exit(2);
        }

        _exit(0);
    }

    int status = 0;
    assert(waitpid(p, &status, 0) == p);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    ctx->published = true;
}

static void test_recovery_queue_busy_producer_exit_and_scan_survival(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char pending_dir[PATH_MAX];
    char claimed_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char f_init[PATH_MAX];
    char f_busy[PATH_MAX];
    char f_ext[PATH_MAX];
    char errbuf[512] = {0};
    struct xapian_peer peer = { .pid = -1 };
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    pid_t prod;
    int status = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    snprintf(pending_dir, sizeof(pending_dir), "%s/pending", state_dir);
    snprintf(claimed_dir, sizeof(claimed_dir), "%s/claimed", state_dir);
    snprintf(db_dir, sizeof(db_dir), "%s/db", state_dir);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);
    snprintf(f_init, sizeof(f_init), "%s/init.txt", vol_dir);
    write_file_mode(f_init, "initial", 0644);
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-q", false,
                                         0, 60, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    /* 1. Hold maint.lock; a forked producer encounters BUSY, publishes a
     * durable request (containing no filenames/text), and exits. */
    assert(xapian_peer_hold_maint_lock(&peer, state_dir) == 0);
    snprintf(f_busy, sizeof(f_busy), "%s/secret_busy_name.txt", vol_dir);
    write_file_mode(f_busy, "busycontenttoken", 0644);
    prod = fork();
    assert(prod >= 0);

    if (prod == 0) {
        char perr[256] = {0};
        sl_xapian_status_t st = sl_xapian_engine_event(
                                    state_dir, vol_dir, "uuid-q",
                                    SL_INDEX_FILE_CREATE, f_busy, NULL,
                                    perr, sizeof(perr));
        _exit(st == SL_XAPIAN_BUSY ? 0 : 2);
    }

    assert(waitpid(prod, &status, 0) == prod);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* Verify request file has no filenames and no file text */
    assert(count_dir_entries_with_prefix(pending_dir, "req-") == 1);
    {
        DIR *d = opendir(pending_dir);
        const struct dirent *de;
        assert(d != NULL);

        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "req-", 4) == 0) {
                char rpath[PATH_MAX];
                char rbuf[256] = {0};
                int fd;
                snprintf(rpath, sizeof(rpath), "%s/%s", pending_dir,
                         de->d_name);
                fd = open(rpath, O_RDONLY);
                assert(fd >= 0);
                ssize_t n = read(fd, rbuf, sizeof(rbuf) - 1);
                close(fd);
                assert(n > 0);
                assert(strstr(rbuf, "secret_busy_name") == NULL);
                assert(strstr(rbuf, "busycontenttoken") == NULL);
            }
        }

        closedir(d);
    }
    /* Query WHILE lock is held still answers from usable baseline! */
    assert(sl_xapian_engine_query(state_dir, vol_dir, "uuid-q", false,
                                  vol_dir, "kMDItemFSName==\"init*\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    xapian_peer_release(&peer);
    /* 2. Publish a NEW request DURING the recovery scan via before_commit
     * hook; verify the new request survives the scan's acknowledgement! */
    struct scan_publish_ctx spctx = { .state_dir = state_dir, .published = false };
    sl_xapian_fault_hooks_t hooks;
    memset(&hooks, 0, sizeof(hooks));
    hooks.before_commit = hook_publish_during_scan;
    hooks.hook_ctx = &spctx;
    sl_xapian_set_fault_hooks(&hooks);
    paths = NULL;
    count = 0;
    assert(sl_xapian_engine_query(state_dir, vol_dir, "uuid-q", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"busycontenttoken\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    sl_xapian_set_fault_hooks(NULL);
    assert(spctx.published);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    /* Claimed batch was acknowledged, but request published during scan lives */
    assert(count_dir_entries_with_prefix(claimed_dir, "batch-") == 0);
    assert(count_dir_entries_with_prefix(pending_dir, "req-") == 1);
    /* Next query drains that surviving pending request cleanly */
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-q", false,
                                         0, 60, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(!sl_xapian_queue_has_work(state_dir));
    /* 3. External Xapian lock (peer holds WritableDatabase without maint.lock)
     * returns BUSY and publishes recovery request; if publication fails it
     * returns ERROR rather than pretending recovery was queued */
    assert(xapian_peer_hold_writer(&peer, db_dir) == 0);
    snprintf(f_ext, sizeof(f_ext), "%s/ext_lock_file.txt", vol_dir);
    write_file_mode(f_ext, "externaltooltoken", 0644);
    memset(&hooks, 0, sizeof(hooks));
    hooks.publish_fail_errno = ENOSPC;
    sl_xapian_set_fault_hooks(&hooks);
    assert(sl_xapian_engine_event(state_dir, vol_dir, "uuid-q",
                                  SL_INDEX_FILE_CREATE, f_ext, NULL,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_ERROR);
    sl_xapian_set_fault_hooks(NULL);
    assert(sl_xapian_engine_event(state_dir, vol_dir, "uuid-q",
                                  SL_INDEX_FILE_CREATE, f_ext, NULL,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_BUSY);
    assert(sl_xapian_queue_has_work(state_dir));
    xapian_peer_release(&peer);
    paths = NULL;
    count = 0;
    assert(sl_xapian_engine_query(state_dir, vol_dir, "uuid-q", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"externaltooltoken\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    assert(!sl_xapian_queue_has_work(state_dir));
    /* 4. ENOSPC after temp-file write in atomic_write_file reports error and
     * removes the temporary file */
    memset(&hooks, 0, sizeof(hooks));
    hooks.publish_fail_errno = ENOSPC;
    sl_xapian_set_fault_hooks(&hooks);
    assert(sl_xapian_queue_publish(state_dir, errbuf, sizeof(errbuf)) != 0);
    sl_xapian_set_fault_hooks(NULL);
    assert(count_dir_entries_with_prefix(pending_dir, ".tmp-") == 0);
    assert(count_dir_entries_with_prefix(pending_dir, "req-") == 0);
    /* 5. Claim propagates directory fsync EIO instead of succeeding silently */
    assert(sl_xapian_queue_publish(state_dir, errbuf, sizeof(errbuf)) == 0);
    sl_xapian_claim_t failed_claim;
    memset(&hooks, 0, sizeof(hooks));
    hooks.fsync_fail_errno = EIO;
    sl_xapian_set_fault_hooks(&hooks);
    assert(sl_xapian_queue_claim(state_dir, &failed_claim, errbuf,
                                 sizeof(errbuf)) != 0);
    sl_xapian_set_fault_hooks(NULL);
    sl_xapian_claim_free(&failed_claim);
    assert(sl_xapian_queue_has_work(state_dir));
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-q", false,
                                         0, 60, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(!sl_xapian_queue_has_work(state_dir));

    /* 6. Transient inspection error during event preserves recovery work and
     * returns SL_XAPIAN_ERROR instead of treating it as a missing baseline */
    if (geteuid() != 0) {
        char iam_path[PATH_MAX] = {0};
        DIR *db_d = opendir(db_dir);
        assert(db_d != NULL);
        const struct dirent *de;

        while ((de = readdir(db_d)) != NULL) {
            if (strncmp(de->d_name, "iam", 3) == 0) {
                snprintf(iam_path, sizeof(iam_path), "%s/%s", db_dir,
                         de->d_name);
                break;
            }
        }

        closedir(db_d);
        assert(iam_path[0] != '\0');
        assert(chmod(iam_path, 0000) == 0);
        assert(sl_xapian_engine_event(state_dir, vol_dir, "uuid-q",
                                      SL_INDEX_FILE_MODIFY, f_ext, NULL,
                                      errbuf, sizeof(errbuf))
               == SL_XAPIAN_ERROR);
        assert(chmod(iam_path, 0600) == 0);
        assert(sl_xapian_queue_has_work(state_dir));
        assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-q",
                                             false, 0, 60, 1000, errbuf,
                                             sizeof(errbuf)) == SL_XAPIAN_OK);
        assert(!sl_xapian_queue_has_work(state_dir));
    }

    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - recovery queue: busy/exit, scan survival, external lock, ENOSPC, fsync, inspect error\n");
}

/* =========================================================================
 * Phase 4 tests: partial coverage + backoff, replaced root, EACCES open error,
 *                multi-protocol scan age
 * ========================================================================= */

static void test_readiness_partial_coverage_root_change_and_multiprotocol(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char vol_swap[PATH_MAX];
    char state_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char sub_dir[PATH_MAX];
    char f_keep[PATH_MAX];
    char f_ext[PATH_MAX];
    char errbuf[512] = {0};
    sl_xapian_index_info_t info;
    sl_xapian_fault_hooks_t hooks;
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(vol_swap, sizeof(vol_swap), "%s/vol_orig", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", state_dir);
    snprintf(sub_dir, sizeof(sub_dir), "%s/sub", vol_dir);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);
    assert(mkdir(sub_dir, 0755) == 0);
    snprintf(f_keep, sizeof(f_keep), "%s/preserved.txt", sub_dir);
    write_file_mode(f_keep, "preservedtoken", 0644);
    /* Build clean baseline first */
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-p4", false,
                                         0, 60, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(sl_xapian_inspect_index(db_dir, vol_dir, "uuid-p4", &info,
                                   errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(info.has_baseline && info.coverage == SL_XAPIAN_COVERAGE_COMPLETE);
    /* Inject EIO on sub_dir during recovery scan -> partial coverage, doc
     * preserved, recovery stays pending, retry backoff recorded */
    assert(sl_xapian_queue_publish(state_dir, errbuf, sizeof(errbuf)) == 0);
    memset(&hooks, 0, sizeof(hooks));
    hooks.walk_fail_suffix = "/sub";
    hooks.walk_fail_errno = EIO;
    sl_xapian_set_fault_hooks(&hooks);
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-p4", false,
                                         0, 60, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    sl_xapian_set_fault_hooks(NULL);
    assert(sl_xapian_inspect_index(db_dir, vol_dir, "uuid-p4", &info,
                                   errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(info.has_baseline && info.coverage == SL_XAPIAN_COVERAGE_PARTIAL);
    assert(sl_xapian_queue_has_work(state_dir));
    time_t fail_ts = sl_xapian_state_last_failure(state_dir);
    assert(fail_ts > 0);
    /* Preserved document is still queryable during retry backoff without
     * prematurely retrying the scan */
    assert(sl_xapian_engine_query(state_dir, vol_dir, "uuid-p4", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"preservedtoken\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    assert(sl_xapian_inspect_index(db_dir, vol_dir, "uuid-p4", &info,
                                   errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(info.coverage == SL_XAPIAN_COVERAGE_PARTIAL);
    assert(sl_xapian_queue_has_work(state_dir));
    assert(sl_xapian_state_last_failure(state_dir) == fail_ts);
    /* After retry backoff elapses (retry_interval_sec = 0), scan upgrades to
     * complete coverage and clears failure + pending work */
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-p4", false,
                                         0, 0, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(sl_xapian_inspect_index(db_dir, vol_dir, "uuid-p4", &info,
                                   errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(info.coverage == SL_XAPIAN_COVERAGE_COMPLETE);
    assert(!sl_xapian_queue_has_work(state_dir));
    assert(sl_xapian_state_last_failure(state_dir) == 0);
    /* Multi-protocol periodic scan picks up out-of-band external file */
    snprintf(f_ext, sizeof(f_ext), "%s/samba_created.txt", vol_dir);
    write_file_mode(f_ext, "multiprototoken", 0644);
    sleep(1);
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-p4", true,
                                         1, 60, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    paths = NULL;
    count = 0;
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemTextContent==\"multiprototoken\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    /* Replaced volume root (different st_ino) fails scan, never wipes index */
    assert(rename(vol_dir, vol_swap) == 0);
    assert(mkdir(vol_dir, 0755) == 0);
    bool partial = false;
    assert(run_direct_reconcile(db_dir, vol_dir, "uuid-p4", &partial,
                                errbuf, sizeof(errbuf)) == SL_XAPIAN_ERROR);
    assert(strstr(errbuf, "dev/ino changed") != NULL);
    /* Restore original vol_dir and verify existing index was not wiped */
    assert(rmdir(vol_dir) == 0);
    assert(rename(vol_swap, vol_dir) == 0);
    paths = NULL;
    count = 0;
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemTextContent==\"preservedtoken\"cd",
                           0, 10, NULL, NULL, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);

    /* Open error classification: unreadable Xapian DB file is SL_XAPIAN_ERROR,
     * NOT SL_XAPIAN_NOT_READY */
    if (geteuid() != 0) {
        DIR *d = opendir(db_dir);
        const struct dirent *de;
        char iam_path[PATH_MAX] = {0};
        assert(d != NULL);

        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "iam", 3) == 0) {
                snprintf(iam_path, sizeof(iam_path), "%s/%s", db_dir,
                         de->d_name);
                break;
            }
        }

        closedir(d);

        if (iam_path[0] != '\0') {
            assert(chmod(iam_path, 0000) == 0);
            assert(sl_xapian_inspect_index(db_dir, vol_dir, "uuid-p4", &info,
                                           errbuf, sizeof(errbuf))
                   == SL_XAPIAN_ERROR);
            assert(chmod(iam_path, 0600) == 0);
        }
    }

    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - partial coverage, backoff, root-change guard, EACCES, multi-protocol\n");
}

/* =========================================================================
 * Phase 5 & Phase 6 tests: initial build race, owner crashes (SIGKILL),
 *                          DatabaseModifiedError retry, convergence & soak
 * ========================================================================= */

static void test_initial_build_race_two_processes(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char path[PATH_MAX];
    char errbuf[512] = {0};
    int start_pipe[2];
    pid_t p1;
    pid_t p2;
    int s1 = 0;
    int s2 = 0;
    sl_xapian_index_info_t info;
    struct xapian_peer peer = { .pid = -1 };
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", state_dir);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);

    for (int i = 0; i < 40; i++) {
        snprintf(path, sizeof(path), "%s/racefile-%02d.txt", vol_dir, i);
        write_file_mode(path, "racetoken", 0644);
    }

    /* First verify: if another process holds the lock with NO baseline past
     * init_wait_ms, the caller receives SL_XAPIAN_BUSY (never empty result) */
    assert(xapian_peer_hold_maint_lock(&peer, state_dir) == 0);
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-race",
                                         false, 0, 60, 100, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_BUSY);
    xapian_peer_release(&peer);
    /* Now race two real processes on initial build */
    assert(pipe(start_pipe) == 0);
    p1 = fork();
    assert(p1 >= 0);

    if (p1 == 0) {
        char go;
        char cerr[256] = {0};
        char **paths = NULL;
        size_t count = 0;
        int more = 0;
        close(start_pipe[1]);
        (void)read(start_pipe[0], &go, 1);
        close(start_pipe[0]);
        sl_xapian_status_t st = sl_xapian_engine_query(
                                    state_dir, vol_dir, "uuid-race", false,
                                    vol_dir, "kMDItemTextContent==\"racetoken\"cd",
                                    0, 100, NULL, NULL, &paths, &count, &more,
                                    cerr, sizeof(cerr));
        sl_xapian_free_paths(paths, count);
        _exit((st == SL_XAPIAN_OK && count == 40) ? 0 : 2);
    }

    p2 = fork();
    assert(p2 >= 0);

    if (p2 == 0) {
        char go;
        char cerr[256] = {0};
        char **paths = NULL;
        size_t count = 0;
        int more = 0;
        close(start_pipe[1]);
        (void)read(start_pipe[0], &go, 1);
        close(start_pipe[0]);
        sl_xapian_status_t st = sl_xapian_engine_query(
                                    state_dir, vol_dir, "uuid-race", false,
                                    vol_dir, "kMDItemTextContent==\"racetoken\"cd",
                                    0, 100, NULL, NULL, &paths, &count, &more,
                                    cerr, sizeof(cerr));
        sl_xapian_free_paths(paths, count);
        _exit((st == SL_XAPIAN_OK && count == 40) ? 0 : 2);
    }

    close(start_pipe[0]);
    assert(write(start_pipe[1], "GO", 2) == 2);
    close(start_pipe[1]);
    assert(waitpid(p1, &s1, 0) == p1);
    assert(waitpid(p2, &s2, 0) == p2);
    assert(WIFEXITED(s1) && WEXITSTATUS(s1) == 0);
    assert(WIFEXITED(s2) && WEXITSTATUS(s2) == 0);
    /* Exactly ONE session performed the scan (generation == 1)! */
    assert(sl_xapian_inspect_index(db_dir, vol_dir, "uuid-race", &info,
                                   errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(info.generation == 1);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - initial build race: exactly one scans, both return 40 results\n");
}

static void hook_sigkill_self(void *ctx _U_)
{
    raise(SIGKILL);
}

static void test_owner_crash_before_commit_and_before_ack(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char claimed_dir[PATH_MAX];
    char f1[PATH_MAX];
    char f2[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    pid_t child;
    int status = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    snprintf(claimed_dir, sizeof(claimed_dir), "%s/claimed", state_dir);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);
    snprintf(f1, sizeof(f1), "%s/crash_one.txt", vol_dir);
    write_file_mode(f1, "crashbeforecommittoken", 0644);
    assert(sl_xapian_queue_publish(state_dir, errbuf, sizeof(errbuf)) == 0);
    /* Case A: SIGKILL before commit */
    child = fork();
    assert(child >= 0);

    if (child == 0) {
        sl_xapian_fault_hooks_t hooks;
        char cerr[256] = {0};
        memset(&hooks, 0, sizeof(hooks));
        hooks.before_commit = hook_sigkill_self;
        sl_xapian_set_fault_hooks(&hooks);
        (void)sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-crash",
                                            false, 0, 0, 1000, cerr,
                                            sizeof(cerr));
        _exit(1);
    }

    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(count_dir_entries_with_prefix(claimed_dir, "batch-") == 1);
    assert(xapian_peer_try_maint_lock(state_dir) == 1);
    /* New process takes lock, adopts abandoned batch, reconciles & acks */
    assert(sl_xapian_engine_query(state_dir, vol_dir, "uuid-crash", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"crashbeforecommittoken\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    assert(count_dir_entries_with_prefix(claimed_dir, "batch-") == 0);
    /* Case B: SIGKILL after commit but before acknowledgement */
    snprintf(f2, sizeof(f2), "%s/crash_two.txt", vol_dir);
    write_file_mode(f2, "crashbeforeacktoken", 0644);
    assert(sl_xapian_queue_publish(state_dir, errbuf, sizeof(errbuf)) == 0);
    child = fork();
    assert(child >= 0);

    if (child == 0) {
        sl_xapian_fault_hooks_t hooks;
        char cerr[256] = {0};
        memset(&hooks, 0, sizeof(hooks));
        hooks.after_commit_before_ack = hook_sigkill_self;
        sl_xapian_set_fault_hooks(&hooks);
        (void)sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-crash",
                                            false, 0, 0, 1000, cerr,
                                            sizeof(cerr));
        _exit(1);
    }

    assert(waitpid(child, &status, 0) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(count_dir_entries_with_prefix(claimed_dir, "batch-") == 1);
    /* New process recovers abandoned batch cleanly */
    paths = NULL;
    count = 0;
    assert(sl_xapian_engine_query(state_dir, vol_dir, "uuid-crash", false,
                                  vol_dir,
                                  "kMDItemTextContent==\"crashbeforeacktoken\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    assert(count_dir_entries_with_prefix(claimed_dir, "batch-") == 0);
    assert(!sl_xapian_queue_has_work(state_dir));
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - owner SIGKILL before commit and before ack both recover cleanly\n");
}

static void test_reader_during_repeated_commits(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char path[PATH_MAX];
    char errbuf[512] = {0};
    pid_t writer_pid;
    int status = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);

    for (int i = 0; i < 280; i++) {
        snprintf(path, sizeof(path), "%s/modfile-%03d.txt", vol_dir, i);
        write_file_mode(path, "concurrentreadtoken", 0644);
    }

    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-mod", false,
                                         0, 60, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    int c2p[2];
    int p2c[2];
    assert(pipe(c2p) == 0);
    assert(pipe(p2c) == 0);
    writer_pid = fork();
    assert(writer_pid >= 0);

    if (writer_pid == 0) {
        char werr[256] = {0};
        close(c2p[0]);
        close(p2c[1]);

        for (int i = 0; i < 30; i++) {
            char fpath[PATH_MAX];
            snprintf(fpath, sizeof(fpath), "%s/churn-%02d.txt", vol_dir, i);
            write_file_mode(fpath, "concurrentreadtoken", 0644);
            sl_xapian_status_t wst = sl_xapian_engine_event(
                                         state_dir, vol_dir, "uuid-mod",
                                         SL_INDEX_FILE_CREATE, fpath, NULL,
                                         werr, sizeof(werr));

            if (wst != SL_XAPIAN_OK) {
                close(c2p[1]);
                close(p2c[0]);
                _exit(1);
            }

            if (i < 20) {
                char tok = 'c';

                if (write(c2p[1], &tok, 1) != 1 || read(p2c[0], &tok, 1) != 1) {
                    close(c2p[1]);
                    close(p2c[0]);
                    _exit(2);
                }
            }
        }

        close(c2p[1]);
        close(p2c[0]);
        _exit(0);
    }

    close(c2p[1]);
    close(p2c[0]);

    for (int q = 0; q < 20; q++) {
        char tok = 0;
        char **paths = NULL;
        size_t count = 0;
        int more = 0;
        assert(read(c2p[0], &tok, 1) == 1);
        sl_xapian_status_t st = sl_xapian_engine_query(
                                    state_dir, vol_dir, "uuid-mod", false,
                                    vol_dir,
                                    "kMDItemTextContent==\"concurrentreadtoken\"cd",
                                    0, 0, NULL, NULL, &paths, &count, &more,
                                    errbuf, sizeof(errbuf));
        assert(st == SL_XAPIAN_OK);
        assert(count >= 280 + (size_t)q + 1);
        sl_xapian_free_paths(paths, count);
        tok = 'r';
        assert(write(p2c[1], &tok, 1) == 1);
    }

    close(c2p[0]);
    close(p2c[1]);
    assert(waitpid(writer_pid, &status, 0) == writer_pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    {
        char **final_paths = NULL;
        size_t final_count = 0;
        int final_more = 0;
        assert(sl_xapian_engine_query(
                   state_dir, vol_dir, "uuid-mod", false, vol_dir,
                   "kMDItemTextContent==\"concurrentreadtoken\"cd",
                   0, 0, NULL, NULL, &final_paths, &final_count, &final_more,
                   errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
        assert(final_count == 310);
        assert(final_more == 0);
        sl_xapian_free_paths(final_paths, final_count);
    }
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - reader survives repeated concurrent commits (DatabaseModifiedError retry)\n");
}

static void test_multiprocess_soak_convergence(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char state_dir[PATH_MAX];
    char fresh_state[PATH_MAX];
    char errbuf[512] = {0};
    pid_t workers[4];
    char **soak_paths = NULL;
    size_t soak_count = 0;
    char **fresh_paths = NULL;
    size_t fresh_count = 0;
    int more = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(state_dir, sizeof(state_dir), "%s/state", root);
    snprintf(fresh_state, sizeof(fresh_state), "%s/fresh", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(state_dir, 0700) == 0);
    assert(mkdir(fresh_state, 0700) == 0);
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-soak", false,
                                         0, 0, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);

    for (int w = 0; w < 4; w++) {
        workers[w] = fork();
        assert(workers[w] >= 0);

        if (workers[w] == 0) {
            char werr[256] = {0};
            unsigned int seed = (unsigned int)(getpid() ^ (w * 7919));

            for (int iter = 0; iter < 20; iter++) {
                seed = seed * 1103515245U + 12345U;
                unsigned int slot = (seed >> 16) % 8U;
                seed = seed * 1103515245U + 12345U;
                unsigned int action = (seed >> 16) % 4U;
                char p1[PATH_MAX];
                char p2[PATH_MAX];
                snprintf(p1, sizeof(p1), "%s/soak-w%d-s%u.txt", vol_dir, w,
                         slot);
                snprintf(p2, sizeof(p2), "%s/soak-w%d-m%u.txt", vol_dir, w,
                         slot);

                if (action == 0U) {
                    write_file_mode(p1, "soakneedle", 0644);
                    (void)sl_xapian_engine_event(state_dir, vol_dir,
                                                 "uuid-soak",
                                                 SL_INDEX_FILE_CREATE, p1, NULL,
                                                 werr, sizeof(werr));
                } else if (action == 1U) {
                    write_file_mode(p1, "soakneedle updated", 0644);
                    (void)sl_xapian_engine_event(state_dir, vol_dir,
                                                 "uuid-soak",
                                                 SL_INDEX_FILE_MODIFY, p1, NULL,
                                                 werr, sizeof(werr));
                } else if (action == 2U) {
                    if (rename(p1, p2) == 0) {
                        (void)sl_xapian_engine_event(state_dir, vol_dir,
                                                     "uuid-soak",
                                                     SL_INDEX_FILE_MOVE, p2, p1,
                                                     werr, sizeof(werr));
                    }
                } else {
                    if (unlink(p1) == 0) {
                        (void)sl_xapian_engine_event(state_dir, vol_dir,
                                                     "uuid-soak",
                                                     SL_INDEX_FILE_DELETE, p1,
                                                     NULL, werr, sizeof(werr));
                    }
                }

                /* Periodically kill worker 3 mid-flight to simulate crashes */
                if (w == 3 && iter == 8) {
                    raise(SIGKILL);
                }
            }

            _exit(0);
        }
    }

    for (int w = 0; w < 4; w++) {
        int status = 0;
        assert(waitpid(workers[w], &status, 0) == workers[w]);

        if (w < 3) {
            assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        } else {
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        }
    }

    /* Drain any pending/abandoned recovery requests via ensure_ready + query */
    assert(sl_xapian_engine_ensure_ready(state_dir, vol_dir, "uuid-soak", false,
                                         0, 0, 5000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(sl_xapian_engine_query(state_dir, vol_dir, "uuid-soak", false,
                                  vol_dir, "kMDItemFSName==\"soak*\"cd",
                                  0, 0, NULL, NULL, &soak_paths, &soak_count,
                                  &more, errbuf, sizeof(errbuf))
           == SL_XAPIAN_OK);
    /* Compare against a brand-new fresh reconcile of the exact same tree */
    assert(sl_xapian_engine_query(fresh_state, vol_dir, "uuid-soak", false,
                                  vol_dir, "kMDItemFSName==\"soak*\"cd",
                                  0, 0, NULL, NULL, &fresh_paths, &fresh_count,
                                  &more, errbuf, sizeof(errbuf))
           == SL_XAPIAN_OK);
    assert(soak_count == fresh_count);

    if (soak_count > 1) {
        qsort(soak_paths, soak_count, sizeof(char *), cmp_str_ptr);
        qsort(fresh_paths, fresh_count, sizeof(char *), cmp_str_ptr);
    }

    for (size_t i = 0; i < soak_count; i++) {
        assert(strcmp(soak_paths[i], fresh_paths[i]) == 0);
    }

    sl_xapian_free_paths(soak_paths, soak_count);
    sl_xapian_free_paths(fresh_paths, fresh_count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - soak test (4 workers + SIGKILL) converged identically (%zu docs)\n",
           soak_count);
}

static void test_reordered_and_cross_volume_convergence(void)
{
    char *root = make_test_root();
    char vol_a[PATH_MAX];
    char vol_b[PATH_MAX];
    char state_a[PATH_MAX];
    char state_b[PATH_MAX];
    char fa[PATH_MAX];
    char fb[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    snprintf(vol_a, sizeof(vol_a), "%s/vol_a", root);
    snprintf(vol_b, sizeof(vol_b), "%s/vol_b", root);
    snprintf(state_a, sizeof(state_a), "%s/state_a", root);
    snprintf(state_b, sizeof(state_b), "%s/state_b", root);
    assert(mkdir(vol_a, 0755) == 0);
    assert(mkdir(vol_b, 0755) == 0);
    assert(mkdir(state_a, 0700) == 0);
    assert(mkdir(state_b, 0700) == 0);
    snprintf(fa, sizeof(fa), "%s/ephemeral.txt", vol_a);
    snprintf(fb, sizeof(fb), "%s/ephemeral.txt", vol_b);
    write_file_mode(fa, "versionone", 0644);
    assert(sl_xapian_engine_ensure_ready(state_a, vol_a, "uuid-xv-a", false,
                                         0, 0, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(sl_xapian_engine_ensure_ready(state_b, vol_b, "uuid-xv-b", false,
                                         0, 0, 1000, errbuf,
                                         sizeof(errbuf)) == SL_XAPIAN_OK);
    /* Reordered sequence: modify -> delete -> recreate with new content, then
     * deliver a stale modify/delete event out of order; final state must match
     * what is currently on disk */
    assert(unlink(fa) == 0);
    write_file_mode(fa, "versiontwo", 0644);
    /* Deliver delete before upsert (out of order relative to disk): */
    assert(sl_xapian_engine_event(state_a, vol_a, "uuid-xv-a",
                                  SL_INDEX_FILE_DELETE, fa, NULL,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(sl_xapian_engine_event(state_a, vol_a, "uuid-xv-a",
                                  SL_INDEX_FILE_MODIFY, fa, NULL,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(sl_xapian_engine_query(state_a, vol_a, "uuid-xv-a", false,
                                  vol_a, "kMDItemTextContent==\"versiontwo\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    /* Cross-volume move: remove from vol A, create in vol B */
    assert(rename(fa, fb) == 0);
    assert(sl_xapian_engine_event(state_a, vol_a, "uuid-xv-a",
                                  SL_INDEX_FILE_DELETE, fa, NULL,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(sl_xapian_engine_event(state_b, vol_b, "uuid-xv-b",
                                  SL_INDEX_FILE_CREATE, fb, NULL,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    paths = NULL;
    count = 0;
    assert(sl_xapian_engine_query(state_a, vol_a, "uuid-xv-a", false,
                                  vol_a, "kMDItemFSName==\"ephemeral*\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    paths = NULL;
    count = 0;
    assert(sl_xapian_engine_query(state_b, vol_b, "uuid-xv-b", false,
                                  vol_b, "kMDItemTextContent==\"versiontwo\"cd",
                                  0, 10, NULL, NULL, &paths, &count, &more,
                                  errbuf, sizeof(errbuf)) == SL_XAPIAN_OK);
    assert(count == 1);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - reordered modify/delete/recreate and cross-volume move converge\n");
}

/*!
 * @brief Run the index-building tests with an unprivileged identity.
 * @returns 0 on success, 77 if privileges cannot be dropped, or EXIT_FAILURE
 *          if temporary directory setup fails.
 */
static int prepare_test_user(void)
{
    if (geteuid() != 0) {
        return 0;
    }

    const struct passwd *account = getpwnam("nobody");

    if (account == NULL || account->pw_uid == 0 || account->pw_gid == 0) {
        fputs("Skipping Xapian tests: no unprivileged nobody account\n", stderr);
        return 77;
    }

    if (setgroups(0, NULL) != 0 || setgid(account->pw_gid) != 0
            || setuid(account->pw_uid) != 0) {
        perror("Skipping Xapian tests: cannot drop root privileges");
        return 77;
    }

    /* Let tmpdir() use the system default if TMPDIR was private to root. */
    const char *temp_dir = getenv("TMPDIR"); //NOSONAR c:S5443: only checks accessibility to unset private root TMPDIR before mkdtemp()

    if (temp_dir != NULL && access(temp_dir, R_OK | W_OK | X_OK) != 0
            && unsetenv("TMPDIR") != 0) {
        perror("Cannot unset inaccessible TMPDIR");
        return EXIT_FAILURE;
    }

    return 0;
}

int main(void)
{
    int status = prepare_test_user();

    if (status != 0) {
        return status;
    }

    umask(0022);
    test_baseline_reconcile_and_query();
    test_unreadable_matches_do_not_consume_limit();
    test_paged_unlimited_query();
    test_ancestor_dir_mode_gates_body_text();
    test_extended_acl_gates_body_text();
    test_symlink_not_followed_during_walk();
    test_identity_collision_and_stale_cleanup();
    test_unix_path_readable();
    test_lock_semantics_per_volume_close_and_fork();
    test_compound_moves_and_lstat_error_classification();
    test_recovery_queue_busy_producer_exit_and_scan_survival();
    test_readiness_partial_coverage_root_change_and_multiprotocol();
    test_initial_build_race_two_processes();
    test_owner_crash_before_commit_and_before_ack();
    test_reader_during_repeated_commits();
    test_multiprocess_soak_convergence();
    test_reordered_and_cross_volume_convergence();
    return 0;
}
