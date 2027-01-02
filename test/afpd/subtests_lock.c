/*
 * Copyright (C) 2026 Andy Lemin (andylemin)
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
 * @brief Unit tests for afpd fork/adouble open, close and locking paths.
 *
 * Uses the LD_PRELOAD fault-injection shim (faultinject.c) to force libc
 * failures the black-box spectest cannot reach.  Each test returns 0 on
 * success, or a small nonzero code identifying the failure point (surfaced by
 * the harness as "# got: N").
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <signal.h>

#include <atalk/adouble.h>
#include <atalk/directory.h>
#include <atalk/logger.h>
#include <atalk/vfs.h>
#include <atalk/volume.h>

#include "directory.h"
#include "faultinject.h"
#include "file.h"
#include "fork.h"
#include "peer_lock.h"
#include "subtests_lock.h"
#include "test.h"      /* TEST_SKIP */
#include "test_capabilities.h"

/*!
 * @brief Framework capability probe: does fault injection reach into libatalk?
 *
 * Category: framework integrity (meta-test).  Not a netatalk behavioural test —
 * it validates the harness.  The LD_PRELOAD shim interposes libc symbols at
 * dynamic-link resolution; this arms an EMFILE on the next open() and calls
 * ad_open() (whose open() lives in the shared libatalk.so), then checks the
 * open failed with the injected errno.
 *
 * Interception is not reliable on every platform — macOS's two-level namespace
 * ignores a plain symbol preload, so the injected fault never fires there.  In
 * that case this returns TEST_SKIP rather than failing: the result is then
 * honest per-platform (injection-based tests run where the mechanism works and
 * skip where it does not).
 *
 * The errno check lives only in the probe, which owns a direct open() it
 * controls; after ad_open() returns, errno is unreliable (its EC_* error path
 * runs close()/logging that can overwrite it), so the libatalk leg asserts only
 * that the open FAILED while armed, not the specific errno.
 */
int utest_faultinject_selftest(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    snprintf(path, sizeof(path), "%s/fi_selftest", vol->v_path);

    /* Capability probe: does the preload intercept open() here, with the armed
     * errno?  If not (e.g. macOS two-level namespace), skip — injection-
     * dependent tests skip too. */
    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    /* It works; also confirm injection reaches open() *inside libatalk* (via
     * ad_open), not just a direct libc open from the executable. */
    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        return 1;                    /* setup create failed */
    }

    ad_close(&ad, ADFLAGS_DF);
    ad_init(&ad, vol);
    fault_inject_reset();
    fi.open_armed = 1;
    fi.open_fail_after = 0;          /* fail the very next open */
    fi.open_errno = EMFILE;
    int ad_ret = ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR, 0666);
    fault_inject_reset();

    if (ad_ret == 0) {
        ad_close(&ad, ADFLAGS_DF);   /* libatalk open not intercepted */
        (void)unlink(path);
        return 2;
    }

    (void)unlink(path);
    return 0;
}

/* Is fd a currently-valid descriptor in this process? */
static int fd_is_open(int fd)
{
    return fd >= 0 && fcntl(fd, F_GETFD) != -1;
}

/*!
 * @brief afp_openfork() error cleanup closes an open fork's fd (no leak).
 *
 * Category: accounting invariant.  The invariant: after the open-error cleanup
 * ad_close(DF|RF|HF|SETSHRMD), no fork fd survives.  When afp_openfork() fails
 * partway it must close whatever the first ad_open() opened, or that fd leaks
 * into the long-lived child.  Verified by accounting (not an fd-count scan, which
 * is racy and Linux-only): capture the raw data-fork fd, run the cleanup, and
 * assert two independent ledgers agree the fd is gone — the ad layer
 * (ad_data_fileno == -1) and the kernel (fcntl(fd) -> EBADF).  A negative control
 * (fd open before cleanup) keeps the assertion from passing vacuously.
 */
int utest_openfork_no_fd_leak(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    int dfd;
    snprintf(path, sizeof(path), "%s/fi_leak", vol->v_path);
    ad_init(&ad, vol);

    /* First ad_open(): opens a real data-fork fd (refcount 1). */
    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        return 1;                    /* setup open failed */
    }

    dfd = ad_data_fileno(&ad);

    /* Negative control: before cleanup the fd must be open, else the leak
     * assertion below would pass vacuously. */
    if (!fd_is_open(dfd)) {
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 2;                    /* fd not open after a successful open?! */
    }

    /* Run afp_openfork()'s error-path cleanup (close keyed on open-state). */
    if (ad_data_open(&ad) || ad_meta_open(&ad) || ad_rsrc_open(&ad)) {
        ad_close(&ad, (ADFLAGS_DF | ADFLAGS_RF | ADFLAGS_HF) | ADFLAGS_SETSHRMD);
    }

    (void)unlink(path);

    /* ad-layer accounting: the data-fork fileno must be reset. */
    if (ad_data_fileno(&ad) != -1) {
        return 3;                    /* ad layer still records the fd open */
    }

    /* kernel truth: the captured fd must really be closed (the leak check). */
    if (fd_is_open(dfd)) {
        return 4;                    /* fd leaked: cleanup did not close it */
    }

    return 0;
}

/*!
 * @brief Shared-adouble open/close refcount + fileno ledger stays balanced.
 *
 * Category: accounting invariant (broad).  When several forks reference one
 * inode they share a single struct adouble; ad_open_df()'s already-open path
 * bumps the fd-level adf_refcount instead of opening a second fd, and ad_close()
 * decrements it, closing the fd only at the last reference.  This pins down that
 * whole family with one test by walking the ledger across a multi-reference
 * open/close sequence and asserting the two coupled invariants at every step:
 *   - the fd is open  iff  adf_refcount > 0   (fileno reset to -1 exactly at 0);
 *   - refcount tracks references exactly (N opens need N closes; an early close
 *     must not close the shared fd while a sibling reference remains).
 * It is the regression net that protects every open/close/cleanup path the
 * fork series touches.
 */
int utest_shared_adouble_refcount_balance(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    int dfd;
    snprintf(path, sizeof(path), "%s/fi_shared", vol->v_path);
    ad_init(&ad, vol);

    /* Reference 1: real open. */
    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        return 1;                    /* setup open failed */
    }

    dfd = ad_data_fileno(&ad);

    if (dfd < 0 || ad.ad_data_fork.adf_refcount != 1 || !fd_is_open(dfd)) {
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 2;                    /* fresh open: expected refcount 1, fd open */
    }

    /* Reference 2: same adouble already open -> refcount++, same fd (no 2nd open). */
    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR, 0666) != 0) {
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 3;                    /* second reference open failed */
    }

    if (ad.ad_data_fork.adf_refcount != 2 || ad_data_fileno(&ad) != dfd) {
        (void)unlink(path);
        return 4;                    /* 2nd ref must share the fd, refcount 2 */
    }

    /* Release reference 2: refcount 2->1, fd must stay open (sibling holds it). */
    ad_close(&ad, ADFLAGS_DF);

    if (ad.ad_data_fork.adf_refcount != 1) {
        (void)unlink(path);
        return 5;                    /* refcount did not drop to 1 */
    }

    if (ad_data_fileno(&ad) != dfd || !fd_is_open(dfd)) {
        (void)unlink(path);
        return 6;                    /* shared fd wrongly closed at refcount 1 */
    }

    /* Release reference 1 (last): refcount 1->0, fd closed and fileno reset. */
    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);

    if (ad.ad_data_fork.adf_refcount != 0) {
        return 7;                    /* last close did not zero the refcount */
    }

    if (ad_data_fileno(&ad) != -1) {
        return 8;                    /* fileno not reset at last close */
    }

    if (fd_is_open(dfd)) {
        return 9;                    /* fd leaked: not closed at last reference */
    }

    return 0;
}

/*!
 * @brief ad_close() hard-fails on an adf_refcount underflow.
 *
 * Category: targeted (nuanced).  Accounting invariants are too broad to reach
 * this: the underflow guard's else-branch fires only in a desync no correct
 * open/close sequence produces — fileno still valid (>= 0) yet adf_refcount
 * already <= 0 (a balanced close clears the fileno exactly as the refcount hits
 * 0).  The guard is defense-in-depth against a future stray double-close on a
 * shared adouble, so the test deliberately manufactures that precise state:
 * open the data fork, force adf_refcount to 0, then ad_close() — the outer
 * fileno guard passes, the refcount else fires, AFP_ASSERT (live in
 * debugoptimized) abort()s.
 *
 * AFP_ASSERT abort()s the process, so run it in a fork()ed child and assert the
 * child died via SIGABRT; the parent (the harness) survives.  AFP_ASSERT
 * self-gates on NDEBUG: in a release/NDEBUG build it compiles to a no-op and the
 * guard cannot abort, so the test skips there rather than failing — its result
 * is correctly build-type-aware.
 */
int utest_adclose_underflow_aborts(const struct vol *vol)
{
#ifdef NDEBUG
    /* AFP_ASSERT is a no-op here; the guard logs but cannot abort. */
    (void)vol;
    return TEST_SKIP;
#else
    char path[MAXPATHLEN + 1];
    pid_t pid;
    int status;
    snprintf(path, sizeof(path), "%s/fi_underflow", vol->v_path);
    pid = fork();

    if (pid < 0) {
        LOG(log_error, logtype_afpd, "underflow: fork failed: %s", strerror(errno));
        return 1;
    }

    if (pid == 0) {
        /* Child: manufacture fileno>=0 with adf_refcount==0, then close. */
        struct adouble ad;
        ad_init(&ad, vol);

        if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                    0666) != 0) {
            _exit(2);                /* setup failure, distinct from SIGABRT */
        }

        /* Desync: fd still open, but the fd-level refcount is exhausted. */
        ad.ad_data_fork.adf_refcount = 0;
        ad_close(&ad, ADFLAGS_DF);   /* fileno>=0 && refcount<=0 -> guard abort */
        _exit(3);                    /* must not reach: guard did not fire */
    }

    /* Parent: reap and check the child aborted. */
    if (waitpid(pid, &status, 0) != pid) {
        LOG(log_error, logtype_afpd, "underflow: waitpid failed: %s",
            strerror(errno));
        (void)unlink(path);
        return 4;
    }

    (void)unlink(path);

    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT) {
        return 0;                    /* guard fired as designed */
    }

    if (WIFEXITED(status)) {
        LOG(log_error, logtype_afpd,
            "underflow: child exited %d without aborting — guard did not fire",
            WEXITSTATUS(status));
    } else {
        LOG(log_error, logtype_afpd,
            "underflow: child died on signal %d, expected SIGABRT",
            WTERMSIG(status));
    }

    return 5;
