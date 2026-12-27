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
#include <sys/stat.h>
#include <unistd.h>

#include <talloc.h>

#include <atalk/cnid.h>
#include <atalk/dalloc.h>
#include <atalk/spotlight.h>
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
                           0, 10, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 1);
    assert(paths_contain_suffix(paths, count, "/public_doc.txt"));
    sl_xapian_free_paths(paths, count);
    paths = NULL;
    count = 0;
    /* Mode 0600 body text is not indexed */
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemTextContent==\"secretneedle\"cd",
                           0, 10, &paths, &count, &more,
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
    upsert_rc = sl_xapian_upsert_path(db_dir, f_new, errbuf, sizeof(errbuf));
    dirty_rc = sl_xapian_mark_dirty(db_dir, dirty_err, sizeof(dirty_err));
    xapian_peer_release(&peer);
    /* Before Phases 2-3, both fail and index still reports ready without f_new */
    assert(upsert_rc != 0);
    assert(dirty_rc != 0);
    assert(sl_xapian_index_ready(db_dir, vol_dir, "vol-uuid-ev",
                                 errbuf, sizeof(errbuf)) == 1);
    assert(sl_xapian_query(db_dir, vol_dir,
                           "kMDItemFSName==\"arrived_during_lock*\"cd",
                           0, 10, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - repro: busy writer drops event and mark_dirty fails\n");
}

/*!
 * @brief Phase 0 reproduction: unreadable matches consume the query limit
 */
static void test_repro_unreadable_matches_consume_limit(void)
{
    char *root = make_test_root();
    char vol_dir[PATH_MAX];
    char db_dir[PATH_MAX];
    char path[PATH_MAX];
    char errbuf[512] = {0};
    char **paths = NULL;
    size_t count = 0;
    int more = 0;
    size_t unreadable_returned = 0;
    snprintf(vol_dir, sizeof(vol_dir), "%s/vol", root);
    snprintf(db_dir, sizeof(db_dir), "%s/db", root);
    assert(mkdir(vol_dir, 0755) == 0);
    assert(mkdir(db_dir, 0700) == 0);

    for (int i = 0; i < 3; i++) {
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
                           0, 2, &paths, &count, &more,
                           errbuf, sizeof(errbuf)) == 0);
    assert(count == 2);
    assert(more == 1);

    for (size_t i = 0; i < count; i++) {
        if (strstr(paths[i], "limitneedle_unreadable_") != NULL) {
            unreadable_returned++;
        }
    }

    /* Before Phase 1, sl_xapian_query() only checks F_OK, so mode 0000 files
     * are returned and consume the limit */
    assert(unreadable_returned > 0);
    sl_xapian_free_paths(paths, count);
    assert(remove_tree(root) == 0);
    free(root);
    printf("ok - repro: unreadable matches consume query limit (%zu of 2)\n",
           unreadable_returned);
}

int main(void)
{
    test_baseline_reconcile_and_query();
    test_repro_concurrent_reconcile_contention();
    test_repro_event_during_busy_writer();
    test_repro_unreadable_matches_consume_limit();
    return 0;
}