#endif
}

/*!
 * @brief Read-only downgrade retry re-opens without destructive flags.
 *
 * Category: targeted (nuanced).  ad_open_df() retries a failed open() read-only
 * when the caller passed ADFLAGS_SETSHRMD | ADFLAGS_RDONLY and attempt 1 hit
 * EACCES/EPERM/EROFS; the retry must strip O_TRUNC/O_CREAT/O_EXCL, not just flip
 * the access mode, or a SETSHRMD|RDONLY|TRUNC caller would truncate on the retry
 * a file it asked to open read-only.  No fd/refcount ledger sees this -- the bug
 * is in which flags the second open() carries -- so drive the retry and inspect
 * the flags the shim recorded.  ad2openflags() makes attempt 1 O_RDWR|O_TRUNC;
 * arming EACCES on it forces the retry, whose flags land in open_last_flags
 * (open_calls == 2).  Skips where the shim cannot intercept libatalk's open().
 */
int utest_ro_retry_strips_destructive_flags(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    int ad_ret, retry_flags, calls;
    snprintf(path, sizeof(path), "%s/fi_ro_retry", vol->v_path);

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    /* Disarm any injection a prior test left armed before the pre-create setup,
     * so a stale fi.open_armed cannot fail it or skew open_calls. */
    fault_inject_reset();
    /* Pre-create: the RDONLY retry (no O_CREAT) needs the file to exist. */
    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        (void)unlink(path);          /* may have been created before failing */
        return 1;                    /* setup create failed */
    }

    ad_close(&ad, ADFLAGS_DF);
    ad_init(&ad, vol);
    fault_inject_reset();
    fi.open_armed = 1;
    fi.open_fail_after = 0;           /* attempt 1 fails EACCES; retry runs */
    fi.open_errno = EACCES;
    ad_ret = ad_open(&ad, path,
                     ADFLAGS_DF | ADFLAGS_RDONLY | ADFLAGS_SETSHRMD | ADFLAGS_TRUNC,
                     0666);
    calls = fi.open_calls;
    retry_flags = fi.open_last_flags;
    fault_inject_reset();

    if (ad_ret == 0) {
        ad_close(&ad, ADFLAGS_DF);
    }

    (void)unlink(path);

    if (calls != 2) {
        return 2;                    /* negative control: retry did not run */
    }

    if (retry_flags & O_TRUNC) {
        return 3;                    /* destructive flag survived the RO retry */
    }

    if (retry_flags & (O_RDWR | O_WRONLY)) {
        return 4;                    /* retry not downgraded to read-only */
    }

    if (ad_ret != 0) {
        return 5;                    /* read-only retry open failed */
    }

    return 0;
}

/*!
 * @brief ad2openflags(): RDONLY+SETSHRMD on the data fork is promoted to O_RDWR
 *        (share-mode locks need a writable fd); CHECK_OF and plain RDONLY stay
 *        O_RDONLY.
 *
 * Category: targeted.  This promotion is load-bearing and easy to break silently
 * (O_RDONLY is 0, so a regression only surfaces as subtle lock behaviour or
 * strict-backend EINVAL).  The access mode has no fd/refcount ledger; observe it
 * via the shim, which records each armed open()'s flags in fi.open_last_flags.
 * Arm with open_fail_after = -1 to record without failing.  Skips where the shim
 * cannot intercept libatalk's open().
 */
int utest_ad2openflags_accmode(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    int ad_ret;
    int check_calls;
    int check_flags;
    int check_ret;
    int ro_flags;
    int shrmd_flags;
    snprintf(path, sizeof(path), "%s/fi_ad2openflags", vol->v_path);

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    fault_inject_reset();
    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE, 0666) != 0) {
        (void)unlink(path);
        return 1;                    /* setup create failed */
    }

    ad_close(&ad, ADFLAGS_DF);
    /* (1) RDONLY + SETSHRMD must be promoted to O_RDWR */
    ad_init(&ad, vol);
    fault_inject_reset();
    fi.open_armed = 1;
    fi.open_fail_after = -1;         /* record flags, never fail */
    ad_ret = ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDONLY | ADFLAGS_SETSHRMD);
    shrmd_flags = fi.open_last_flags;
    fault_inject_reset();

    if (ad_ret == 0) {
        ad_close(&ad, ADFLAGS_DF);
    }

    /* (2) CHECK_OF only probes locks and must use one read-only open. */
    ad_init(&ad, vol);
    fault_inject_reset();
    fi.open_armed = 1;
    fi.open_fail_after = -1;
    ad_ret = ad_open(&ad, path, ADFLAGS_CHECK_OF | ADFLAGS_RDONLY);
    check_ret = ad_ret;
    check_flags = fi.open_last_flags;
    check_calls = fi.open_calls;
    fault_inject_reset();

    if (ad_ret == 0) {
        ad_close(&ad, ADFLAGS_CHECK_OF);
    }

    /* (3) plain RDONLY (no SETSHRMD) must stay O_RDONLY */
    ad_init(&ad, vol);
    fault_inject_reset();
    fi.open_armed = 1;
    fi.open_fail_after = -1;
    ad_ret = ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDONLY);
    ro_flags = fi.open_last_flags;
    fault_inject_reset();

    if (ad_ret == 0) {
        ad_close(&ad, ADFLAGS_DF);
    }

    (void)unlink(path);

    if ((shrmd_flags & O_ACCMODE) != O_RDWR) {
        return 2;                    /* SETSHRMD|RDONLY not promoted to O_RDWR */
    }

    if (check_ret != 0 || check_calls != 1
            || (check_flags & O_ACCMODE) != O_RDONLY
            || !(check_flags & O_NONBLOCK)) {
        return 4;                    /* CHECK_OF added an open, write access,
                                      * or a blocking open */
    }

    if ((ro_flags & O_ACCMODE) != O_RDONLY) {
        return 3;                    /* plain RDONLY wrongly opened writable */
    }

    return 0;
}

/*!
 * @brief A check-only probe of version 2 metadata on a read-only filesystem
 *        retries the metadata file read-only
 *
 * Version 2 metadata asks for O_RDWR even under ADFLAGS_RDONLY. The shim lets
 * the data fork open and fails the next open, of the metadata file, once with
 * EROFS; the probe must then reopen it read-only and succeed.
 *
 * @returns 0, TEST_SKIP without the shim, 1 when the fixture failed, 2 when
 *          the retry did not run, 3 when it kept write access or O_TRUNC,
 *          4 when the probe failed
 */
int utest_check_of_v2_meta_ro_retry(struct vol *vol)
{
    const int saved_adouble = vol->v_adouble;
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    char adpath[MAXPATHLEN + 1];
    char adfile[MAXPATHLEN + 1];
    int ad_ret;
    int calls;
    int last_flags;
    int ret = 1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(path, sizeof(path), "%s/fi_check_of_v2", vol->v_path);
    snprintf(adpath, sizeof(adpath), "%s/.AppleDouble", vol->v_path);
    snprintf(adfile, sizeof(adfile), "%s/.AppleDouble/fi_check_of_v2",
             vol->v_path);
    fault_inject_reset();
    vol->v_adouble = AD_VERSION2;
    initvol_vfs(vol);
    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_HF | ADFLAGS_RDWR
                | ADFLAGS_CREATE, 0666) != 0) {
        goto out;
    }

    ad_close(&ad, ADFLAGS_DF | ADFLAGS_HF);
    ad_init(&ad, vol);
    fi.open_armed = 1;
    fi.open_fail_after = 1;          /* data fork opens; metadata fails once */
    fi.open_errno = EROFS;
    ad_ret = ad_open(&ad, path, ADFLAGS_CHECK_OF | ADFLAGS_HF | ADFLAGS_RDONLY);
    calls = fi.open_calls;
    last_flags = fi.open_last_flags;
    fault_inject_reset();

    if (ad_ret == 0) {
        ad_close(&ad, ADFLAGS_HF | ADFLAGS_CHECK_OF);
    }

    if (calls != 3) {
        fprintf(stderr, "v2 CHECK_OF metadata: %d opens, wanted 3\n", calls);
        ret = 2;
    } else if ((last_flags & O_ACCMODE) != O_RDONLY
               || (last_flags & O_TRUNC)) {
        ret = 3;
    } else if (ad_ret != 0) {
        ret = 4;
    } else {
        ret = 0;
    }

out:
    fault_inject_reset();
    (void)unlink(adfile);
    (void)unlink(path);
    vol->v_adouble = saved_adouble;
    initvol_vfs(vol);
    (void)rmdir(adpath);
    return ret;
}

static void fifo_alarm(int sig _U_)
{
    /* silence the alarm for testing */
}

/*!
 * @brief Version 2 metadata read without a fork probe retries read-only on a
 *        read-only filesystem, and that retry does not wait on a FIFO
 *
 * The shim fails the O_RDWR open of the metadata file once with EROFS. A plain
 * ad_metadata() of a regular file, as an enumeration reads it, must reopen the
 * metadata read-only. So must check_delete_inhibit() on a FIFO, which skips the
 * fork probe, and find the DeleteInhibit its metadata file stores. A metadata
 * file that is itself a FIFO must fail with EINVAL; an alarm interrupts a
 * retry that waits for its writer.
 *
 * @returns 0, TEST_SKIP without the shim, 1 when the fixture failed, 2 when
 *          the plain read did not retry read-only, 3 when it failed or missed
 *          the attribute, 4 when check_delete_inhibit missed the attribute of
 *          the FIFO, 5 when the retry on a FIFO blocked, 6 when it did not
 *          fail with EINVAL
 */
int utest_v2_meta_ro_retry_no_probe(struct vol *vol)
{
    const int saved_adouble = vol->v_adouble;
    struct sigaction sa;
    struct sigaction old_sa;
    struct adouble ad;
    struct path fpath;
    char path[MAXPATHLEN + 1];
    char adpath[MAXPATHLEN + 1];
    char adfile[MAXPATHLEN + 1];
    uint16_t attr = 0;
    int ad_ret;
    int ad_errno;
    int calls;
    int last_flags;
    int inhibit;
    int ret = 1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(path, sizeof(path), "%s/fi_v2_no_probe", vol->v_path);
    snprintf(adpath, sizeof(adpath), "%s/.AppleDouble", vol->v_path);
    snprintf(adfile, sizeof(adfile), "%s/.AppleDouble/fi_v2_no_probe",
             vol->v_path);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fifo_alarm;     /* no SA_RESTART: a blocked open fails */
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGALRM, &sa, &old_sa) != 0) {
        return 1;
    }

    fault_inject_reset();
    vol->v_adouble = AD_VERSION2;
    initvol_vfs(vol);
    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_HF | ADFLAGS_RDWR
                | ADFLAGS_CREATE, 0666) != 0) {
        goto out;
    }

    (void)ad_setattr(&ad, htons(ATTRBIT_NODELETE));
    ad_ret = ad_flush(&ad);
    ad_close(&ad, ADFLAGS_DF | ADFLAGS_HF);

    if (ad_ret != 0) {
        goto out;
    }

    /* a regular file, without the fork probe */
    ad_init(&ad, vol);
    fi.open_armed = 1;
    fi.open_fail_after = 0;          /* the metadata file is the only open */
    fi.open_errno = EROFS;
    ad_ret = ad_metadata(path, 0, &ad);
    calls = fi.open_calls;
    last_flags = fi.open_last_flags;
    fault_inject_reset();

    if (ad_ret == 0) {
        ad_getattr(&ad, &attr);
        ad_close(&ad, ADFLAGS_HF);
    }

    if (calls != 2 || (last_flags & O_ACCMODE) != O_RDONLY
            || (last_flags & O_TRUNC)) {
        fprintf(stderr, "v2 metadata: %d opens, wanted 2, last flags 0x%x\n",
                calls, (unsigned)last_flags);
        ret = 2;
        goto out;
    }

    if (ad_ret != 0 || !(attr & htons(ATTRBIT_NODELETE))) {
        ret = 3;
        goto out;
    }

    /* a FIFO in the file's place, which keeps the metadata file */
    if (unlink(path) != 0 || mkfifo(path, 0644) != 0) {
        goto out;
    }

    memset(&fpath, 0, sizeof(fpath));
    fpath.u_name = path;

    if (lstat(path, &fpath.st) != 0) {
        goto out;
    }

    fpath.st_valid = 1;
    fi.open_armed = 1;
    fi.open_fail_after = 0;
    fi.open_errno = EROFS;
    alarm(5);
    inhibit = check_delete_inhibit(vol, -1, &fpath);
    alarm(0);
    fault_inject_reset();

    if (inhibit != AFPERR_OLOCK) {
        fprintf(stderr, "check_delete_inhibit on a FIFO with v2 metadata: %d\n",
                inhibit);
        ret = 4;
        goto out;
    }

    /* a FIFO in the metadata file's place */
    if (unlink(adfile) != 0 || mkfifo(adfile, 0644) != 0) {
        goto out;
    }

    ad_init(&ad, vol);
    fi.open_armed = 1;
    fi.open_fail_after = 0;
    fi.open_errno = EROFS;
    alarm(5);
    ad_ret = ad_metadata(path, 0, &ad);
    ad_errno = errno;
    alarm(0);
    fault_inject_reset();

    if (ad_ret == 0) {
        ad_close(&ad, ADFLAGS_HF);
        ret = 6;
    } else if (ad_errno == EINTR) {
        ret = 5;
    } else if (ad_errno != EINVAL) {
        fprintf(stderr, "v2 metadata FIFO: %s\n", strerror(ad_errno));
        ret = 6;
    } else {
        ret = 0;
    }

out:
    alarm(0);
    (void)sigaction(SIGALRM, &old_sa, NULL);
    fault_inject_reset();
    (void)unlink(adfile);
    (void)unlink(path);
    vol->v_adouble = saved_adouble;
    initvol_vfs(vol);
    (void)rmdir(adpath);
    return ret;
}

/*!
 * @brief A check-only probe of a FIFO without a writer neither waits nor
 *        succeeds, and DeleteInhibit on that FIFO still allows the delete
 *
 * A read-only open of a FIFO without a writer blocks on Linux. An alarm
 * interrupts such a regression, so the test fails instead of hanging.
 *
 * @returns 0, 1 when the fixture failed, 2 when the probe blocked, 3 when it
 *          did not fail with EINVAL, 4 when check_delete_inhibit refused
 */
int utest_check_of_fifo_refused(const struct vol *vol)
{
    struct sigaction sa;
    struct sigaction old_sa;
    struct adouble ad;
    struct path fpath;
    char path[MAXPATHLEN + 1];
    int ad_ret;
    int ad_errno;
    int inhibit;
    snprintf(path, sizeof(path), "%s/fi_check_of_fifo", vol->v_path);
    (void)unlink(path);

    if (mkfifo(path, 0644) != 0) {
        return 1;
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fifo_alarm;     /* no SA_RESTART: a blocked open fails */
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGALRM, &sa, &old_sa) != 0) {
        (void)unlink(path);
        return 1;
    }

    alarm(5);
    ad_init(&ad, vol);
    ad_ret = ad_open(&ad, path, ADFLAGS_CHECK_OF | ADFLAGS_RDONLY);
    ad_errno = errno;

    if (ad_ret == 0) {
        ad_close(&ad, ADFLAGS_CHECK_OF);
    }

    memset(&fpath, 0, sizeof(fpath));
    fpath.u_name = path;
    alarm(5);                       /* each open that could block gets one */
    inhibit = check_delete_inhibit(vol, -1, &fpath);
    alarm(0);
    (void)sigaction(SIGALRM, &old_sa, NULL);
    (void)unlink(path);

    if (ad_ret != 0 && ad_errno == EINTR) {
        return 2;
    }

    if (ad_ret == 0 || ad_errno != EINVAL) {
        fprintf(stderr, "CHECK_OF on a FIFO: %d (%s)\n", ad_ret,
                strerror(ad_errno));
        return 3;
    }

    if (inhibit != AFP_OK) {
        fprintf(stderr, "check_delete_inhibit on a FIFO: %d\n", inhibit);
        return 4;
    }

    return 0;
}

/* ====================================================================== *
 * Delete-conflict GET tests (ad_testlock_range / ad_testlock_whole /
 * of_get_locks / deletefile).
 *
 * F_GETLK never reports the calling process's own locks, so a conflict a
 * probe must see has to be held by ANOTHER process.  peer_hold_lock() forks a
 * child that takes a real fcntl lock on the backing file and parks until told
 * to exit, giving the parent a genuine cross-process holder to probe against.
 * ====================================================================== */

/* Seed a struct path for the conflict helpers: u_name only, st_valid 0 so
 * of_findname()/of_get_locks() stat it fresh. */
static void seed_path(struct path *path, char *u_name)
{
    memset(path, 0, sizeof(*path));
    path->u_name = u_name;
}

/* Create a scratch file of `size` bytes under the volume, returning its full
 * path in out[]/outlen.  Returns 0 on success. */
static int make_scratch(const struct vol *vol, const char *leaf,
                        off_t size, char *out, size_t outlen)
{
    struct adouble ad;
    int n = snprintf(out, outlen, "%s/%s", vol->v_path, leaf);

    if (n < 0 || (size_t)n >= outlen) {
        return -1;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, out, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE, 0666) != 0) {
        return -1;
    }

    if (size > 0) {
        (void)ftruncate(ad_data_fileno(&ad), size);
    }

    ad_close(&ad, ADFLAGS_DF);
    return 0;
}

/*!
 * @brief A probe of a data fork under a write lease waits for the lease
 *
 * Linux fails an O_NONBLOCK open of a leased regular file with EWOULDBLOCK.
 * The shim stands in for the lease; the probe must retry with O_NONBLOCK
 * so a replacement FIFO cannot block it.
 *
 * @returns 0, TEST_SKIP without the shim, 1 when the fixture failed, 2 when
 *          the retry lost O_NONBLOCK, 3 when it failed
 */
int utest_check_of_lease_retry(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    int ad_ret;
    int calls;
    int last_flags;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(path, sizeof(path), "%s/fi_check_of_lease", vol->v_path);
    fault_inject_reset();
    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        (void)unlink(path);
        return 1;
    }

    ad_close(&ad, ADFLAGS_DF);
    ad_init(&ad, vol);
    fi.open_armed = 1;
    fi.open_fail_after = 0;
    fi.open_errno = EWOULDBLOCK;
    ad_ret = ad_open(&ad, path, ADFLAGS_CHECK_OF | ADFLAGS_RDONLY);
    calls = fi.open_calls;
    last_flags = fi.open_last_flags;
    fault_inject_reset();

    if (ad_ret == 0) {
        ad_close(&ad, ADFLAGS_CHECK_OF);
    }

    (void)unlink(path);

    if (calls != 2 || !(last_flags & O_NONBLOCK)) {
        fprintf(stderr, "CHECK_OF under a lease: %d opens, last flags 0x%x\n",
                calls, (unsigned)last_flags);
        return 2;
    }

    return ad_ret == 0 ? 0 : 3;
}

static char lease_swap_path[MAXPATHLEN + 1];
static int lease_swap_error;

static void lease_swap_to_fifo(void)
{
    if (unlink(lease_swap_path) != 0 || mkfifo(lease_swap_path, 0600) != 0) {
        lease_swap_error = errno;
    }
}

static void lease_schedule_fifo_swap(void)
{
    fi.open_hook = lease_swap_to_fifo;
}

/*!
 * @brief A FIFO swapped in after a lease error never reaches a blocking open
 *
 * The open hook schedules a pathname swap on the second open. The first
 * open reports EWOULDBLOCK as a leased regular file would. An alarm turns a
 * blocking FIFO retry into a test failure instead of hanging the suite.
 * Exercise both the CHECK_OF data fork and the ._ header probe.
 *
 * @returns 0, TEST_SKIP without the shim, or a nonzero failure code
 */
int utest_lease_retry_fifo_swap(const struct vol *vol)
{
    struct sigaction sa;
    struct sigaction old_sa;
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    int ad_ret;
    int ad_errno;
    int header_ret;
    int calls;
    int last_flags;
    int fd;
    int ret = 1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(path, sizeof(path), "%s/fi_lease_fifo_swap", vol->v_path);
    snprintf(lease_swap_path, sizeof(lease_swap_path), "%s", path);
    (void)unlink(path);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fifo_alarm;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGALRM, &sa, &old_sa) != 0) {
        return 1;
    }

    for (int probe = 0; probe < 2; probe++) {
        fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);

        if (fd == -1) {
            goto out;
        }

        close(fd);
        ad_init(&ad, vol);
        fault_inject_reset();
        lease_swap_error = 0;
        fi.open_armed = 1;
        fi.open_fail_after = 0;
        fi.open_errno = EWOULDBLOCK;
        fi.open_hook = lease_schedule_fifo_swap;
        alarm(5);

        if (probe == 0) {
            ad_ret = ad_open(&ad, path, ADFLAGS_CHECK_OF | ADFLAGS_RDONLY);
            ad_errno = errno;

            if (ad_ret == 0) {
                ad_close(&ad, ADFLAGS_CHECK_OF);
            }
        } else {
            header_ret = ad_valid_header_osx(path, -1);
        }

        alarm(0);
        calls = fi.open_calls;
        last_flags = fi.open_last_flags;
        fault_inject_reset();

        if (lease_swap_error != 0 || calls != 2
                || !(last_flags & O_NONBLOCK)) {
            ret = 2;
            goto out;
        }

        if ((probe == 0 && (ad_ret != -1 || ad_errno != EINVAL))
                || (probe == 1 && header_ret != 1)) {
            ret = 3;
            goto out;
        }

        if (unlink(path) != 0) {
            goto out;
        }
    }

    ret = 0;
out:
    alarm(0);
    fault_inject_reset();
    (void)sigaction(SIGALRM, &old_sa, NULL);
    (void)unlink(path);
    return ret;
}

/*!
 * @brief DeleteInhibit on a filesystem without EAs on special files
 *
 * ZFS on FreeBSD fails the EA read of a FIFO with EOPNOTSUPP. Such a FIFO
 * holds no DeleteInhibit; a regular file with that error still fails closed.
 *
 * @returns 0, TEST_SKIP without the shim or off Linux, 1 when the fixture
 *          failed, 2 when the FIFO was refused, 3 when the regular file was
 *          not
 */
int utest_delete_inhibit_fifo_without_ea(const struct vol *vol)
{
#ifdef __linux__
    struct path fpath;
    char fifo[MAXPATHLEN + 1];
    char file[MAXPATHLEN + 1];
    int fifo_rc;
    int file_rc;

    if (vol->v_adouble != AD_VERSION_EA
            || !test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(fifo, sizeof(fifo), "%s/fi_inhibit_fifo", vol->v_path);
    (void)unlink(fifo);

    if (mkfifo(fifo, 0644) != 0) {
        return 1;
    }

    if (make_scratch(vol, "fi_inhibit_file", 0, file, sizeof(file)) != 0) {
        (void)unlink(fifo);
        return 1;
    }

    fault_inject_reset();
    fi.getxattr_errno = EOPNOTSUPP;
    seed_path(&fpath, fifo);
    fifo_rc = check_delete_inhibit(vol, -1, &fpath);
    seed_path(&fpath, file);
    file_rc = check_delete_inhibit(vol, -1, &fpath);
    fault_inject_reset();
    (void)unlink(fifo);
    (void)unlink(file);

    if (fifo_rc != AFP_OK || file_rc != AFPERR_ACCESS) {
        fprintf(stderr, "check_delete_inhibit without EAs: FIFO %d, file %d\n",
                fifo_rc, file_rc);
    }

    if (fifo_rc != AFP_OK) {
        return 2;
    }

    return file_rc == AFPERR_ACCESS ? 0 : 3;
#else
    (void)vol;
    return TEST_SKIP;
#endif
}

/*!
 * @brief A delete's lock read does not wait on a FIFO
 *
 * A FIFO the stat names has no locks, and its delete succeeds. One that took
 * a regular file's place after the stat fails the lock read closed. An alarm
 * interrupts an open that waits for a writer.
 *
 * @returns 0, 1 when the fixture failed, 2 when the lock read of a swapped
 *          FIFO did not fail closed, 3 when it blocked, 4 when the delete of
 *          a FIFO blocked or was refused, 5 when the FIFO is still there
 */
int utest_delete_fifo_does_not_block(const struct vol *vol)
{
    struct sigaction sa;
    struct sigaction old_sa;
    struct path fpath;
    struct stat st;
    char path[MAXPATHLEN + 1];
    int df_locked;
    int rf_locked;
    uint16_t band_held;
    unsigned left;
    int rc;
    int ret = 1;
    snprintf(path, sizeof(path), "%s/fi_delete_fifo", vol->v_path);
    (void)unlink(path);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fifo_alarm;     /* no SA_RESTART: a blocked open fails */
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGALRM, &sa, &old_sa) != 0) {
        return 1;
    }

    if (mkfifo(path, 0644) != 0) {
        goto out;
    }

    /* the stat of the regular file that the FIFO replaced */
    memset(&fpath, 0, sizeof(fpath));
    fpath.u_name = path;

    if (lstat(path, &fpath.st) != 0) {
        goto out;
    }

    fpath.st.st_mode = S_IFREG | 0644;
    fpath.st_valid = 1;
    alarm(5);
    rc = of_get_locks(vol, -1, &fpath, 1, 0, 0, 0, 0, 0, ALL_BAND_BITS, 1,
                      &df_locked, &rf_locked, &band_held);
    left = alarm(0);

    if (left == 0) {
        ret = 3;
        goto out;
    }

    if (rc != OF_LOCKS_ERROR) {
        fprintf(stderr, "lock read of a swapped FIFO: %d\n", rc);
        ret = 2;
        goto out;
    }

    alarm(5);
    rc = deletefile(vol, -1, path, 0, NULL);
    left = alarm(0);

    if (left == 0 || rc != AFP_OK) {
        fprintf(stderr, "delete of a FIFO: %d, %u s left\n", rc, left);
        ret = 4;
        goto out;
    }

    ret = lstat(path, &st) == 0 ? 5 : 0;
out:
    alarm(0);
    (void)sigaction(SIGALRM, &old_sa, NULL);
    (void)unlink(path);
    return ret;
}

/*!
 * @brief ad_testlock_range() clamps a data-zone probe; never sweeps the band.
 *
 * Category: targeted.  A whole-data-zone request (len == 0) must be bounded to
 * the data zone (issued l_len != 0, l_start + l_len <= BYTELOCK_MAX), not turned
 * into a POSIX l_len == 0 ("to infinity") that would reach the share-mode band.
 * An explicit band probe (off >= AD_FILELOCK_BASE) must pass through unclamped.
 * Observed via the shim's lock-fcntl recorder.  Skips where the shim cannot
 * intercept libatalk's fcntl().
 */
int utest_testlock_range_clamp(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    off_t whole_len;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (make_scratch(vol, "fi_clamp", 200, path, sizeof(path)) != 0) {
        return 1;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR, 0666) != 0) {
        (void)unlink(path);
        return 2;
    }

    /* whole data zone (len 0): must be clamped, one F_GETLK, l_len finite */
    fault_inject_reset();
    fi.fcntl_watch = 1;
    (void)ad_testlock_range(&ad, ADEID_DFORK, 0, 0);
    whole_len = fi.lock_last_len;

    if (fi.getlk_calls != 1) {
        fault_inject_reset();
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 3;                    /* expected exactly one F_GETLK */
    }

    if (fi.lock_last_type != F_WRLCK) {
        fault_inject_reset();
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 4;                    /* must probe with explicit F_WRLCK */
    }

    if (whole_len == 0) {
        fault_inject_reset();
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 5;                    /* len 0 == "to infinity": sweeps the band */
    }

    if (fi.lock_last_start + whole_len > BYTELOCK_MAX) {
        fault_inject_reset();
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 6;                    /* clamp must stay within the data zone */
    }

    /* explicit band probe: passes through unclamped (l_start at the sentinel) */
    fi.getlk_calls = 0;
    (void)ad_testlock_range(&ad, ADEID_DFORK, AD_FILELOCK_OPEN_WR, 1);

    if (fi.getlk_calls != 1 || fi.lock_last_start != AD_FILELOCK_OPEN_WR
            || fi.lock_last_len != 1) {
        fault_inject_reset();
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 7;                    /* band probe must read the sentinel offset */
    }

    fault_inject_reset();
    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);
    return 0;
}

/*!
 * @brief ad_testlock_whole() issues one unclamped F_GETLK over the whole fd.
 *
 * Category: targeted.  The fast-path probe must be deliberately unclamped
 * (l_start == 0, l_len == 0) so it spans the data zone and the share-mode band
 * in a single call, and report a peer's band lock as a conflict.  Uses a forked
 * peer holding a band-offset lock; skips without shim fcntl interception.
 */
int utest_testlock_whole(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    struct peer peer;
    int held;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (make_scratch(vol, "fi_whole", 100, path, sizeof(path)) != 0) {
        return 1;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR, 0666) != 0) {
        (void)unlink(path);
        return 2;
    }

    /* clear fd: one unclamped F_GETLK, reports 0 */
    fault_inject_reset();
    fi.fcntl_watch = 1;
    held = ad_testlock_whole(&ad, ADEID_DFORK);

    if (fi.getlk_calls != 1 || fi.lock_last_start != 0 || fi.lock_last_len != 0) {
        fault_inject_reset();
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 3;                    /* must be exactly one l_start=0,l_len=0 GETLK */
    }

    if (held != 0) {
        fault_inject_reset();
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 4;                    /* clear file must report 0 */
    }

    fault_inject_reset();

    /* a peer holding a band-offset lock must be seen by the whole-fd probe */
    if (peer_hold_lock(&peer, path, F_WRLCK, AD_FILELOCK_OPEN_WR, 1) != 0) {
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 5;
    }

    held = ad_testlock_whole(&ad, ADEID_DFORK);
    peer_release(&peer);
    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);

    if (held != 1) {
        return 6;                    /* unclamped probe must span the band */
    }

    return 0;
}

/*!
 * @brief ad_testlock_range() does not report this process's own band entry.
 *
 * Category: targeted (the crux of using a sibling primitive).  Plant an
 * OPEN_RD band entry owned by this process via ad_lock(), then ad_testlock_range
 * on the same offset must return 0 (kernel F_GETLK never reports our own locks),
 * while the array-scanning ad_testlock() returns 1 on the same handle.  No shim
 * needed.
 */
int utest_testlock_range_no_self_report(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    int range_ret, scan_ret;

    if (make_scratch(vol, "fi_self", 100, path, sizeof(path)) != 0) {
        return 1;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_SETSHRMD,
                0666) != 0) {
        (void)unlink(path);
        return 2;
    }

    /* plant an OPEN_RD band entry owned by this handle */
    if (ad_lock(&ad, ADEID_DFORK, ADLOCK_RD | ADLOCK_FILELOCK,
                AD_FILELOCK_OPEN_RD, 1, 0) < 0) {
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 3;
    }

    range_ret = ad_testlock_range(&ad, ADEID_DFORK, AD_FILELOCK_OPEN_RD, 1);
    scan_ret  = ad_testlock(&ad, ADEID_DFORK, AD_FILELOCK_OPEN_RD);
    ad_unlock(&ad, 0);
    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);

    if (range_ret != 0) {
        return 4;                    /* F_GETLK wrongly reported our own lock */
    }

    if (scan_ret != 1) {
        return 5;                    /* control: array scan should self-match */
    }

    return 0;
}

/*!
 * @brief ad_testlock_range()'s F_WRLCK probe sees a peer's F_RDLCK band entry.
 *
 * Category: targeted (the read-lock visibility the old detector missed).  The
 * legacy delete probe opened the fork read-only and so issued an F_RDLCK test,
 * which does not conflict with another holder's read lock — a peer read-lock (and
 * the F_RDLCK share-mode band entries) were invisible.  ad_testlock_range() always
 * probes with an explicit F_WRLCK, which conflicts with a peer's read OR write
 * lock, so it must report a peer's F_RDLCK as a conflict.  A forked peer holds an
 * F_RDLCK at a band offset; assert the range probe returns 1.  Control: the same
 * offset with no peer returns 0.  Cross-process (our own F_GETLK never reports our
 * own locks), no shim needed.
 */
int utest_testlock_range_wrlck_sees_rdlck(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    struct peer peer;
    int seen, clear;

    if (make_scratch(vol, "fi_rdlck", 100, path, sizeof(path)) != 0) {
        return 1;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR, 0666) != 0) {
        (void)unlink(path);
        return 2;
    }

    /* control: no peer -> the band offset is free */
    clear = ad_testlock_range(&ad, ADEID_DFORK, AD_FILELOCK_OPEN_RD, 1);

    if (clear != 0) {
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 3;                    /* offset must be free before the peer locks */
    }

    /* a peer holds a READ lock at the band offset */
    if (peer_hold_lock(&peer, path, F_RDLCK, AD_FILELOCK_OPEN_RD, 1) != 0) {
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 4;
    }

    seen = ad_testlock_range(&ad, ADEID_DFORK, AD_FILELOCK_OPEN_RD, 1);
    peer_release(&peer);
    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);

    if (seen != 1) {
        return 5;                    /* F_WRLCK probe must see the peer's F_RDLCK */
    }

    return 0;
}

/*!
 * @brief of_get_locks(): positional band bitmap, independent df/rf, tri-valued.
 *
 * Category: targeted.  With a peer holding a DENY_WR band lock, request a subset
 * of band bits plus the data range and assert: the held bit comes back in its own
 * position, an unrequested neighbour bit stays 0, df/rf flags are independent, and
 * the status is OF_LOCKS_OK (separate from the data).  Cross-process peer.
 */
int utest_of_get_locks_contract(const struct vol *vol)
{
    char path[MAXPATHLEN + 1];
    struct path dpath;
    struct peer peer;
    int rc, dfl = 0, rfl = 0;
    uint16_t band = 0;

    if (make_scratch(vol, "fi_contract", 100, path, sizeof(path)) != 0) {
        return 1;
    }

    if (peer_hold_lock(&peer, path, F_WRLCK, AD_FILELOCK_DENY_WR, 1) != 0) {
        (void)unlink(path);
        return 2;
    }

    seed_path(&dpath, path);
    /* request DENY_WR (held) and DENY_RD (free); no data/rf content */
    rc = of_get_locks(vol, -1, &dpath, 0, 0, 0, 0, 0, 0,
                      DENY_WR_BIT | DENY_RD_BIT, 1, &dfl, &rfl, &band);
    peer_release(&peer);
    (void)unlink(path);

    if (rc != OF_LOCKS_OK) {
        return 3;                    /* readable state must be OF_LOCKS_OK */
    }

    if (!(band & DENY_WR_BIT)) {
        return 4;                    /* the held bit must be reported... */
    }

    if (band & DENY_RD_BIT) {
        return 5;                    /* ...and an unrequested neighbour must not */
    }

    if (dfl != 0 || rfl != 0) {
        return 6;                    /* no content lock held: df/rf must be 0 */
    }

    return 0;
}

/*!
 * @brief of_get_locks(): >=2-dimension whole-fd fast path, per-bit on a hit.
 *
 * Category: targeted.  With >= 2 data-fd dimensions requested on a clear file,
 * exactly one whole-fd F_GETLK is issued and the per-bit band loop is skipped.
 * With a peer band lock present, the whole-fd probe hits and the per-bit loop then
 * runs and attributes the exact bit.  Counts F_GETLK via the shim.
 */
int utest_of_get_locks_fastpath(const struct vol *vol)
{
    char path[MAXPATHLEN + 1];
    struct path dpath;
    struct peer peer;
    int rc, dfl = 0, rfl = 0;
    uint16_t band = 0;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (make_scratch(vol, "fi_fast", 100, path, sizeof(path)) != 0) {
        return 1;
    }

    seed_path(&dpath, path);
    /* clear file, data range + all band bits (many dimensions): one whole-fd
     * GETLK, band loop skipped */
    fault_inject_reset();
    fi.fcntl_watch = 1;
    rc = of_get_locks(vol, -1, &dpath, 1, 0, 0, 0, 0, 0,
                      ALL_BAND_BITS, 1, &dfl, &rfl, &band);

    if (rc != OF_LOCKS_OK || band != 0 || dfl != 0) {
        fault_inject_reset();
        (void)unlink(path);
        return 2;
    }

    if (fi.getlk_calls != 1) {
        fault_inject_reset();
        (void)unlink(path);
        return 3;                    /* clear file must resolve in one whole-fd GETLK */
    }

    fault_inject_reset();

    /* peer holds DENY_WR: whole-fd probe hits, per-bit loop attributes the bit */
    if (peer_hold_lock(&peer, path, F_WRLCK, AD_FILELOCK_DENY_WR, 1) != 0) {
        (void)unlink(path);
        return 4;
    }

    band = 0;
    rc = of_get_locks(vol, -1, &dpath, 1, 0, 0, 0, 0, 0,
                      ALL_BAND_BITS, 1, &dfl, &rfl, &band);
    peer_release(&peer);
    (void)unlink(path);

    if (rc != OF_LOCKS_OK) {
        return 5;
    }

    if (!(band & DENY_WR_BIT)) {
        return 6;                    /* on a hit, the exact bit must be attributed */
    }

    return 0;
}

/*!
 * @brief of_get_locks(): indeterminate -> OF_LOCKS_ERROR; missing -> NOENT.
 *
 * Category: targeted (fail-closed contract).  A missing target returns
 * OF_LOCKS_NOENT (definite: no locks), distinct from an unreadable one.  A forced
 * F_GETLK hard error (shim fcntl -> EIO) must return OF_LOCKS_ERROR, never a
 * silent "no conflict".  Skips without shim fcntl interception for the error leg.
 */
int utest_of_get_locks_failclosed(const struct vol *vol)
{
    char path[MAXPATHLEN + 1];
    struct path dpath;
    int rc, dfl = 0, rfl = 0;
    uint16_t band = 0;

    /* NOENT: a name that does not exist */
    if (snprintf(path, sizeof(path), "%s/fi_absent",
                 vol->v_path) >= (int)sizeof(path)) {
        return 1;
    }

    (void)unlink(path);
    seed_path(&dpath, path);
    rc = of_get_locks(vol, -1, &dpath, 1, 0, 0, 0, 0, 0,
                      ALL_BAND_BITS, 1, &dfl, &rfl, &band);

    if (rc != OF_LOCKS_NOENT) {
        return 2;                    /* missing target must be NOENT, not ERROR/OK */
    }

    /* NOENT also for an rfork-only request (no data/band probe): the missing
     * target must not slip through as OF_LOCKS_OK. */
    seed_path(&dpath, path);
    rc = of_get_locks(vol, -1, &dpath, 0, 0, 0, 1, 0, 0,
                      0, 1, &dfl, &rfl, &band);

    if (rc != OF_LOCKS_NOENT) {
        return 5;                    /* rfork-only missing target must be NOENT */
    }

    /* ERROR: force a hard F_GETLK failure on a real file */
    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (make_scratch(vol, "fi_failclosed", 100, path, sizeof(path)) != 0) {
        return 3;
    }

    seed_path(&dpath, path);
    fault_inject_reset();
    fi.fcntl_armed = 1;
    fi.fcntl_fail_after = 0;          /* fail the next lock fcntl once */
    fi.fcntl_errno = EIO;             /* a hard error, not EACCES/EAGAIN */
    rc = of_get_locks(vol, -1, &dpath, 1, 0, 0, 0, 0, 0,
                      ALL_BAND_BITS, 1, &dfl, &rfl, &band);
    fault_inject_reset();
    (void)unlink(path);

    if (rc != OF_LOCKS_ERROR) {
        return 4;                    /* hard GETLK error must fail closed */
    }

    /* ERROR: a hard rfork-open failure (EIO, not the benign "no rfork" ENOENT)
     * must fail closed - ADFLAGS_NORF suppresses only a missing rfork. */
    if (make_scratch(vol, "fi_rf_failclosed", 100, path, sizeof(path)) != 0) {
        return 6;
    }

    seed_path(&dpath, path);
    fault_inject_reset();
    fi.open_armed = 1;
    fi.open_fail_after = 0;            /* fail the next open() once */
    fi.open_errno = EIO;             /* hard error, not ENOENT/EACCES */
    rc = of_get_locks(vol, -1, &dpath, 0, 0, 0, 1, 0, 0,
                      0, 1, &dfl, &rfl, &band);
    fault_inject_reset();
    (void)unlink(path);

    if (rc != OF_LOCKS_ERROR) {
        return 7;                    /* hard rfork-open error must fail closed */
    }

    /* Benign control (no fault injection): an existing file with NO resource fork
     * must read OK, not error - ADFLAGS_NORF must keep treating a *missing* rfork as
     * "nothing locked".  This is the no-regression guard for the NORF change. */
    if (make_scratch(vol, "fi_rf_absent", 100, path, sizeof(path)) != 0) {
        return 8;
    }

    seed_path(&dpath, path);
    rc = of_get_locks(vol, -1, &dpath, 0, 0, 0, 1, 0, 0,
                      0, 1, &dfl, &rfl, &band);
    (void)unlink(path);

    if (rc != OF_LOCKS_OK || rfl != 0) {
        return 9;                    /* absent rfork must be OK + unlocked */
    }

    return 0;
}

/*!
 * @brief deletefile()'s conflict GET through a held fd preserves the held lock.
 *
 * Category: targeted (the same-process lock-on-close repro).  Register a tracked
 * ofork holding a byte-range lock on an inode, then drive of_get_locks() the way
 * deletefile() does (reusing the held fd, opening nothing).  Assert the conflict
 * read succeeds and a post-call F_GETLK in this process still shows the held lock
 * (a transient open+close would have dropped it).  No peer / no shim needed.
 */
int utest_deletefile_quirk(struct vol *vol)
{
    char leaf[64];
    char full[MAXPATHLEN + 1];
    struct path dpath;
    struct ofork *of;
    struct stat st;
    uint16_t ofrefnum = 0;
    int rc, dfl = 0, rfl = 0;
    uint16_t band = 0;
    int held_before, held_after;
    snprintf(leaf, sizeof(leaf), "fi_quirk");

    if (make_scratch(vol, leaf, 200, full, sizeof(full)) != 0) {
        return 1;
    }

    if (stat(full, &st) != 0) {
        (void)unlink(full);
        return 2;
    }

    /* register a tracked ofork on the inode, like afp_openfork() */
    of = of_alloc(vol, curdir, leaf, leaf, &ofrefnum, ADEID_DFORK,
                  NULL, &st);

    if (of == NULL) {
        (void)unlink(full);
        return 3;
    }

    if (ad_open(of->of_ad, full, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_SETSHRMD,
                0666) != 0) {
        of_dealloc(of);
        (void)unlink(full);
        return 4;
    }

    /* the held fork takes a content byte-range lock */
    if (ad_lock(of->of_ad, ADEID_DFORK, ADLOCK_WR, 0, 100, ofrefnum) < 0) {
        ad_close(of->of_ad, ADFLAGS_DF);
        of_dealloc(of);
        (void)unlink(full);
        return 5;
    }

    /* a peer must see the held lock as a conflict BEFORE the GET (control) */
    held_before = peer_try_lock(full, F_WRLCK, 0, 100);

    if (held_before != 0) {
        ad_unlock(of->of_ad, ofrefnum);
        ad_close(of->of_ad, ADFLAGS_DF);
        of_dealloc(of);
        (void)unlink(full);
        return 6;                    /* lock not actually held -> test invalid */
    }

    /* drive the delete-time conflict GET; it must reuse of->of_ad's fd and so
     * open+close no second fd to the inode (which would drop the held lock) */
    seed_path(&dpath, full);
    rc = of_get_locks(vol, -1, &dpath, 1, 0, 0, 1, 0, 0,
                      ALL_BAND_BITS, 1, &dfl, &rfl, &band);
    /* a peer must STILL see the lock after the GET: if the GET had opened and
     * closed a transient fd to the inode, our process's lock would be gone */
    held_after = peer_try_lock(full, F_WRLCK, 0, 100);
    ad_unlock(of->of_ad, ofrefnum);
    ad_close(of->of_ad, ADFLAGS_DF);
    of_dealloc(of);
    (void)unlink(full);

    if (rc != OF_LOCKS_OK) {
        return 7;                    /* conflict read itself failed */
    }

    if (held_after != 0) {
        return 8;                    /* held lock was dropped by the conflict GET */
    }

    return 0;
}

/*!
 * @brief Negative control: demonstrate the POSIX close-drops-locks hazard is real.
 *
 * Category: targeted (the hazard utest_deletefile_quirk's cure defends against).
 * POSIX advisory locks are owned by the process, so closing ANY fd to an inode
 * drops every lock the process holds on it.  This test reproduces that hazard
 * directly: take a lock through one fd, then open and close a SECOND, transient fd
 * to the same inode, and observe (via a peer) that the lock is now gone — exactly
 * what the legacy delete-time transient open+close did to a held fork's lock.
 *
 * Without this control, utest_deletefile_quirk's "the lock survived" could pass
 * vacuously on a platform that never drops the lock in the first place.  Here, if
 * the transient close does NOT drop the lock, this platform does not exhibit the
 * quirk, so there is nothing to defend against: return TEST_SKIP (the cure is
 * trivially safe here and its positive result is not meaningful).  A reproduced
 * hazard returns 0 — the danger is real, and the cure test then proves 9B avoids
 * it.  Cross-process peer (our own F_GETLK never reports our own locks).
 */
int utest_deletefile_quirk_hazard(const struct vol *vol)
{
    char path[MAXPATHLEN + 1];
    struct flock fl = {0};
    int held_fd, transient_fd;
    int held_before, held_after;

    if (make_scratch(vol, "fi_quirk_hazard", 200, path, sizeof(path)) != 0) {
        return 1;
    }

    /* fd 1: take a write lock on [0,100) and keep it open */
    held_fd = open(path, O_RDWR);

    if (held_fd < 0) {
        (void)unlink(path);
        return 2;
    }

    fl.l_type = F_WRLCK;
    fl.l_whence = SEEK_SET;
    fl.l_start = 0;
    fl.l_len = 100;

    if (fcntl(held_fd, F_SETLK, &fl) < 0) {
        close(held_fd);
        (void)unlink(path);
        return 3;
    }

    /* a peer must see the lock as held (control on the control) */
    held_before = peer_try_lock(path, F_WRLCK, 0, 100);

    if (held_before != 0) {
        close(held_fd);
        (void)unlink(path);
        return 4;                    /* lock not actually held -> test invalid */
    }

    /* the hazard: open a SECOND fd to the same inode and close it.  Under POSIX
     * record-lock semantics this drops the lock taken on held_fd. */
    transient_fd = open(path, O_RDONLY);

    if (transient_fd < 0) {
        close(held_fd);
        (void)unlink(path);
        return 5;
    }

    close(transient_fd);
    /* did the transient close drop our lock?  Ask the peer again. */
    held_after = peer_try_lock(path, F_WRLCK, 0, 100);
    close(held_fd);
    (void)unlink(path);

    if (held_after == 0) {
        /* lock still held: this platform does NOT exhibit the quirk (e.g. OFD or
         * BSD per-fd semantics), so there is no hazard to defend against here. */
        return TEST_SKIP;
    }

    if (held_after != 1) {
        return 6;                    /* peer_try_lock error */
    }

    /* lock dropped by the transient close: the hazard is real on this platform */
    return 0;
}

/*!
 * @brief deletefile() honours the NODELETE attribute (per backend).
 *
 * Category: targeted (FU-D, the NODELETE read path).  Create a file, set
 * ATTRBIT_NODELETE, and assert deletefile(checkAttrib=1) returns AFPERR_OLOCK and
 * leaves the file; clear it and assert the delete succeeds.  Driven with the
 * volume's own backend (called once per backend from test.c).
 */
int utest_deletefile_nodelete(const struct vol *vol)
{
    struct adouble ad;
    char full[MAXPATHLEN + 1];
    char leaf[64];
    int rc;
    int dirfd;
    struct stat st;
    snprintf(leaf, sizeof(leaf), "fi_nodelete");

    if (make_scratch(vol, leaf, 0, full, sizeof(full)) != 0) {
        return 1;
    }

    /* deletefile() resolves `leaf` against `dirfd` (else the global curdir, which
     * points at whichever volume was last chdir'd into).  Pass the volume root fd
     * so the test is correct for any volume, not just the cwd one. */
    dirfd = open(vol->v_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (dirfd < 0) {
        (void)unlink(full);
        return 10;
    }

    /* set NODELETE via the metadata header */
    ad_init(&ad, vol);

    if (ad_open(&ad, full, ADFLAGS_HF | ADFLAGS_RDWR | ADFLAGS_CREATE, 0666) != 0) {
        (void)unlink(full);
        return 2;
    }

    if (ad_setattr(&ad, htons(ATTRBIT_NODELETE)) != 0) {
        ad_close(&ad, ADFLAGS_HF);
        (void)unlink(full);
        return 3;
    }

    ad_flush(&ad);
    ad_close(&ad, ADFLAGS_HF);
    /* delete must be refused while NODELETE is set */
    rc = deletefile(vol, dirfd, leaf, 1, NULL);

    if (rc != AFPERR_OLOCK) {
        close(dirfd);
        (void)unlink(full);
        return 4;                    /* NODELETE not honoured */
    }

    if (stat(full, &st) != 0) {
        close(dirfd);
        return 5;                    /* file wrongly removed despite OLOCK */
    }

    /* clear NODELETE, delete must now succeed */
    ad_init(&ad, vol);

    if (ad_open(&ad, full, ADFLAGS_HF | ADFLAGS_RDWR, 0666) != 0) {
        close(dirfd);
        (void)unlink(full);
        return 6;
    }

    if (ad_setattr(&ad, 0) != 0) {
        ad_close(&ad, ADFLAGS_HF);
        close(dirfd);
        (void)unlink(full);
        return 7;
    }

    ad_flush(&ad);
    ad_close(&ad, ADFLAGS_HF);
    rc = deletefile(vol, dirfd, leaf, 1, NULL);
    close(dirfd);

    if (rc != AFP_OK) {
        (void)unlink(full);
        return 8;                    /* delete refused after NODELETE cleared */
    }

    if (stat(full, &st) == 0) {
        (void)unlink(full);
        return 9;                    /* delete returned OK but file remains */
    }

    return 0;
}

/*!
 * @brief Two same-range read locks from two fork owners are each recorded; the
 * kernel lock survives the first release, whose range the other entry still
 * covers, and drops only on the last.
 */
int utest_shared_rlock(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    int  rc = 0;
    snprintf(path, sizeof(path), "%s/fi_shared_rlock", vol->v_path);
    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        (void)unlink(path);
        return 1;                        /* setup open failed */
    }

    /* Two read locks, same range [0,100), distinct fork owners 1 and 2: the
     * kernel merges them into one lock. */
    if (ad_lock(&ad, ADEID_DFORK, ADLOCK_RD, 0, 100, 1) < 0
            || ad_lock(&ad, ADEID_DFORK, ADLOCK_RD, 0, 100, 2) < 0) {
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 2;                        /* setup lock failed */
    }

    /* Release owner 1: owner 2's entry covers the range, kernel lock must
     * REMAIN. */
    ad_unlock(&ad, 1);

    if (peer_try_lock(path, F_WRLCK, 0, 100) != 0) {
        rc = 3;                          /* expected 0 == still held */
    }

    /* Release owner 2: no entry covers the range, kernel lock must be GONE. */
    ad_unlock(&ad, 2);

    if (!rc && peer_try_lock(path, F_WRLCK, 0, 100) != 1) {
        rc = 4;                          /* expected 1 == range now free */
    }

    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);
    return rc;                           /* 0 == pass */
}

/*!
 * @brief Overlapping read locks from two fork owners coalesce in the kernel;
 * each owner's release frees the bytes the other does not hold, leaving no
 * stranded remainder once both are gone.
 */
int utest_overlap_strand(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    int  rc = 0;
    snprintf(path, sizeof(path), "%s/fi_overlap_strand", vol->v_path);
    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        (void)unlink(path);
        return 1;                        /* setup open failed */
    }

    if (ad_lock(&ad, ADEID_DFORK, ADLOCK_RD, 0, 100, 1) < 0
            || ad_lock(&ad, ADEID_DFORK, ADLOCK_RD, 50, 100, 2) < 0) {
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 2;                        /* setup lock failed ([50,150)) */
    }

    /* Positive control: release owner 1 only; owner 2's [50,150) must survive. */
    ad_unlock(&ad, 1);

    if (peer_try_lock(path, F_WRLCK, 50, 100) != 0) {
        rc = 3;                          /* expected 0 == [50,150) still held */
    }

    /* Release owner 2 (last): owner 1's release freed [0,50); the rest of
     * [0,150) must be gone - no stranded remainder. */
    ad_unlock(&ad, 2);

    if (!rc && peer_try_lock(path, F_WRLCK, 0, 150) != 1) {
        rc = 4;                          /* expected 1 == all of [0,150) free */
    }

    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);
    return rc;                           /* 0 == pass */
}

/*!
 * @brief A failed F_UNLCK of a departing lock's range is logged by the
 * uncovered-stretch walk and the entry still dropped, not silently swallowed.
 */
int utest_freelock_unlck_fail_logs(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    char logf[MAXPATHLEN + 1];
    int  rc = 0;
    FILE *lf;
    char buf[4096];
    int  found = 0;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    snprintf(path, sizeof(path), "%s/fi_unlck_fail", vol->v_path);
    snprintf(logf, sizeof(logf), "%s/fi_unlck_fail.log", vol->v_path);
    fault_inject_reset();
    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR | ADFLAGS_CREATE,
                0666) != 0) {
        (void)unlink(path);
        return 1;                        /* setup open failed */
    }

    /* Place a data-zone read lock (fork owner id 1). */
    if (ad_lock(&ad, ADEID_DFORK, ADLOCK_RD, 0, 100, 1) < 0) {
        ad_close(&ad, ADFLAGS_DF);
        (void)unlink(path);
        return 2;                        /* setup lock failed */
    }

    /* Route logs to a temp file so the log_error is observable. */
    setuplog("default:error", logf, true);
    /* Arm the NEXT fcntl (the ADLOCK_CLR path issues no fcntl before the F_UNLCK,
     * so the armed failure lands exactly on the release walk's one stretch). */
    fi.fcntl_armed = 1;
    fi.fcntl_fail_after = 0;             /* fail the very next fcntl, once */
    fi.fcntl_errno = ENOLCK;
    fi.fcntl_watch = 1;
    ad_unlock(&ad, 1);
    fi.fcntl_armed = 0;
    fi.fcntl_watch = 0;

    /* (a) the release attempted the F_UNLCK ... */
    if (fi.lock_last_type != F_UNLCK) {
        rc = 3;
    }

    /* (b) ... and dropped the array entry anyway (log-drop-continue). */
    if (ad.ad_data_fork.adf_lockcount != 0) {
        rc = rc ? rc : 4;
    }

    /* (c) the kernel lock stranded: a peer still conflicts on [0,100). */
    if (peer_try_lock(path, F_WRLCK, 0, 100) != 0) {
        rc = rc ? rc : 5;               /* expected 0 == conflict (held) */
    }

    /* (d) the failure was logged, not silent. */
    lf = fopen(logf, "r");

    if (lf) {
        while (fgets(buf, sizeof(buf), lf)) {
            if (strstr(buf, "adf_lock_gaps") && strstr(buf, "F_UNLCK")) {
                found = 1;
                break;
            }
        }

        fclose(lf);
    }

    if (!found) {
        rc = rc ? rc : 6;
    }

    /* Restore the harness logging and clean up. */
    setuplog("default:note", "/dev/stderr", true);
    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);
    (void)unlink(logf);
    return rc;                           /* 0 == pass */
}

/*!
 * @brief fork_setmode_deny() maps each access mode to the right F_SHARE deny bits.
 * The pre-fix expression mis-parsed via operator precedence, collapsing every
 * input to the deny-write bit or 0.
 */
int utest_fork_setmode_fdeny(const struct vol *vol)
{
    const int RD = 1, WR = 2, NO = 0;   /* sentinel deny bits (illumos values) */
    int rc = 0;
    (void)vol;                          /* pure expression test, no volume I/O */

    if (fork_setmode_deny(0, RD, WR, NO) != NO) {
        rc = 1;                          /* no deny -> NODNY */
    }

    if (fork_setmode_deny(OPENACC_DRD, RD, WR, NO) != RD) {
        rc = rc ? rc : 2;                /* deny-read only -> RDDNY */
    }

    if (fork_setmode_deny(OPENACC_DWR, RD, WR, NO) != WR) {
        rc = rc ? rc : 3;                /* deny-write only -> WRDNY */
    }

    if (fork_setmode_deny(OPENACC_DRD | OPENACC_DWR, RD, WR, NO) != (RD | WR)) {
        rc = rc ? rc : 4;                /* deny-both -> RDDNY | WRDNY */
    }

    return rc;                           /* 0 == pass */
}

/*!
 * @brief of_alloc()/of_dealloc() free-slot FIFO contract.
 *
 * Public API only (of_alloc/of_dealloc/of_find): refnum == slot and never 0;
 * of_find() round-trips a live refnum and rejects a closed one; a freed slot
 * waits behind all other free slots before reuse (FIFO, not LIFO).
 */
int utest_of_alloc_fifo(struct vol *vol)
{
    enum { N = 8 };
    struct ofork *of[N] = {0};
    uint16_t refnum[N] = {0};
    char leaf[32], full[MAXPATHLEN + 1];
    struct stat st;
    int i, rc = 0;

    for (i = 0; i < N; i++) {
        snprintf(leaf, sizeof(leaf), "fi_fifo_%d", i);

        if (make_scratch(vol, leaf, 0, full, sizeof(full)) != 0) {
            rc = 10 + i;
            goto out;
        }

        if (stat(full, &st) != 0) {
            rc = 20 + i;
            goto out;
        }

        of[i] = of_alloc(vol, curdir, leaf, leaf, &refnum[i], ADEID_DFORK,
                         NULL, &st);

        if (of[i] == NULL) {
            rc = 30 + i;
            goto out;
        }

        if (refnum[i] == 0 || of[i]->of_refnum != refnum[i]) {
            rc = 40 + i;
            goto out;
        }

        if (of_find(refnum[i]) != of[i]) {
            rc = 50 + i;
            goto out;
        }
    }

    uint16_t freed0 = refnum[0], freed1 = refnum[1];
    of_dealloc(of[0]);
    of[0] = NULL;
    of_dealloc(of[1]);
    of[1] = NULL;

    /* of_find() rejects closed refnums. */
    if (of_find(freed0) != NULL || of_find(freed1) != NULL) {
        rc = 60;
        goto out;
    }

    /* Next alloc pops the front: a fresh slot if the table has headroom, else
     * freed0 (first freed) if it is exhausted.  Either is correct FIFO order;
     * only freed1 coming back first would be wrong (LIFO).  Asserting "!= freed1"
     * holds for any nforks, so it can't false-fail on a small fork table. */
    snprintf(leaf, sizeof(leaf), "fi_fifo_r0");

    if (make_scratch(vol, leaf, 0, full, sizeof(full)) != 0
            || stat(full, &st) != 0) {
        rc = 70;
        goto out;
    }

    of[0] = of_alloc(vol, curdir, leaf, leaf, &refnum[0], ADEID_DFORK, NULL,
                     &st);

    if (of[0] == NULL) {
        rc = 71;
        goto out;
    }

    if (refnum[0] == freed1) {
        rc = 72;
        goto out;
    }

out:

    for (i = 0; i < N; i++) {
        if (of[i]) {
            of_dealloc(of[i]);
        }
    }

    for (i = 0; i < N; i++) {
        snprintf(full, sizeof(full), "%s/fi_fifo_%d", vol->v_path, i);
        (void)unlink(full);
    }

    snprintf(full, sizeof(full), "%s/fi_fifo_r0", vol->v_path);
    (void)unlink(full);
    return rc;
}

/*!
 * @brief of_breakdown() counts the live forks by fork and access mode.
 *
 * Pins the exact format the usage and close-sweep log lines carry, the
 * empty table, and truncation into a short buffer.
 */
int utest_of_breakdown(struct vol *vol)
{
    enum { N = 5 };
    static const int eid[N] = {
        ADEID_DFORK, ADEID_DFORK, ADEID_DFORK, ADEID_RFORK, ADEID_DFORK
    };
    static const int mode[N] = {
        AFPFORK_ACCRD, AFPFORK_ACCRD, AFPFORK_ACCRD | AFPFORK_ACCWR,
        AFPFORK_ACCWR, 0
    };
    struct ofork *of[N] = {0};
    uint16_t refnum;
    char leaf[32], full[MAXPATHLEN + 1], buf[128], small[8];
    struct stat st;
    int i, rc = 0;

    /* the expected string counts this test's forks only */
    if (of_breakdown(buf, sizeof(buf))[0] != '\0') {
        rc = 1;
        goto out;
    }

    for (i = 0; i < N; i++) {
        snprintf(leaf, sizeof(leaf), "fi_mix_%d", i);

        if (make_scratch(vol, leaf, 0, full, sizeof(full)) != 0
                || stat(full, &st) != 0) {
            rc = 10 + i;
            goto out;
        }

        of[i] = of_alloc(vol, curdir, leaf, leaf, &refnum, eid[i], NULL, &st);

        if (of[i] == NULL) {
            rc = 20 + i;
            goto out;
        }

        of[i]->of_flags |= mode[i];
    }

    if (strcmp(of_breakdown(buf, sizeof(buf)),
               "data none 1, data rd 2, data rw 1, rsrc wr 1") != 0) {
        rc = 30;
        goto out;
    }

    if (strlen(of_breakdown(small, sizeof(small))) >= sizeof(small)) {
        rc = 40;
        goto out;
    }

out:

    for (i = 0; i < N; i++) {
        if (of[i]) {
            of_dealloc(of[i]);
        }
    }

    if (rc == 0 && of_breakdown(buf, sizeof(buf))[0] != '\0') {
        rc = 50;
    }

    for (i = 0; i < N; i++) {
        snprintf(full, sizeof(full), "%s/fi_mix_%d", vol->v_path, i);
        (void)unlink(full);
    }

    return rc;
}

/*!
 * @brief A temporary lock of zero length reaches the end of the file and
 *        meets every recorded range of another fork
 *
 * @returns 0, 1 when the whole-file lock was granted over the held range,
 *          3 when it was refused with an errno other than EACCES, 2 when the
 *          fixture failed
 */
int utest_tmplock_whole_file_meets_every_lock(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    int ret;

    if (make_scratch(vol, "fi_whole_meets", 400, path, sizeof(path)) != 0) {
        return 2;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR, 0666) != 0) {
        (void)unlink(path);
        return 2;
    }

    /* fork 1 holds [400, 500), past the file's 400 bytes; fork 2 asks for the
     * whole file, which reaches past the end of the file */
    if (ad_lock(&ad, ADEID_DFORK, ADLOCK_WR, 400, 100, 1) != 0) {
        ret = 2;
    } else if (ad_tmplock(&ad, ADEID_DFORK, ADLOCK_WR, 0, 0, 2) == 0) {
        (void)ad_tmplock(&ad, ADEID_DFORK, ADLOCK_CLR, 0, 0, 2);
        ret = 1;
    } else if (errno != EACCES) {
        fprintf(stderr, "whole-file lock: refused with errno %d\n", errno);
        ret = 3;
    } else {
        ret = 0;
    }

    ad_unlock(&ad, 1);
    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);
    return ret;
}

/*!
 * @brief A fork's read lock overlapping another fork's is released as far as
 *        the other fork's lock does not reach when the fork leaves
 *
 * @returns 0, 1 when the departed fork's own bytes stay locked or the staying
 *          fork's bytes are freed, 2 when the fixture failed
 */
int utest_departing_fork_frees_its_own_bytes(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    /* fork 2's own bytes are free; the shared bytes and fork 1's stay held */
    static const struct range_probe probes[3] = {
        { F_WRLCK, 100, 50, 1 }, { F_WRLCK, 50, 50, 0 },
        { F_WRLCK, 0, 50, 0 },
    };
    int bad = -1;
    int seen = -1;
    int ret;

    if (make_scratch(vol, "fi_depart", 400, path, sizeof(path)) != 0) {
        return 2;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR, 0666) != 0) {
        (void)unlink(path);
        return 2;
    }

    /* fork 1 holds [0, 100) and fork 2 [50, 150), both read locks; fork 2
     * leaves while fork 1 stays */
    ret = (ad_lock(&ad, ADEID_DFORK, ADLOCK_RD, 0, 100, 1) != 0
           || ad_lock(&ad, ADEID_DFORK, ADLOCK_RD, 50, 100, 2) != 0) ? 2 : 0;
    ad_unlock(&ad, 2);

    if (ret == 0) {
        bad = probe_ranges(path, probes, 3, &seen);
        ret = bad == -2 ? 2 : (bad == -1 ? 0 : 1);
    }

    if (ret == 1) {
        fprintf(stderr, "departing fork: probe %d saw %d\n", bad, seen);
    }

    ad_unlock(&ad, 1);
    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);
    return ret;
}

/*!
 * @brief A read lock running up to a band slot another fork holds frees its
 *        own bytes when its fork leaves and leaves the slot to the other fork
 *
 * @returns 0, 1 when the departed fork's bytes stay locked, the slot is freed
 *          with them, or the slot stays locked after its fork left, 2 when the
 *          fixture failed
 */
int utest_band_slot_overlap_released_per_fork(const struct vol *vol)
{
    struct adouble ad;
    char path[MAXPATHLEN + 1];
    const off_t slot = (off_t)AD_FILELOCK_OPEN_RD;
    /* every byte fork 2 held is free while fork 1 keeps the slot, which goes
     * with fork 1 */
    static const struct range_probe before[2] = {
        { F_WRLCK, 0, (off_t)AD_FILELOCK_OPEN_RD, 1 },
        { F_WRLCK, (off_t)AD_FILELOCK_OPEN_RD, 1, 0 },
    };
    static const struct range_probe after[1] = {
        { F_WRLCK, (off_t)AD_FILELOCK_OPEN_RD, 1, 1 },
    };
    int bad = -1;
    int bad_after = -1;
    int seen = -1;
    int ret;

    if (make_scratch(vol, "fi_band_slot", 400, path, sizeof(path)) != 0) {
        return 2;
    }

    ad_init(&ad, vol);

    if (ad_open(&ad, path, ADFLAGS_DF | ADFLAGS_RDWR, 0666) != 0) {
        (void)unlink(path);
        return 2;
    }

    /* fork 1 holds the open-for-read slot; fork 2's read lock runs from byte
     * zero up to that slot */
    ret = (ad_lock(&ad, ADEID_DFORK, ADLOCK_RD | ADLOCK_FILELOCK, slot, 1, 1)
           || ad_lock(&ad, ADEID_DFORK, ADLOCK_RD, 0, slot + 1, 2)) ? 2 : 0;
    /* fork 2 leaves: its bytes go, the slot stays with fork 1 */
    ad_unlock(&ad, 2);

    if (ret == 0) {
        bad = probe_ranges(path, before, 2, &seen);
    }

    ad_unlock(&ad, 1);

    if (ret == 0) {
        if (bad == -1) {
            bad_after = probe_ranges(path, after, 1, &seen);
        }

        ret = bad == -2 || bad_after == -2 ? 2
              : (bad == -1 && bad_after == -1 ? 0 : 1);
    }

    if (ret == 1) {
        fprintf(stderr, "band slot: probe %d, after %d, saw %d\n", bad,
                bad_after, seen);
    }

    ad_close(&ad, ADFLAGS_DF);
    (void)unlink(path);
    return ret;
}
