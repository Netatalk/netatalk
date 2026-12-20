/*
 * Copyright (C) 2010 Frank Lahm <franklahm@gmail.com>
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
 * @brief afpdtest's driver and its afpd component tests
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(HAVE_PR_SET_NO_NEW_PRIVS) || defined(HAVE_LINUX_CAPABILITY_H) \
    || defined(HAVE_PR_SET_PDEATHSIG)
#include <sys/prctl.h>
#endif
#ifdef HAVE_LINUX_CAPABILITY_H
#include <linux/securebits.h>
#endif
#if defined(HAVE_PROC_NO_NEW_PRIVS_CTL) || defined(HAVE_PROC_TRACE_CTL) \
    || defined(HAVE_PROC_PDEATHSIG_CTL)
#include <sys/procctl.h>
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atalk/adouble.h>
#include <atalk/cnid.h>
#include <atalk/directory.h>
#include <atalk/dsi.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/netatalk_conf.h>
#include <atalk/queue.h>
#include <atalk/server_ipc.h>
#include <atalk/sl_names.h>
#include <atalk/uam.h>
#include <atalk/unicode.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#ifdef WITH_SPOTLIGHT
#include <talloc.h>

#include <atalk/dalloc.h>
#include <atalk/spotlight.h>

#include "etc/spotlight/spotlight_private.h"
#endif

#include "afp_config.h"
#include "afpfunc_helpers.h"
#include "afprun.h"
#include "auth.h"
#include "desktop.h"
#include "dircache.h"
#include "directory.h"
#include "faultinject.h"
#include "file.h"
#include "filedir.h"
#include "fork.h"
#include "hash.h"
#include "peer_lock.h"
#include "subtests.h"
#include "subtests_cnid.h"
#include "subtests_conf.h"
#include "subtests_dircache.h"
#include "subtests_enumerate.h"
#include "subtests_extattr.h"
#include "subtests_icons.h"
#include "subtests_lock.h"
#include "subtests_offcnt.h"
#include "subtests_pfd.h"
#include "subtests_recvfile.h"
#include "subtests_request.h"
#include "subtests_sendfile.h"
#include "subtests_veto.h"
#include "subtests_volpolls.h"
#ifndef NO_DDP
#include "subtests_atp.h"
#endif /* NO_DDP */
#include "switch.h"
#include "test.h"
#include "test_capabilities.h"
#include "volume.h"

unsigned char nologin = 0;
static AFPObj obj, aspobj;
/* args[2] is filled with an absolute path to test.conf at startup: opening a
 * second volume triggers a load_afp_conf_vols() config reload, and by then afpd has
 * fchdir()'d into a volume, so a relative "test.conf" would no longer resolve. */
static char  confpath[MAXPATHLEN + 1];
static char *args[] = {"test", "-F", confpath};
int test_output_tap = 0;
int test_case_num = 0;
FILE *test_report_stream = NULL;

static int utest_decompose_reserves_terminator(void)
{
    ucs2_t input[] = {0x01d5}; /* U with diaeresis and macron */
    ucs2_t exact_fit[] = {0xa5a5, 0xa5a5, 0xa5a5};
    ucs2_t sufficient[4] = {0, 0, 0, 0};
    ucs2_t surrogate_input[] = {0xd800, 0xdc00};
    ucs2_t surrogate_exact_fit[] = {0xa5a5, 0xa5a5};
    ucs2_t surrogate_sufficient[3] = {0, 0, 0};
    size_t outlen;
    int saved_errno = errno;
    int result = -1;
    outlen = sizeof(exact_fit);
    errno = 0;

    if (decompose_w(input, sizeof(input), exact_fit, &outlen)
            != (size_t) -1
            || errno != E2BIG
            || exact_fit[0] != 0xa5a5
            || exact_fit[1] != 0xa5a5
            || exact_fit[2] != 0xa5a5) {
        goto done;
    }

    outlen = sizeof(sufficient);

    if (decompose_w(input, sizeof(input), sufficient, &outlen) != 6
            || sufficient[0] != 0x0055
            || sufficient[1] != 0x0308
            || sufficient[2] != 0x0304
            || sufficient[3] != 0) {
        goto done;
    }

    outlen = sizeof(surrogate_exact_fit);
    errno = 0;

    if (decompose_w(surrogate_input, sizeof(surrogate_input),
                    surrogate_exact_fit, &outlen) != (size_t) -1
            || errno != E2BIG
            || surrogate_exact_fit[0] != 0xa5a5
            || surrogate_exact_fit[1] != 0xa5a5) {
        goto done;
    }

    outlen = sizeof(surrogate_sufficient);

    if (decompose_w(surrogate_input, sizeof(surrogate_input),
                    surrogate_sufficient, &outlen) != 4
            || surrogate_sufficient[0] != 0xd800
            || surrogate_sufficient[1] != 0xdc00
            || surrogate_sufficient[2] != 0) {
        goto done;
    }

    result = 0;
done:
    errno = saved_errno;
    return result;
}

struct guarded_adouble {
    struct adouble ad;
    uint8_t guard[AD_DATASZ_MAX];
};

static int utest_fork_range_rejects_wrapped_read(void)
{
    if (fork_range_within(1, (off_t)INT64_MAX, 1024)) {
        return 1;
    }

    if (!fork_range_within(1, 1023, 1024)) {
        return 2;
    }

    if (fork_range_within(1, 1024, 1024)
            || fork_range_within(1024, 1, 1024)
            || fork_range_within(-1, 1, 1024)
            || fork_range_within(0, -1, 1024)) {
        return 3;
    }

    return 0;
}

/*! A reply a session owes a request: its frame's command, id and code, and
 *  the len bytes of data at data it carries, at most 16 */
struct dsp_reply {
    uint8_t command;
    uint16_t reqid;
    int code;
    const void *data;
    uint32_t len;
};

/*! @brief Tell whether head is the header of the reply in want */
static bool dsp_head_is_reply(const uint8_t *head, const struct dsp_reply *want)
{
    uint8_t expect[DSI_BLOCKSIZ];
    dsi_test_header(expect, want->command, want->reqid, (uint32_t)want->code,
                    want->len);
    expect[0] = DSIFL_REPLY;
    return memcmp(head, expect, sizeof(expect)) == 0;
}

/*!
 * @brief Tell whether the next reply on peer is the one in want
 */
static bool dsp_reply_is(int peer, const struct dsp_reply *want)
{
    uint8_t got[DSI_BLOCKSIZ + 16];
    const size_t len = DSI_BLOCKSIZ + want->len;
    return len <= sizeof(got)
           && readt(peer, got, len, 1, 10) == (ssize_t)len
           && dsp_head_is_reply(got, want)
           && (want->len == 0
               || memcmp(got + DSI_BLOCKSIZ, want->data, want->len) == 0);
}

/*! @brief Tell whether the session ends the stream on peer with no more data */
static bool dsp_ends(int peer)
{
    char byte;
    return readt(peer, &byte, 1, 1, 10) == 0;
}

/*!
 * @brief Send len bytes of frames to a session process and tell whether it
 *        gives the n replies in want, in order, and then ends the stream
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int dsp_serve(const uint8_t *frames, size_t len,
                     const struct dsp_reply *want, int n)
{
    int peer = -1;
    pid_t pid = dsi_test_serve(&obj, &peer);
    int ret = -1;
    int i = 0;

    if (pid == -1) {
        return dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    }

    if (write(peer, frames, len) == (ssize_t)len
            && shutdown(peer, SHUT_WR) == 0) {
        while (i < n && dsp_reply_is(peer, &want[i])) {
            i++;
        }

        if (i == n && dsp_ends(peer)) {
            ret = 0;
        }
    }

    return dsi_test_reap(pid, peer) == 0 ? ret : -1;
}

/*!
 * @brief A write command in a DSICommand frame, which carries no payload, is
 *        refused, with AFPERR_PARAM when a handler serves it and AFPERR_NOOP
 *        when none does, and the requests after it are served
 */
static int utest_dsi_write_command_refused_in_command_frame(void)
{
    static uint8_t frames[3 * (DSI_BLOCKSIZ + 20) + DSI_BLOCKSIZ + 1];
    static const uint8_t command[] = { AFP_WRITE, AFP_WRITE_EXT, AFP_ADDICON };
    static const struct dsp_reply want[] = {
        { DSIFUNC_CMD, 1, AFPERR_PARAM }, { DSIFUNC_CMD, 2, AFPERR_PARAM },
        { DSIFUNC_CMD, 3, AFPERR_NOOP }, { DSIFUNC_CMD, 4, AFPERR_NOOP },
    };
    AFPCmd addicon = postauth_switch[AFP_ADDICON];
    size_t len = 0;
    int ret;

    /* the three with a 20-byte block of zeros, FPAddIcon with no handler
     * in the session's table, then a command no handler serves */
    for (int i = 0; i < 3; i++) {
        len += dsi_test_frame(frames + len, DSIFUNC_CMD, (uint16_t)(i + 1), 0,
                              20, command[i]);
    }

    len += dsi_test_frame(frames + len, DSIFUNC_CMD, 4, 0, 1, 0xff);
    postauth_switch[AFP_ADDICON] = NULL;
    ret = dsp_serve(frames, len, want, 4);
    postauth_switch[AFP_ADDICON] = addicon;
    return ret;
}

/*!
 * @brief A DSIWrite frame whose command takes no payload, or that no handler
 *        serves, is refused and its payload drained, so the next request
 *        parses
 */
static int utest_dsi_write_frame_drained(void)
{
    static uint8_t frames[2 * (DSI_BLOCKSIZ + DSI_WROFF_FPWRITE + 8192)
                          + DSI_BLOCKSIZ + 1];
    static const struct dsp_reply want[] = {
        { DSIFUNC_WRITE, 1, AFPERR_NOOP }, { DSIFUNC_WRITE, 2, AFPERR_PARAM },
        { DSIFUNC_CMD, 3, AFPERR_NOOP },
    };
    size_t len;
    /* a command no handler serves, then FPGetSrvrParms, each with 8 KiB of
     * zeros, past the session's 8 KiB read-ahead, that a parse of the next
     * frame would take for a header */
    len = dsi_test_frame(frames, DSIFUNC_WRITE, 1, DSI_WROFF_FPWRITE,
                         DSI_WROFF_FPWRITE + 8192, 0xff);
    len += dsi_test_frame(frames + len, DSIFUNC_WRITE, 2, DSI_WROFF_FPWRITE,
                          DSI_WROFF_FPWRITE + 8192, AFP_GETSRVPARAM);
    len += dsi_test_frame(frames + len, DSIFUNC_CMD, 3, 0, 1, 0xff);
    return dsp_serve(frames, len, want, 3);
}

/*!
 * @brief A DSI command the session does not serve has its payload read with
 *        its header, so the request after it parses
 */
static int utest_dsi_spurious_command_drains_nothing(void)
{
    static uint8_t frames[DSI_BLOCKSIZ + 6 + DSI_BLOCKSIZ + 1];
    static const struct dsp_reply want[] = {
        { DSIFUNC_CMD, 2, AFPERR_NOOP },
    };
    size_t len;
    /* a DSIOpenSession inside the session with a 6-byte block of zeros,
     * then a command no handler serves */
    len = dsi_test_frame(frames, DSIFUNC_OPEN, 1, 0, 6, 0);
    len += dsi_test_frame(frames + len, DSIFUNC_CMD, 2, 0, 1, 0xff);
    return dsp_serve(frames, len, want, 1);
}

/*!
 * @brief A DSIWrite that a session with an expired password refuses has its
 *        payload drained, so the next request parses
 */
static int utest_dsi_write_refused_pwdexpired_drained(void)
{
    static uint8_t frames[DSI_BLOCKSIZ + DSI_WROFF_FPWRITE + 8192
                          + DSI_BLOCKSIZ + 1];
    static const struct dsp_reply want[] = {
        { DSIFUNC_WRITE, 1, AFPERR_PWDEXPR }, { DSIFUNC_CMD, 2, AFPERR_NOOP },
    };
    AFPCmd handler = postauth_switch[AFP_WRITE];
    size_t len;
    int ret;
    /* FPWrite with 8 KiB of zeros, past the session's read-ahead, refused
     * as after a login with an expired password, then a command no handler
     * serves */
    len = dsi_test_frame(frames, DSIFUNC_WRITE, 1, DSI_WROFF_FPWRITE,
                         DSI_WROFF_FPWRITE + 8192, AFP_WRITE);
    len += dsi_test_frame(frames + len, DSIFUNC_CMD, 2, 0, 1, 0xff);
    postauth_switch[AFP_WRITE] = afp_errpwdexpired;
    ret = dsp_serve(frames, len, want, 2);
    postauth_switch[AFP_WRITE] = handler;
    return ret;
}

/* the bytes of the file dsp_replay, the most a dsp_reply compares */
#define DSP_REPLAY_LEN 16
static const char dsp_replay_data[DSP_REPLAY_LEN] = "0123456789abcde";

/*!
 * @brief Build in frame an FPReadExt, request ID id, of count bytes from the
 *        start of the fork refnum
 *
 * @returns the frame's length
 */
static size_t dsp_read_frame(uint8_t *frame, uint16_t id, uint16_t refnum,
                             uint64_t count)
{
    const uint64_t n = hton64(count);
    const size_t len = dsi_test_frame(frame, DSIFUNC_CMD, id, 0, 20,
                                      AFP_READ_EXT);
    /* refnum travels raw, as afp_openfork() returns it; the offset stays 0 */
    memcpy(frame + DSI_BLOCKSIZ + 2, &refnum, sizeof(refnum));
    memcpy(frame + DSI_BLOCKSIZ + 12, &n, sizeof(n));
    return len;
}

/*!
 * @brief Create the file dsp_replay with the bytes of dsp_replay_data and
 *        open its data fork for reading
 *
 * @returns 0 with the fork in refnum, or -1
 */
static int dsp_replay_fork(const struct vol *vol, uint16_t *refnum)
{
    char path[MAXPATHLEN + 1];
    snprintf(path, sizeof(path), "%s/dsp_replay", vol->v_path);
    return createfile(&obj, vol->v_vid, DIRDID_ROOT, "dsp_replay") == AFP_OK
           && write_disk_file(path, dsp_replay_data, DSP_REPLAY_LEN) == 0
           && openfork(&obj, vol->v_vid, DIRDID_ROOT, "dsp_replay",
                       OPENFORK_DATA, OPENACC_RD, refnum) == AFP_OK ? 0 : -1;
}

/*!
 * @brief The replay of an FPReadExt, its request ID and command again, reads
 *        again, as the replay cache holds no read data
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_replayed_read_reads_again(struct vol *vol)
{
    static const struct dsp_reply want[] = {
        { DSIFUNC_CMD, 1, AFP_OK, dsp_replay_data, DSP_REPLAY_LEN },
        { DSIFUNC_CMD, 1, AFP_OK, dsp_replay_data, DSP_REPLAY_LEN },
    };
    uint8_t frames[2 * (DSI_BLOCKSIZ + 20)];
    uint16_t refnum;
    size_t len;
    int ret = -1;

    if (dsp_replay_fork(vol, &refnum) == 0) {
        len = dsp_read_frame(frames, 1, refnum, DSP_REPLAY_LEN);
        len += dsp_read_frame(frames + len, 1, refnum, DSP_REPLAY_LEN);
        ret = dsp_serve(frames, len, want, 2);
        closefork(&obj, refnum);
    }

    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_replay");
    return ret;
}

/*!
 * @brief The replay of a refused FPCloseVol after an FPReadExt gets the
 *        refusal alone, with no bytes of the read's reply
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_replayed_refusal_carries_no_data(struct vol *vol)
{
    static const struct dsp_reply want[] = {
        { DSIFUNC_CMD, 1, AFPERR_PARAM, NULL, 0 },
        { DSIFUNC_CMD, 2, AFP_OK, dsp_replay_data, DSP_REPLAY_LEN },
        { DSIFUNC_CMD, 1, AFPERR_PARAM, NULL, 0 },
    };
    uint8_t frames[DSI_BLOCKSIZ + 20 + 2 * (DSI_BLOCKSIZ + 4)];
    uint16_t refnum;
    size_t len;
    int ret = -1;

    if (dsp_replay_fork(vol, &refnum) == 0) {
        /* no volume has the ID 0 */
        len = dsi_test_frame(frames, DSIFUNC_CMD, 1, 0, 4, AFP_CLOSEVOL);
        len += dsp_read_frame(frames + len, 2, refnum, DSP_REPLAY_LEN);
        len += dsi_test_frame(frames + len, DSIFUNC_CMD, 1, 0, 4,
                              AFP_CLOSEVOL);
        ret = dsp_serve(frames, len, want, 3);
        closefork(&obj, refnum);
    }

    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_replay");
    return ret;
}

/*!
 * @brief A streamed FPReadExt takes its replay cache slot: the refusal an
 *        earlier FPReadExt left there, under request ID 1, does not answer a
 *        later FPReadExt that reuses the ID after one with ID 129 streamed
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_streamed_read_takes_replay_slot(struct vol *vol)
{
    static const struct dsp_reply want[] = {
        { DSIFUNC_CMD, 1, AFPERR_PARAM, NULL, 0 },
        { DSIFUNC_CMD, 129, AFP_OK, dsp_replay_data, DSP_REPLAY_LEN },
        { DSIFUNC_CMD, 1, AFP_OK, dsp_replay_data, DSP_REPLAY_LEN },
    };
    uint8_t frames[3 * (DSI_BLOCKSIZ + 20)];
    uint16_t refnum;
    size_t len;
    int ret = -1;

    if (dsp_replay_fork(vol, &refnum) == 0) {
        /* no fork has the reference number 0; ID 129 shares slot 1 */
        len = dsp_read_frame(frames, 1, 0, DSP_REPLAY_LEN);
        len += dsp_read_frame(frames + len, 129, refnum, DSP_REPLAY_LEN);
        len += dsp_read_frame(frames + len, 1, refnum, DSP_REPLAY_LEN);
        ret = dsp_serve(frames, len, want, 3);
        closefork(&obj, refnum);
    }

    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_replay");
    return ret;
}

/* an FPWrite's payload, and the part of its frame sent before a pause */
#define DSP_PAYLOAD (64 * 1024)
#define DSP_HEAD (DSI_BLOCKSIZ + DSI_WROFF_FPWRITE + 4096)

/*!
 * @brief dsi_test_serve_as() for a session of uid with ipc_fd that times a
 *        silent client out after one tickle of seconds, recvfile on as asked;
 *        the harness's fork refnum, of which the session holds its own copy,
 *        is closed
 *
 * @returns the session's pid, or -1 with errno set
 */
static pid_t dsp_fork_session(uid_t uid, int ipc_fd, int seconds,
                              bool recvfile, uint16_t refnum, int *peer)
{
    struct afp_options options = obj.options;
    pid_t pid;
    int err;
    obj.options.timeout = 1;
    obj.options.tickleval = seconds;

    if (recvfile) {
        obj.options.flags |= OPTION_RECVFILE;
    }

    pid = dsi_test_serve_as(&obj, uid, ipc_fd, 0, peer);
    err = errno;
    obj.options = options;
    closefork(&obj, refnum);
    errno = err;
    return pid;
}

/*!
 * @brief A session process of uid with ipc_fd as dsi_test_serve_as() starts
 *        it, recvfile on as asked, that times a silent client out after one
 *        tickle of seconds, and in frame an FPWrite of DSP_PAYLOAD zeros to
 *        the data fork of the new file dsp_write
 *
 * @returns the session's pid, or -1 with errno set
 */
static pid_t dsp_write_session(struct vol *vol, uid_t uid, int ipc_fd,
                               int seconds, bool recvfile, uint8_t *frame,
                               int *peer)
{
    uint32_t count = htonl(DSP_PAYLOAD);
    uint16_t refnum;

    if (createfile(&obj, vol->v_vid, DIRDID_ROOT, "dsp_write") != AFP_OK
            || openfork(&obj, vol->v_vid, DIRDID_ROOT, "dsp_write",
                        OPENFORK_DATA, OPENACC_RD | OPENACC_WR, &refnum)
            != AFP_OK) {
        errno = EIO;
        return -1;
    }

    dsi_test_frame(frame, DSIFUNC_WRITE, 1, DSI_WROFF_FPWRITE,
                   DSI_WROFF_FPWRITE + DSP_PAYLOAD, AFP_WRITE);
    /* refnum travels raw, as afp_openfork() returns it */
    memcpy(frame + DSI_BLOCKSIZ + 2, &refnum, sizeof(refnum));
    memcpy(frame + DSI_BLOCKSIZ + 8, &count, sizeof(count));
    return dsp_fork_session(uid, ipc_fd, seconds, recvfile, refnum, peer);
}

/*!
 * @brief Wait up to ten seconds until the session wrote len bytes to
 *        dsp_write, so it has read that much of the payload
 */
static bool dsp_written(const struct vol *vol, off_t len)
{
    struct timespec tick = { .tv_nsec = 10 * 1000 * 1000 };
    char path[MAXPATHLEN + 1];
    struct stat st;
    snprintf(path, sizeof(path), "%s/dsp_write", vol->v_path);

    for (int i = 0; i < 1000; i++) {
        if (stat(path, &st) == 0 && st.st_size >= len) {
            return true;
        }

        nanosleep(&tick, NULL);
    }

    return false;
}

/*!
 * @brief Tell whether the session ends the stream on peer within ten
 *        seconds, whatever data comes first
 */
static bool dsp_drains(int peer)
{
    struct pollfd pfd = { .fd = peer, .events = POLLIN };
    uint8_t buf[256];
    ssize_t n = -1;

    while (poll(&pfd, 1, 10000) == 1
            && (n = recv(peer, buf, sizeof(buf), 0)) > 0) {
        /* what comes before the end is not looked at */
    }

    return n == 0;
}

/* the uid of a logged-in session: the harness's own, or 1 under root */
#define DSP_USER (getuid() != 0 ? getuid() : 1)

/*!
 * @brief An FPWrite whose client falls silent part way through its payload
 *        ends the session without a reply once the silence lasts the
 *        session's timeout of a second, not before
 *
 * @returns 0, -1, or TEST_SKIP without loopback or, for recvfile, without a
 *          socket that splices
 */
static int dsp_stall(struct vol *vol, bool recvfile)
{
    static uint8_t frame[DSI_BLOCKSIZ + DSI_WROFF_FPWRITE + DSP_PAYLOAD];
    struct timespec t0, t1;
    int peer = -1;
    int ret = -1;
    pid_t pid;

    if (recvfile && !test_capability(TEST_CAP_SOCKET_SPLICE, vol)) {
        return TEST_SKIP;
    }

    if ((pid = dsp_write_session(vol, 0, -1, 1, recvfile, frame,
                                 &peer)) == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else {
        clock_gettime(CLOCK_MONOTONIC, &t0);

        if (write(peer, frame, DSP_HEAD) == DSP_HEAD && dsp_ends(peer)) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            ret = (t1.tv_sec - t0.tv_sec) * 1000
                  + (t1.tv_nsec - t0.tv_nsec) / 1000000 >= 900 ? 0 : -1;
        }

        if (dsi_test_reap(pid, peer) != 0) {
            ret = -1;
        }
    }

    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_write");
    return ret;
}

/*! @brief The session times out a write whose client falls silent */
static int utest_dsi_stalled_write_disconnects(struct vol *vol)
{
    return dsp_stall(vol, false);
}

/*! @brief The session times out a recvfile write whose client falls silent */
static int utest_recvfile_stalled_write_disconnects(struct vol *vol)
{
    return dsp_stall(vol, true);
}

/*!
 * @brief A termination that arrives while an FPWrite's payload is still
 *        arriving lets the write finish and be answered, and the session then
 *        ends as a termination ends it
 *
 * The rest of the payload follows the signal after a pause of 1.5 s, longer
 * than the second a termination leaves a reply, so the session waits for it
 * with the termination recorded.
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_term_lets_write_finish(struct vol *vol)
{
    static uint8_t frame[DSI_BLOCKSIZ + DSI_WROFF_FPWRITE + DSP_PAYLOAD];
    const size_t rest = sizeof(frame) - DSP_HEAD;
    struct timespec pause = { .tv_sec = 1, .tv_nsec = 500 * 1000 * 1000 };
    uint32_t written = htonl(DSP_PAYLOAD);
    const struct dsp_reply want = {
        DSIFUNC_WRITE, 1, AFP_OK, &written, sizeof(written)
    };
    int peer = -1;
    int ret = -1;
    pid_t pid;

    if ((pid = dsp_write_session(vol, 0, -1, 60, false, frame,
                                 &peer)) == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else {
        /* the signal once the session holds the first part */
        if (write(peer, frame, DSP_HEAD) == DSP_HEAD && dsp_written(vol, 4096)
                && kill(pid, SIGTERM) == 0 && nanosleep(&pause, NULL) == 0
                && write(peer, frame + DSP_HEAD, rest) == (ssize_t)rest
                && dsp_reply_is(peer, &want) && dsp_drains(peer)) {
            ret = 0;
        }

        if (dsi_test_reap(pid, peer) != 0) {
            ret = -1;
        }
    }

    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_write");
    return ret;
}

/*!
 * @brief Hand session process pid a reconnect's new connection, as afpd does
 *
 * newpeer gets the client end. The session's shutdown of its pair end
 * reaches the new session's end, though the master's copy of it stays open.
 *
 * @returns whether the session answered the hand-over on the new connection
 *          and shut its end
 */
static bool dsp_hand_over(pid_t pid, int ipc, int *newpeer)
{
    static const struct dsp_reply handover = { DSIFUNC_CMD, 7, AFP_OK };
    const uint16_t id = htons(7);
    DSI fresh = { .socket = -1 };
    struct pollfd shut = { .fd = -1, .events = POLLIN };
    int pair[2] = { -1, -1 };
    bool answered = false;
    char byte;

    if (dsi_test_connect_tcp(&fresh, newpeer) == 0
            && socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0) {
        shut.fd = pair[1];
        answered = ipc_pass(ipc, IPC_PASS_TAKEOVER, id, pair[0]) == 0
                   && send_fd(pair[1], "", 1, fresh.socket, 1) == 0
                   && kill(pid, SIGURG) == 0
                   && dsp_reply_is(*newpeer, &handover)
                   && poll(&shut, 1, 10000) == 1
                   && read(pair[1], &byte, 1) == 0;
    }

    /* held until the answer: macOS empties a socket in transit that only
     * messages hold whenever any local socket closes */
    for (int i = 0; i < 2; i++) {
        if (pair[i] >= 0) {
            close(pair[i]);
        }
    }

    if (fresh.socket >= 0) {
        close(fresh.socket);
    }

    return answered;
}

/*!
 * @brief A logged-in session whose client fell silent part way through an
 *        FPWrite takes over the connection a reconnect hands it, answers the
 *        hand-over and serves the requests on it: at once during the stall,
 *        with a tick the stall left unserved when tick, or in the
 *        disconnected state once the stall timed out when timed_out
 *
 * The session times a silent client out at its first tick, so a tick of the
 * old connection's that the new one inherits ends it before its request; a
 * stall times out after a second when timed_out, a minute otherwise.
 *
 * @returns 0, -1, or TEST_SKIP without loopback or, for tick, in a build that
 *          handles no tick
 */
static int dsp_reconnect(struct vol *vol, bool tick, bool timed_out)
{
    static uint8_t frame[DSI_BLOCKSIZ + DSI_WROFF_FPWRITE + DSP_PAYLOAD];
    uint8_t next[DSI_BLOCKSIZ + 1];
    static const struct dsp_reply served = { DSIFUNC_CMD, 8, AFPERR_NOOP };
    int newpeer = -1;
    int peer = -1;
    int ipc[2];
    int ret = -1;
    pid_t pid = -1;
#ifdef DEBUGGING

    /* the build installs no handler for the tickle timer's signal */
    if (tick) {
        return TEST_SKIP;
    }

#endif

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    dsi_test_frame(next, DSIFUNC_CMD, 8, 0, 1, 0xff);

    if ((pid = dsp_write_session(vol, DSP_USER, ipc[1], timed_out ? 1 : 60,
                                 false, frame, &peer)) == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else if (write(peer, frame, DSP_HEAD) == DSP_HEAD
               && dsp_written(vol, 4096)
               && (!tick || kill(pid, SIGALRM) == 0)
               && (!timed_out || dsp_ends(peer))
               && dsp_hand_over(pid, ipc[0], &newpeer)
               && write(newpeer, next, sizeof(next)) == (ssize_t)sizeof(next)
               && dsp_reply_is(newpeer, &served) && dsp_ends(peer)) {
        ret = 0;
    }

    if (pid != -1) {
        kill(pid, SIGTERM);

        if (dsi_test_reap(pid, peer) != 0) {
            ret = -1;
        }
    }

    if (newpeer != -1) {
        close(newpeer);
    }

    close(ipc[0]);
    close(ipc[1]);
    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_write");
    return ret;
}

/*! @brief A reconnect takes over a session stalled in a write */
static int utest_dsi_reconnect_takes_over_stalled_write(struct vol *vol)
{
    return dsp_reconnect(vol, false, false);
}

/*! @brief A reconnect drops a tick that a stalled write left unserved */
static int utest_dsi_reconnect_drops_stalled_tick(struct vol *vol)
{
    return dsp_reconnect(vol, true, false);
}

/*! @brief A reconnect takes over a session whose stalled write timed out */
static int utest_dsi_reconnect_after_write_timeout(struct vol *vol)
{
    return dsp_reconnect(vol, false, true);
}

/*!
 * @brief Wait up to ten seconds for the first report of a session process
 *        to the master afpd on ipc, which it sends with its signal handlers
 *        set
 */
static bool dsp_running(int ipc)
{
    struct pollfd pfd = { .fd = ipc, .events = POLLIN };
    return poll(&pfd, 1, 10000) == 1;
}

/* where a stand-in logout reports, in the session process */
static int dsp_logout_fd = -1;

/* whether the session logs in from root: its worker's parent logs out */
static bool dsp_logout_dropped;

/* the descriptor dsp_uam_login() opens, as a PAM module would */
static int dsp_login_fd = -1;

/* whether the worker stops at its first volume's close */
static bool dsp_stop_worker;

/* whether a command the parent ran for the worker may outlive the worker */
static bool dsp_hooks_may_run;

/* the worker's act at its first volume's close, ahead of its report */
enum dsp_close_act {
    DSP_ACT_NONE,
    DSP_ACT_HOOK_STOPS, /*!< a waited command that stops itself */
    DSP_ACT_STOP_IN_REQ, /*!< a request, the worker stopping amid it */
    DSP_ACT_HOOK_HANGS, /*!< a waited command that outlasts the session */
    DSP_ACT_FORK_HOLDS  /*!< a child of the worker's that outlasts it */
};
static enum dsp_close_act dsp_close_act;

/* the acts' commands, and where the outlasting process leaves its pid */
static char dsp_stop_cmd[] = "kill -STOP $$";
static char dsp_true_cmd[] = "true";
static char dsp_hang_cmd[256];
static char dsp_hang_pidfile[64];

/*!
 * @brief A write_hook that stops the process between a hook request's parts
 *
 * @returns 0, which lets every write through
 */
static int dsp_stop_after_header(int fd _U_, const void *buf _U_,
                                 size_t count)
{
    static bool header;

    if (header) {
        (void)raise(SIGSTOP);
    }

    header = count == sizeof(struct afprun_request);
    return 0;
}

/*!
 * @brief Run dsp_close_act in the worker
 *
 * @returns whether the act came back as it should; the act amid a request
 *          never comes back
 */
static bool dsp_close_act_run(void)
{
    FILE *fp;
    pid_t child;

    switch (dsp_close_act) {
    case DSP_ACT_HOOK_STOPS:
        return afprun(dsp_stop_cmd, NULL) > 0;

    case DSP_ACT_STOP_IN_REQ:
        fi.write_hook = dsp_stop_after_header;
        (void)afprun(dsp_true_cmd, NULL);
        fi.write_hook = NULL;
        return false;

    case DSP_ACT_HOOK_HANGS:
        return afprun(dsp_hang_cmd, NULL) == -1;

    case DSP_ACT_FORK_HOLDS:
        if ((child = fork()) == 0) {
            if ((fp = fopen(dsp_hang_pidfile, "w")) != NULL) {
                fprintf(fp, "%d\n", (int)getpid());
                fclose(fp);
            }

            sleep(60);
            _exit(0);
        }

        return child > 0;

    default:
        return true;
    }
}

/*!
 * @brief Tell whether fd is open on /dev/null
 */
static bool dsp_fd_null(int fd)
{
    struct stat st;
    struct stat null;
    return fstat(fd, &st) == 0 && stat("/dev/null", &null) == 0
           && S_ISCHR(st.st_mode) && st.st_rdev == null.st_rdev;
}

/*!
 * @brief Whether the worker has the login user's ids, or the forced ones, and
 *        the user's groups with the sessions' group, none of root's
 *
 * The test's options, which the worker's copy holds, name the forced ids;
 * under 'force group' some systems drop the user's own group from the list.
 *
 * @returns true for those ids and groups
 */
static bool dsp_worker_ids(void)
{
    extern AFPObj *AFPobj;
    const struct passwd *pw = getpwuid(AFPobj->uid);
    const struct afp_options *o = &AFPobj->options;
    const uid_t uid = o->force_user ? o->force_uid : AFPobj->uid;
    const gid_t gid = o->force_group ? o->force_gid
                      : pw != NULL ? pw->pw_gid : (gid_t) -1;
    const int n = getgroups(0, NULL);
    gid_t *groups = n > 0 ? calloc((size_t)n, sizeof(*groups)) : NULL;
    const int got = groups != NULL ? getgroups(n, groups) : -1;
    const bool ids = getuid() == uid && getgid() == gid && got > 0
                     && (o->netatalk_gid == (gid_t) -1
                         || gmem(o->netatalk_gid, got, groups))
                     && !gmem(0, got, groups)
                     && (o->force_group || gmem(gid, got, groups));
    free(groups);
    return ids;
}

/*!
 * @brief The worker's report at its first volume's close, on dsp_logout_fd
 *
 * The session's pid it holds is its parent's, the one the master knows.
 */
static void dsp_worker_closed(void)
{
    extern AFPObj *AFPobj;
    static bool reported;
    /* neither the real nor the saved uid may be root's */
    uint8_t own = getuid() != 0 && setuid(0) != 0 && seteuid(0) != 0
                  && dsp_fd_null(dsp_login_fd) && AFPobj != NULL
                  && AFPobj->pid == getppid();

    if (reported) {
        return;
    }

    reported = true;
#ifdef HAVE_PR_SET_NO_NEW_PRIVS
    own = own && prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1
          && prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == 0;
#endif
#ifdef HAVE_PROC_NO_NEW_PRIVS_CTL
    int nnp = 0;
    own = own && procctl(P_PID, getpid(), PROC_NO_NEW_PRIVS_STATUS,
                         &nnp) == 0 && nnp == PROC_NO_NEW_PRIVS_ENABLE;
#endif
#ifdef HAVE_PROC_TRACE_CTL
    int trace = 0;
    own = own && procctl(P_PID, getpid(), PROC_TRACE_STATUS,
                         &trace) == 0 && trace == -1;
#endif
    own = dsp_close_act_run() && own && dsp_worker_ids();
    (void)!write(dsp_logout_fd, &own, sizeof(own));

    if (dsp_stop_worker) {
        (void)raise(SIGSTOP);
    }
}

/*!
 * @brief A UAM's logout for a served session: on dsp_logout_fd, 1 when it
 *        runs once the session's work is done, else 0
 */
static void dsp_logout(void)
{
    extern AFPObj *AFPobj;
    uint8_t own;

    /* the parent holds no copy of the client's connection, and opens
     * nothing that could take its number before this */
    if (dsp_logout_dropped) {
        own = getuid() == 0 && geteuid() == 0
              && (dsp_hooks_may_run
                  || (waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD))
              && dsp_login_fd >= 0 && !dsp_fd_null(dsp_login_fd)
              && AFPobj != NULL && fcntl(AFPobj->dsi->socket, F_GETFD) == -1;
    } else {
        own = dsi_test_closed_euid != (uid_t) -1
              && geteuid() == getuid() && getegid() == getgid();
    }

    (void)!write(dsp_logout_fd, &own, sizeof(own));
}

/*!
 * @brief The logout of the UAM a logged-in session's second FPLogin names
 *
 * Its 2 on dsp_logout_fd fails dsp_logged_out().
 */
static void dsp_other_logout(void)
{
    const uint8_t other = 2;
    (void)!write(dsp_logout_fd, &other, sizeof(other));
}

/*!
 * @brief Read what an ended session left on fd, its pipe's read end
 *
 * @param[in] fd  the read end
 * @param[in] n   the reports due: the worker's and the logout's after a login
 *                from root, the logout's alone otherwise, none after a SIGKILL
 * @returns whether there were n reports, each 1
 */
static bool dsp_logged_out(int fd, ssize_t n)
{
    uint8_t got[3] = { 0 };
    return setnonblock(fd, 1) == 0 && read(fd, got, sizeof(got)) == n
           && (n == 0 || (got[0] == 1 && got[n - 1] == 1));
}

/*!
 * @brief dsi_test_serve_as() for a logged-in session of DSP_USER whose UAM's
 *        logout is hook, which reports on out; the session holds its own
 *        copies of ipc_fd and out, and the caller's are closed
 *
 * @returns the session's pid, or -1 with errno set
 */
static pid_t dsp_logged_in(void (*hook)(void), int ipc_fd, int out, int *peer)
{
    void (*logout)(void) = obj.logout;
    pid_t pid;
    int err;
    dsp_logout_fd = out;
    obj.logout = hook;
    pid = dsi_test_serve_as(&obj, DSP_USER, ipc_fd, 0, peer);
    err = errno;
    obj.logout = logout;
    dsp_logout_fd = -1;
    close(out);

    if (ipc_fd != -1) {
        close(ipc_fd);
    }

    errno = err;
    return pid;
}

/* the account dsp_uam_login() accepts, and its name */
static struct passwd dsp_uam_pwd;
static char dsp_uam_name[] = "dsp_user";

/* whether dsp_uam_login() keeps capabilities past setuid(), by securebits */
static bool dsp_keep_caps;

/*!
 * @brief A UAM's login that accepts any request as dsp_uam_pwd
 *
 * @returns AFP_OK, or AFPERR_MISC when its open or the securebits fail
 */
static int dsp_uam_login(void *uam_obj _U_, struct passwd **pwd,
                         char *ibuf _U_, int ibuflen _U_, char *rbuf _U_,
                         size_t *rbuflen)
{
    if ((dsp_login_fd = open("/dev/zero", O_RDONLY)) < 0) {
        return AFPERR_MISC;
    }

#ifdef HAVE_LINUX_CAPABILITY_H

    if (dsp_keep_caps && prctl(PR_SET_SECUREBITS, SECBIT_KEEP_CAPS
                               | SECBIT_NO_SETUID_FIXUP) != 0) {
        return AFPERR_MISC;
    }

#endif
    *pwd = &dsp_uam_pwd;
    *rbuflen = 0;
    return AFP_OK;
}

/*!
 * @brief Write into frame an FPLogin of request reqid for AFP 3.4 through
 *        the UAM named uam, with nothing for the UAM
 *
 * @returns the frame's length
 */
static size_t dsp_login_frame(uint8_t *frame, uint16_t reqid, const char *uam)
{
    static const char version[] = "AFP3.4";
    const size_t vlen = sizeof(version) - 1;
    const size_t ulen = strlen(uam);
    uint8_t *p = frame + DSI_BLOCKSIZ + 1;
    const size_t len = dsi_test_frame(frame, DSIFUNC_CMD, reqid, 0,
                                      (uint32_t)(3 + vlen + ulen), AFP_LOGIN);
    *p++ = (uint8_t)vlen;
    memcpy(p, version, vlen);
    p += vlen;
    *p++ = (uint8_t)ulen;
    memcpy(p, uam, ulen);
    return len;
}

/*!
 * @brief Send a session a DSICloseSession
 *
 * @returns whether the request went out whole
 */
static bool dsp_bye(int peer)
{
    uint8_t bye[DSI_BLOCKSIZ];
    dsi_test_frame(bye, DSIFUNC_CLOSE, 2, 0, 0, 0);
    return write(peer, bye, sizeof(bye)) == (ssize_t)sizeof(bye);
}

/*!
 * @brief Tell whether the session on peer answers reqid, an unknown command
 */
static bool dsp_serves(int peer, uint16_t reqid)
{
    const struct dsp_reply served = { DSIFUNC_CMD, reqid, AFPERR_NOOP };
    uint8_t req[DSI_BLOCKSIZ + 1];
    dsi_test_frame(req, DSIFUNC_CMD, reqid, 0, 1, 0xff);
    return write(peer, req, sizeof(req)) == (ssize_t)sizeof(req)
           && dsp_reply_is(peer, &served);
}

/* the volume in which dsp_login() asks for a vetoed name, or NULL */
static const struct vol *dsp_veto;

/* where dsp_login() waits for the tickle thread's first look, or -1 */
static int dsp_login_look = -1;

/* the process of the tickle thread's look, the worker, or -1 */
static pid_t dsp_worker_pid = -1;

/*! The ids of the process whose tickle thread looked */
struct dsp_look {
    uid_t euid;
    pid_t pid;
};

/*!
 * @brief Wait up to thirty seconds for the tickle thread's look, if asked,
 *        from a process without root other than the session's parent: the
 *        worker, whose pid dsp_worker_pid keeps
 *
 * @param[in] session  the session's parent
 * @returns whether such a look came, or none was asked for
 */
static bool dsp_login_looked(pid_t session)
{
    struct dsp_look look;

    if (dsp_login_look < 0) {
        return true;
    }

    if (readt(dsp_login_look, &look, sizeof(look), 1, 30)
            != (ssize_t)sizeof(look) || look.euid == 0 || look.pid == session) {
        return false;
    }

    dsp_worker_pid = look.pid;
    return true;
}

/*!
 * @brief The first volume the harness has open, or NULL
 */
static struct vol *dsp_open_vol(void)
{
    struct vol *open = getvolumes();

    while (open != NULL && !(open->v_flags & AFPVOL_OPEN)) {
        open = open->v_next;
    }

    return open;
}

/*!
 * @brief Tell whether the session on peer sends a veto message for "vetoed"
 */
static bool dsp_veto_noticed(int peer, const struct vol *open)
{
    static const char name[] = "vetoed";
    const size_t nlen = sizeof(name) - 1;
    const uint16_t notice = htons(AFPATTN_MESG | AFPATTN_TIME(5));
    const uint32_t did = DIRDID_ROOT;
    uint8_t frame[DSI_BLOCKSIZ + 32] = { 0 };
    uint8_t head[DSI_BLOCKSIZ];
    uint8_t *p = frame + DSI_BLOCKSIZ + 2;
    uint16_t code = 0;
    const size_t len = dsi_test_frame(frame, DSIFUNC_CMD, 4, 0,
                                      (uint32_t)(14 + nlen), AFP_GETFLDRPARAM);
    /* the volume and the root's ID, both bitmaps empty, a long name */
    memcpy(p, &open->v_vid, sizeof(open->v_vid));
    memcpy(p + 2, &did, sizeof(did));
    p[10] = 2;
    p[11] = (uint8_t)nlen;
    memcpy(p + 12, name, nlen);
    return write(peer, frame, len) == (ssize_t)len
           && readt(peer, head, sizeof(head), 1, 10) == (ssize_t)sizeof(head)
           && head[0] == DSIFL_REPLY
           && readt(peer, head, sizeof(head), 1, 10) == (ssize_t)sizeof(head)
           && head[0] == DSIFL_REQUEST && head[1] == DSIFUNC_ATTN
           && readt(peer, &code, sizeof(code), 1, 10) == (ssize_t)sizeof(code)
           && code == notice;
}

/* how dsp_login() ends a session that logged in */
enum dsp_end {
    DSP_BYE,    /*!< a DSICloseSession */
    DSP_TERM,   /*!< the master's SIGTERM */
    DSP_KILL,   /*!< the master's SIGKILL, which only the parent gets */
    DSP_STOP,   /*!< a DSICloseSession, at which the worker stops */
    DSP_HELD,   /*!< a DSICloseSession, then SIGTERM once the command hangs */
    DSP_NOTICE, /*!< the master's SIGUSR1, its shutdown attention, then a
                 *   DSICloseSession */
    DSP_MESSAGE, /*!< the master's SIGUSR2, its message attention, then a
                  *   DSICloseSession */
    DSP_QUIT,   /*!< the master's SIGQUIT */
    DSP_RELOAD  /*!< a tick, then the master's SIGHUP, which ends an AFP 3
                 *   session that paused */
};

static bool dsp_noticed(pid_t pid, int sig, int peer);
#ifndef DEBUGGING
static bool dsp_ticked(int peer);
static int dsp_login_with_look(enum dsp_end end);
#endif

/*!
 * @brief Wait up to 10 seconds for a file a hook writes
 *
 * @param[in] path  the file
 * @returns whether it came
 */
static bool dsp_file_appears(const char *path)
{
    const struct timespec tick = { .tv_nsec = 100 * 1000 * 1000 };

    for (int i = 0; i < 100; i++) {
        if (access(path, F_OK) == 0) {
            return true;
        }

        nanosleep(&tick, NULL);
    }

    return false;
}

/*!
 * @brief End a logged-in session served on peer by process pid as end says
 *
 * @returns whether the end went out, and for DSP_KILL whether the
 *          connection ended with the process
 */
static bool dsp_end_session(pid_t pid, int peer, enum dsp_end end)
{
#ifndef DEBUGGING
    const struct timespec apart = { .tv_nsec = 100 * 1000 * 1000 };
#endif

    switch (end) {
    case DSP_TERM:
        return kill(pid, SIGTERM) == 0;

    case DSP_KILL:
        return kill(pid, SIGKILL) == 0 && dsp_ends(peer);

    case DSP_HELD:
        return dsp_bye(peer) && dsp_file_appears(dsp_hang_pidfile)
               && kill(pid, SIGTERM) == 0;

    case DSP_NOTICE:
        return dsp_noticed(pid, SIGUSR1, peer) && dsp_bye(peer);

    case DSP_MESSAGE:
        return dsp_noticed(pid, SIGUSR2, peer) && dsp_bye(peer);

    case DSP_QUIT:
        return kill(pid, SIGQUIT) == 0;
#ifndef DEBUGGING

    /* the worker's first tick after a request only notes the request, the
     * second makes the pause the reload waits for */
    case DSP_RELOAD:
        return dsp_worker_pid > 0 && kill(dsp_worker_pid, SIGALRM) == 0
               && nanosleep(&apart, NULL) == 0
               && kill(dsp_worker_pid, SIGALRM) == 0 && dsp_ticked(peer)
               && kill(pid, SIGHUP) == 0 && dsp_drains(peer);
#endif

    default:
        return dsp_bye(peer);
    }
}

/*!
 * @brief Log a served session in through a stand-in UAM as uid, and end it
 *
 * The UAM accepts a user of uid and gid uid. A login that gets AFP_OK ends
 * as end says, a refused one with the refusal; with again it logged in before.
 *
 * @returns 0 when the FPLogin gets code and the session ends as end says, as
 *          dsp_logged_out() checks, -1 otherwise, TEST_SKIP without loopback
 */
static int dsp_login(uid_t uid, bool again, int code, enum dsp_end end)
{
    static const char uam[] = "dsp login";
    const struct dsp_reply reply = { DSIFUNC_CMD, 1, code };
    const struct dsp_reply cont_refused = { DSIFUNC_CMD, 2, AFPERR_NOOP };
    /* an FPLoginCont with any UAM bytes */
    uint8_t cont[DSI_BLOCKSIZ + 8] = { 0 };
    const size_t clen = dsi_test_frame(cont, DSIFUNC_CMD, 2, 0, 4,
                                       AFP_LOGINCONT);
    const bool watched = !again && uid != 0 && code == AFP_OK;
    const bool killed = code == AFP_OK && end == DSP_KILL;
    const int cnx_max = obj.cnx_max;
    uint8_t frame[DSI_BLOCKSIZ + 64];
    size_t len;
    int peer = -1;
    int out[2];
    int ret = -1;
    int err;
    pid_t pid;

    if (pipe(out) != 0) {
        return -1;
    }

    if (uam_register(UAM_SERVER_LOGIN, "dsp", uam, dsp_uam_login, NULL,
                     again ? &dsp_other_logout : &dsp_logout) != 0) {
        close(out[0]);
        close(out[1]);
        return -1;
    }

    dsp_uam_pwd.pw_name = dsp_uam_name;
    dsp_uam_pwd.pw_uid = uid;
    dsp_uam_pwd.pw_gid = uid;
    len = dsp_login_frame(frame, 1, uam);
    /* login() refuses a session past the master's limit */
    obj.cnx_max = 1;

    if (again) {
        pid = dsp_logged_in(dsp_logout, -1, out[1], &peer);
        err = errno;
    } else {
        dsp_logout_fd = out[1];
        dsp_logout_dropped = watched;
        dsp_stop_worker = end == DSP_STOP;
        dsi_test_close_hook = watched ? dsp_worker_closed : NULL; //NOSONAR c:S936: a function's name is its address
        dsi_test_preauth = true;
        pid = dsi_test_serve(&obj, &peer);
        err = errno;
        dsi_test_preauth = false;
        dsi_test_close_hook = NULL;
        dsp_stop_worker = false;
        dsp_logout_dropped = false;
        dsp_logout_fd = -1;
        close(out[1]);
    }

    obj.cnx_max = cnx_max;

    if (pid == -1) {
        ret = dsi_test_no_loopback(err) ? TEST_SKIP : -1;
    } else {
        /* a session refuses a second login and its continuation, and
         * serves on */
        if (write(peer, frame, len) == (ssize_t)len
                && dsp_reply_is(peer, &reply)
                && (!again || (write(peer, cont, clen) == (ssize_t)clen
                               && dsp_reply_is(peer, &cont_refused)))
                && ((code != AFP_OK && code != AFPERR_NOOP)
                    || (dsp_serves(peer, 3) && dsp_login_looked(pid)
                        && (dsp_veto == NULL
                            || dsp_veto_noticed(peer, dsp_veto))
                        && dsp_end_session(pid, peer, end)))) {
            ret = 0;
        } else {
            kill(pid, SIGTERM);
        }

        /* a worker stopped amid a request makes no report */
        if (dsi_test_reap(pid, peer) != (killed ? -1 : 0)
                || !dsp_logged_out(out[0], killed ? 0 : watched
                                   && dsp_close_act != DSP_ACT_STOP_IN_REQ
                                   ? 2 : 1)) {
            ret = -1;
        }
    }

    uam_unregister(UAM_SERVER_LOGIN, uam);
    close(out[0]);
    return ret;
}

/*!
 * @brief A user's login from root splits the session into worker and parent
 *
 * The worker serves with no root to take back, /dev/null on what the login
 * opened; once it ends, its parent logs out with root's ids, as the login ran.
 *
 * @returns 0, -1, or TEST_SKIP without loopback or root
 */
static int utest_login_user_logs_out(void)
{
    /* only root switches ids */
    if (getuid() != 0) {
        return TEST_SKIP;
    }

    return dsp_login(1, false, AFP_OK, DSP_BYE);
}

/*!
 * @brief The master's SIGTERM reaches the worker through its parent
 *
 * @returns 0, -1, or TEST_SKIP without loopback or root
 */
static int utest_login_parent_passes_term(void)
{
    if (getuid() != 0) {
        return TEST_SKIP;
    }

    return dsp_login(1, false, AFP_OK, DSP_TERM);
}

/*!
 * @brief The master's SIGUSR1, SIGUSR2, SIGQUIT and SIGHUP reach the worker
 *        through its parent
 *
 * A shutdown notice and a server message reach the client, and a SIGQUIT
 * ends the session. With the preload's sleep hook, whose look names the
 * worker for its ticks, a reload ends an AFP 3 session that paused.
 *
 * @param[in] vol  the test volume, for the capability probe
 * @returns 0, -1, or TEST_SKIP without loopback or root
 */
static int utest_login_parent_passes_signals(const struct vol *vol)
{
    static const enum dsp_end ends[] = { DSP_NOTICE, DSP_MESSAGE, DSP_QUIT };
    int ret = 0;

    if (getuid() != 0) {
        return TEST_SKIP;
    }

    for (size_t i = 0; ret == 0 && i < sizeof(ends) / sizeof(ends[0]); i++) {
        ret = dsp_login(1, false, AFP_OK, ends[i]);
    }

#ifndef DEBUGGING

    if (ret == 0 && test_capability(TEST_CAP_SLEEP_HOOK, vol)) {
        ret = dsp_login_with_look(DSP_RELOAD);
    }

#endif
    return ret;
}

/*!
 * @brief A stopped worker is ended by its parent, which logs out
 *
 * @returns 0, -1, or TEST_SKIP without loopback or root
 */
static int utest_login_stopped_worker_ended(void)
{
    if (getuid() != 0) {
        return TEST_SKIP;
    }

    return dsp_login(1, false, AFP_OK, DSP_STOP);
}

/*!
 * @brief A worker signals itself for a veto message, not the pid its volume's
 *        session object names
 *
 * @returns 0, -1, or TEST_SKIP without loopback or root
 */
static int utest_login_worker_sends_veto_notice(void)
{
    static char veto[] = "/vetoed/";
    const struct afp_options options = obj.options;
    const pid_t pid = obj.pid;
    struct vol *open = dsp_open_vol();
    struct stat root;
    char *saved;
    int ret;

    if (getuid() != 0 || open == NULL) {
        return TEST_SKIP;
    }

    /* uid 1 reaches the volume's root */
    if (stat(open->v_path, &root) != 0 || chmod(open->v_path, 0755) != 0) { //NOSONAR c:S2612: the test needs this mode
        return -1;
    }

    saved = open->v_veto;
    open->v_veto = veto;
    obj.options.flags |= OPTION_VETOMSG;
    /* the volumes' session object is the harness's, which login() leaves:
     * the notice needs its pid set, a root process's the worker may not
     * signal */
    obj.pid = getpid();
    dsp_veto = open;
    ret = dsp_login(1, false, AFP_OK, DSP_BYE);
    dsp_veto = NULL;
    obj.pid = pid;
    obj.options = options;
    open->v_veto = saved;
    chmod(open->v_path, root.st_mode & 07777);
    return ret;
}

/*!
 * @brief A worker ends with its parent, which the master's SIGKILL ends
 *
 * @returns 0, -1 also for a build that lost the signal its system has, or
 *          TEST_SKIP without loopback or root, or on a system without one
 */
static int utest_login_worker_dies_with_parent(void)
{
#if defined(HAVE_PR_SET_PDEATHSIG) || defined(HAVE_PROC_PDEATHSIG_CTL)

    if (getuid() != 0) {
        return TEST_SKIP;
    }

    return dsp_login(1, false, AFP_OK, DSP_KILL);
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__DragonFly__)
    return -1;
#else
    return TEST_SKIP;
#endif
}

/* ThreadSanitizer adds a thread to the worker, which keeps what capset()
 * clears in the calling thread alone */
#if defined(__SANITIZE_THREAD__)
#define DSP_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define DSP_TSAN 1
#endif
#endif

/*!
 * @brief A session drops the capabilities that outlast its login's setuid()
 *
 * A service manager's securebits, or a single-user server's grant, keep them.
 *
 * @returns 0, -1, or TEST_SKIP off Linux, under ThreadSanitizer, without
 *          loopback or without the right to set securebits
 */
static int utest_login_drops_kept_capabilities(void)
{
#if defined(HAVE_LINUX_CAPABILITY_H) && !defined(DSP_TSAN)
    const int bits = prctl(PR_GET_SECUREBITS);
    int ret;

    if (getuid() != 0 || bits < 0 || prctl(PR_SET_SECUREBITS, bits) != 0) {
        return TEST_SKIP;
    }

    dsp_keep_caps = true;
    ret = dsp_login(1, false, AFP_OK, DSP_BYE);
    dsp_keep_caps = false;
    return ret;
#else
    return TEST_SKIP;
#endif
}

/*!
 * @brief A split session's FCE notify script runs with the user's groups,
 *        without the sessions' group, and with the session's umask
 *
 * The login's event runs it, as the user; only the worker holds that group.
 *
 * @returns 0, 1 when the script ran with the sessions' group or root's, without
 *          the user's, or with another umask, -1 on a failure, or TEST_SKIP
 *          without loopback, root or FCE
 */
static int utest_login_hooks_lack_sessions_group(void)
{
#ifdef WITH_FCE
    char *const saved = obj.options.fce_notify_script;
    const mode_t umask_saved = obj.options.umask;
    char file[64];
    char script[256];
    char ids[256] = "";
    char mask[16] = "";
    FILE *fp = NULL;
    bool sessions = false;
    bool root = false;
    bool user = false;
    int ret;

    if (getuid() != 0) {
        return TEST_SKIP;
    }

    snprintf(file, sizeof(file), "/tmp/dsp-hook-groups-%d", (int)getpid()); //NOSONAR c:S5443: uid 1's script writes it, and root only reads and removes it
    snprintf(script, sizeof(script),
             "sh -c '{ id -G; umask; } > %s.new && mv %s.new %s' x", file, file,
             file);
    (void)unlink(file);
    obj.options.fce_notify_script = script;
    /* a mask the root parent's own does not happen to match */
    obj.options.umask = 0027;
    dsp_hooks_may_run = true;
    ret = dsp_login(1, false, AFP_OK, DSP_BYE);
    dsp_hooks_may_run = false;
    obj.options.fce_notify_script = saved;
    obj.options.umask = umask_saved;

    /* the script runs in the background */
    if (ret != 0 || !dsp_file_appears(file) || (fp = fopen(file, "r")) == NULL //NOSONAR c:S5847: the test reads its own hook's output
            || fgets(ids, sizeof(ids), fp) == NULL
            || fgets(mask, sizeof(mask), fp) == NULL) {
        ret = ret != 0 ? ret : -1;
    } else {
        /* root's own groups start with 0, which uid 1's lack */
        for (const char *p = strtok(ids, " \n"); p != NULL;
                p = strtok(NULL, " \n")) {
            const unsigned long id = strtoul(p, NULL, 10);
            sessions = sessions || id == obj.options.netatalk_gid;
            root = root || id == 0;
            user = user || id == 1;
        }

        ret = !sessions && !root && user && strtoul(mask, NULL, 8) == 0027
              ? 0 : 1;
    }

    if (fp != NULL) {
        fclose(fp);
    }

    (void)unlink(file);
    return ret;
#else
    return TEST_SKIP;
#endif
}

/*!
 * @brief Log in from root, with act at the worker's first volume close
 *
 * @returns dsp_login()'s result, or TEST_SKIP without root
 */
static int dsp_login_acting(enum dsp_close_act act, enum dsp_end end)
{
    int ret;

    /* only root switches ids */
    if (getuid() != 0) {
        return TEST_SKIP;
    }

    dsp_close_act = act;
    ret = dsp_login(1, false, AFP_OK, end);
    dsp_close_act = DSP_ACT_NONE;
    return ret;
}

/*!
 * @brief A waited command that stops is ended, and its worker serves on
 *
 * @returns 0, -1, or TEST_SKIP without loopback or root
 */
static int utest_login_stopped_hook_ended(void)
{
    return dsp_login_acting(DSP_ACT_HOOK_STOPS, DSP_BYE);
}

/*!
 * @brief A worker stopped between a command request's parts is ended
 *
 * @returns 0, -1, or TEST_SKIP without loopback or root
 */
static int utest_login_stop_amid_request_ended(void)
{
    return dsp_login_acting(DSP_ACT_STOP_IN_REQ, DSP_BYE);
}

/*!
 * @brief End the process that outlasted the session, by the pid it left
 */
static void dsp_hang_end(void)
{
    char pid[16] = "";
    FILE *fp;

    if (dsp_file_appears(dsp_hang_pidfile)
            && (fp = fopen(dsp_hang_pidfile, "r")) != NULL) {
        if (fgets(pid, sizeof(pid), fp) != NULL && atoi(pid) > 0) {
            (void)kill(atoi(pid), SIGKILL);
        }

        fclose(fp);
    }

    (void)unlink(dsp_hang_pidfile);
}

/*!
 * @brief The master's SIGTERM ends a worker that waits for a held command
 *
 * @returns 0, -1, or TEST_SKIP without loopback or root
 */
static int utest_login_held_hook_wait_ends(void)
{
    int ret;
    snprintf(dsp_hang_pidfile, sizeof(dsp_hang_pidfile),
             "/tmp/dsp-hook-held-%d", (int)getpid()); //NOSONAR c:S5443: uid 1's command writes it, and root only reads and removes it
    snprintf(dsp_hang_cmd, sizeof(dsp_hang_cmd),
             "echo $$ > %s.new && mv %s.new %s && exec sleep 60",
             dsp_hang_pidfile, dsp_hang_pidfile, dsp_hang_pidfile);
    (void)unlink(dsp_hang_pidfile);
    dsp_hooks_may_run = true;
    ret = dsp_login_acting(DSP_ACT_HOOK_HANGS, DSP_HELD);
    dsp_hooks_may_run = false;
    dsp_hang_end();
    return ret;
}

/*!
 * @brief A parent ends with its worker, whose child keeps their socket open
 *
 * @returns 0, -1, or TEST_SKIP without loopback or root
 */
static int utest_login_worker_child_holds_socket(void)
{
    int ret;
    snprintf(dsp_hang_pidfile, sizeof(dsp_hang_pidfile),
             "/tmp/dsp-worker-child-%d", (int)getpid()); //NOSONAR c:S5443: uid 1's worker writes it, and root only reads and removes it
    (void)unlink(dsp_hang_pidfile);
    ret = dsp_login_acting(DSP_ACT_FORK_HOLDS, DSP_BYE);
    dsp_hang_end();
    return ret;
}

/*!
 * @brief A session whose FPLogin login() refuses after the UAM accepted the
 *        user logs out of the UAM once as the refusal ends it
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_login_refused_logs_out(void)
{
    /* root, whom login() refuses */
    return dsp_login(0, false, AFPERR_NOTAUTH, DSP_BYE);
}

/*!
 * @brief A logged-in session takes no second FPLogin, of its own account
 *        either, and no FPLoginCont
 *
 * It logs out once, with its login's logout.
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_login_again_refused(void)
{
    return dsp_login(DSP_USER, true, AFPERR_NOOP, DSP_BYE);
}

/*!
 * @brief A session under force user, then under force group too, serves as
 *        the forced ids and logs out of the UAM once, at its close
 *
 * @returns 0, -1, or TEST_SKIP without loopback or root
 */
static int utest_dsi_forced_user_logs_out(void)
{
    const struct afp_options options = obj.options;
    int ret;

    /* only root switches ids */
    if (getuid() != 0) {
        return TEST_SKIP;
    }

    /* uid 1 of group 1, forced to uid 2, then to group 2 as well */
    obj.options.force_user = true;
    obj.options.force_uid = 2;
    ret = dsp_login(1, false, AFP_OK, DSP_BYE);

    if (ret == 0) {
        obj.options.force_group = true;
        obj.options.force_gid = 2;
        ret = dsp_login(1, false, AFP_OK, DSP_BYE);
    }

    obj.options = options;
    return ret;
}

/*!
 * @brief Read what a session sends the master on ipc until a message of
 *        command whose payload is the len bytes at want comes, each part
 *        within ten seconds
 *
 * @param[in]  ipc      the master's end
 * @param[in]  command  the message to wait for
 * @param[in]  want     its payload
 * @param[in]  len      the payload's length
 * @param[out] fdp      receives the descriptor the message carries, or -1,
 *                      or NULL to close it
 * @returns whether such a message came
 */
static bool dsp_ipc_sent(int ipc, uint16_t command, const void *want,
                         uint32_t len, int *fdp)
{
    uint8_t head[IPC_HEADERLEN];
    uint8_t msg[IPC_MAXMSGSIZE];
    struct pollfd pfd = { .fd = ipc, .events = POLLIN };
    uint16_t got;
    uint32_t n;
    int fd = -1;

    do {
        if (fd != -1) {
            close(fd);
        }

        if (poll(&pfd, 1, 10000) != 1
                || recv_with_fd(ipc, head, sizeof(head), &fd)
                != (ssize_t)sizeof(head)) {
            return false;
        }

        memcpy(&got, head, sizeof(got));
        memcpy(&n, head + IPC_HEADERLEN - sizeof(n), sizeof(n));

        if (n > sizeof(msg)
                || (n != 0 && readt(ipc, msg, n, 1, 10) != (ssize_t)n)) {
            if (fd != -1) {
                close(fd);
            }

            return false;
        }
    } while (got != command || n != len || memcmp(msg, want, len) != 0);

    if (fdp != NULL) {
        *fdp = fd;
    } else if (fd != -1) {
        close(fd);
    }

    return true;
}

/*!
 * @brief Wait for a session to ask the master to have the other sessions
 *        refresh the entry of id on volume vid, whatever it sends first
 *
 * @returns whether the hint came, each message within ten seconds
 */
static bool dsp_hinted(int ipc, uint16_t vid, cnid_t id)
{
    const struct ipc_cache_hint_payload hint = {
        .event = CACHE_HINT_REFRESH, .vid = vid, .cnid = id
    };
    return dsp_ipc_sent(ipc, IPC_CACHE_HINT, &hint, sizeof(hint), NULL);
}

/*!
 * @brief A session that holds an open fork takes an FPWrite, whose first
 *        change sends a refresh hint, and then ends: the client's
 *        DSICloseSession has the fork's close send a second hint, and with
 *        term a termination has the close send none
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int dsp_close_hints(struct vol *vol, bool term)
{
    static uint8_t frame[DSI_BLOCKSIZ + DSI_WROFF_FPWRITE + DSP_PAYLOAD];
    uint32_t written = htonl(DSP_PAYLOAD);
    const struct dsp_reply want = {
        DSIFUNC_WRITE, 1, AFP_OK, &written, sizeof(written)
    };
    cnid_t id;
    int peer = -1;
    int ipc[2];
    int ret = -1;
    int err;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    pid = dsp_write_session(vol, 0, ipc[1], 60, false, frame, &peer);
    err = errno;
    /* the session holds its own copy, so its exit ends the stream */
    close(ipc[1]);

    if (pid == -1) {
        ret = dsi_test_no_loopback(err) ? TEST_SKIP : -1;
    } else {
        id = cnid_get(vol->v_cdb, DIRDID_ROOT, "dsp_write",
                      strlen("dsp_write"));

        if (id == CNID_INVALID
                || write(peer, frame, sizeof(frame)) != (ssize_t)sizeof(frame)
                || !dsp_reply_is(peer, &want)
                || !dsp_hinted(ipc[0], vol->v_vid, id)) {
            ret = -1;
        } else if (!term) {
            ret = dsp_bye(peer) && dsp_hinted(ipc[0], vol->v_vid, id) ? 0 : -1;
        } else {
            /* the stream must end: a wait without a hint proves nothing */
            ret = kill(pid, SIGTERM) == 0
                  && !dsp_hinted(ipc[0], vol->v_vid, id)
                  && dsp_ends(ipc[0]) ? 0 : -1;
        }

        if (dsi_test_reap(pid, peer) != 0) {
            ret = -1;
        }
    }

    close(ipc[0]);
    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_write");
    return ret;
}

/*!
 * @brief A session its client closes after an FPWrite has the other
 *        sessions refresh the written file's entry at the fork's close, as
 *        at the write's first change
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_close_hints_written_fork(struct vol *vol)
{
    return dsp_close_hints(vol, false);
}

/*!
 * @brief A session a termination ends closes its IPC channel before its volumes
 *
 * The evidence from outside: the session's IPC stream ends with no hint of
 * the written fork's close in it.
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_term_closes_ipc_first(struct vol *vol)
{
    return dsp_close_hints(vol, true);
}

/*!
 * @brief Open the IPC socket pair of a served session in ipc and the pipe of
 *        its dsp_logout() reports in out
 *
 * @returns 0, or -1 with neither open
 */
static int dsp_channels(int ipc[2], int out[2])
{
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    if (pipe(out) != 0) {
        close(ipc[0]);
        close(ipc[1]);
        return -1;
    }

    return 0;
}

/* an FPDisconnectOldSession: command, pad, type, token length and token */
#define DSP_HANDOFF_LEN (2 + 2 + 4 + SESSIONTOKEN_LEN)

/* the IPC descriptor whose hand-off message dsp_handoff_refused() refuses,
 * and whether no termination arrives with the refusal */
static int dsp_handoff_fd = -1;
static bool dsp_handoff_quiet;

/*!
 * @brief write_hook that refuses the hand-off message on dsp_handoff_fd and,
 *        unless dsp_handoff_quiet is set, has a termination arrive with it
 *
 * @returns 1 for the hand-off message, 0 for any other write
 */
static int dsp_handoff_refused(int fd, const void *buf, size_t count)
{
    uint16_t command;

    if (fd != dsp_handoff_fd || count < sizeof(command)) {
        return 0;
    }

    memcpy(&command, buf, sizeof(command));

    if (command != IPC_DISCOLDSESSION) {
        return 0;
    }

    fi.write_hook = NULL;

    if (!dsp_handoff_quiet) {
        raise(SIGTERM);
    }

    return 1;
}

/*!
 * @brief Take a session's hand-off as the master afpd and the old session do
 *
 * The session's wait for the master's answer outlasts the reload signals. The
 * session keeps its copy of the connection until the old session's shutdown
 * of its end, which ends the wait though the master keeps a copy of it.
 *
 * @param[in] pid   the session
 * @param[in] ipc   the master's end of the session's IPC channel
 * @param[in] peer  the client's end of the session's connection
 * @returns whether the whole hand-off came in time, and the session held it
 */
static bool dsp_takes_handoff(pid_t pid, int ipc, int peer)
{
    const struct timespec apart = { .tv_nsec = 100 * 1000 * 1000 };
    const uint16_t id = htons(9);
    /* the token, zeros as dsi_test_frame() leaves it, then the request ID */
    uint8_t handoff[SESSIONTOKEN_LEN + sizeof(id)] = { 0 };
    struct pollfd pfd = { .fd = peer, .events = POLLIN };
    int pair[2] = { -1, -1 };
    bool held = false;
    int fd = -1;
    char byte;
    memcpy(handoff + SESSIONTOKEN_LEN, &id, sizeof(id));

    if (!dsp_ipc_sent(ipc, IPC_DISCOLDSESSION, handoff, sizeof(handoff), &fd)
            || fd != -1) {
        fprintf(stderr, "hand-off: no request alone on the IPC channel: %s\n",
                strerror(errno));

        if (fd != -1) {
            close(fd);
        }

        return false;
    }

    for (int i = 0; i < 3; i++) {
        struct timespec left = apart;

        if (kill(pid, SIGHUP) != 0) {
            return false;
        }

        while (nanosleep(&left, &left) != 0 && errno == EINTR) {
            /* another signal: the time left */
        }
    }

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0
            || ipc_pass(ipc, IPC_PASS_HANDOFF, 0, pair[1]) != 0) {
        fprintf(stderr, "hand-off: no pair end passed: %s\n", strerror(errno));
    } else if ((fd = recv_fd(pair[0], &byte, 1, 10)) == -1) {
        fprintf(stderr, "hand-off: no connection came: %s\n", strerror(errno));
    } else {
        /* the client sees the end of the connection only once the session
         * lets go of its copy */
        close(fd);
        held = poll(&pfd, 1, 500) == 0 && shutdown(pair[0], SHUT_RDWR) == 0
               && poll(&pfd, 1, 10000) == 1;

        if (!held) {
            fprintf(stderr, "hand-off: the session let go of the connection "
                            "before the old session's shutdown, or kept it "
                            "after\n");
        }
    }

    for (int i = 0; i < 2; i++) {
        if (pair[i] >= 0) {
            close(pair[i]);
        }
    }

    return held;
}

/*!
 * @brief A logged-in session that hands its connection over for a client's
 *        FPDisconnectOldSession logs out of its UAM once and sends the client
 *        nothing more, whether the hand-off succeeds or, with fail, fails
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int dsp_handoff(bool fail)
{
    uint8_t frame[DSI_BLOCKSIZ + DSP_HANDOFF_LEN];
    uint8_t sent[DSI_BLOCKSIZ];
    const uint32_t tklen = htonl(SESSIONTOKEN_LEN);
    AFPCmd handler = postauth_switch[AFP_DISCTOLDSESS];
    int peer = -1;
    int ipc[2];
    int out[2];
    int ret = -1;
    pid_t pid;

    if (dsp_channels(ipc, out) != 0) {
        return -1;
    }

    dsi_test_frame(frame, DSIFUNC_CMD, 9, 0, DSP_HANDOFF_LEN, AFP_DISCTOLDSESS);
    memcpy(frame + DSI_BLOCKSIZ + 4, &tklen, sizeof(tklen));
    postauth_switch[AFP_DISCTOLDSESS] = afp_disconnect;

    if (fail) {
        dsp_handoff_fd = ipc[1];
        fi.write_hook = dsp_handoff_refused;
    }

    pid = dsp_logged_in(dsp_logout, ipc[1], out[1], &peer);
    fi.write_hook = NULL;
    dsp_handoff_fd = -1;
    postauth_switch[AFP_DISCTOLDSESS] = handler;

    if (pid == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else {
        if (write(peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
                && (fail || dsp_takes_handoff(pid, ipc[0], peer))) {
            ret = 0;
        } else {
            kill(pid, SIGTERM);
        }

        if (dsi_test_reap(pid, -1) != 0 || !dsp_logged_out(out[0], 1)
                || readt(peer, sent, sizeof(sent), 1, 10) != 0) {
            ret = -1;
        }

        close(peer);
    }

    close(ipc[0]);
    close(out[0]);
    return ret;
}

/*!
 * @brief A session that hands its connection over for a reconnect holds it
 *        until the old session has it, and logs out
 *
 * @returns dsp_handoff()'s result
 */
static int utest_dsi_handoff_logs_out(void)
{
    return dsp_handoff(false);
}

/*!
 * @brief A session whose hand-off a termination interrupts logs out
 *
 * @returns 0, -1, or TEST_SKIP without loopback or the fault injector
 */
static int utest_dsi_handoff_term_logs_out(const struct vol *vol)
{
    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    return dsp_handoff(true);
}

/*!
 * @brief A session answers AFPERR_MISC when the master refuses its hand-off
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_handoff_refused_at_once(void)
{
    uint8_t frame[DSI_BLOCKSIZ + DSP_HANDOFF_LEN];
    const uint32_t tklen = htonl(SESSIONTOKEN_LEN);
    const uint16_t id = htons(9);
    uint8_t handoff[SESSIONTOKEN_LEN + sizeof(id)] = { 0 };
    const struct dsp_reply failed = { DSIFUNC_CMD, 9, AFPERR_MISC };
    AFPCmd handler = postauth_switch[AFP_DISCTOLDSESS];
    int peer = -1;
    int ipc[2];
    int ret = -1;
    int err;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    dsi_test_frame(frame, DSIFUNC_CMD, 9, 0, DSP_HANDOFF_LEN,
                   AFP_DISCTOLDSESS);
    memcpy(frame + DSI_BLOCKSIZ + 4, &tklen, sizeof(tklen));
    memcpy(handoff + SESSIONTOKEN_LEN, &id, sizeof(id));
    postauth_switch[AFP_DISCTOLDSESS] = afp_disconnect;
    pid = dsi_test_serve_as(&obj, DSP_USER, ipc[1], 0, &peer);
    err = errno;
    postauth_switch[AFP_DISCTOLDSESS] = handler;
    close(ipc[1]);

    if (pid == -1) {
        ret = dsi_test_no_loopback(err) ? TEST_SKIP : -1;
    } else {
        /* the session waits for the master's answer with no time limit */
        if (write(peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
                && dsp_ipc_sent(ipc[0], IPC_DISCOLDSESSION, handoff,
                                sizeof(handoff), NULL)
                && ipc_pass(ipc[0], IPC_PASS_HANDOFF, 0, -1) == 0
                && dsp_reply_is(peer, &failed)) {
            ret = 0;
        }

        kill(pid, SIGTERM);

        if (dsi_test_reap(pid, peer) != 0) {
            ret = -1;
        }
    }

    close(ipc[0]);
    return ret;
}

/* a command number afpd's handler table leaves unused */
#define DSP_SPARE_COMMAND 0xfe

/*!
 * @brief A stand-in AFP command for the session's timer
 *
 * Its third and fourth bytes are an interval and a time in seconds. A second
 * byte other than 0 sets the timer to them: a time of 0 stops it, as a due
 * one-shot reads back. Otherwise AFP_OK means that the timer has that
 * interval and that time left, less ten seconds at most.
 *
 * @returns AFP_OK once it set the timer or for such a timer, else AFPERR_MISC
 */
static int dsp_timer(AFPObj *session _U_, char *ibuf, size_t ibuflen,
                     char *rbuf _U_, size_t *rbuflen)
{
    struct itimerval it = { { 0, 0 }, { 0, 0 } };
    *rbuflen = 0;

    if (ibuflen < 4) {
        return AFPERR_MISC;
    }

    const uint8_t interval = (uint8_t)ibuf[2];
    const uint8_t left = (uint8_t)ibuf[3];

    if (ibuf[1] != 0) {
        it.it_interval.tv_sec = interval;
        it.it_value.tv_sec = left;
        return setitimer(ITIMER_REAL, &it, NULL) == 0 ? AFP_OK : AFPERR_MISC;
    }

    /* within a clock tick, NetBSD and DragonFly read all of the time back */
    return getitimer(ITIMER_REAL, &it) == 0
           && it.it_interval.tv_sec == interval && it.it_interval.tv_usec == 0
           && it.it_value.tv_sec <= left && it.it_value.tv_sec + 10 >= left
           ? AFP_OK : AFPERR_MISC;
}

/*!
 * @brief Send a session the stand-in timer command as request reqid: with
 *        set it sets the timer to interval and left seconds, else it asks
 *        whether the timer has that interval and that time left, less ten
 *        seconds at most
 *
 * @returns whether the command got AFP_OK
 */
static bool dsp_timer_ok(int peer, uint16_t reqid, bool set, uint8_t interval,
                         uint8_t left)
{
    uint8_t ask[DSI_BLOCKSIZ + 4];
    const struct dsp_reply ok = { DSIFUNC_CMD, reqid, AFP_OK };
    dsi_test_frame(ask, DSIFUNC_CMD, reqid, 0, 4, DSP_SPARE_COMMAND);
    ask[DSI_BLOCKSIZ + 1] = set;
    ask[DSI_BLOCKSIZ + 2] = interval;
    ask[DSI_BLOCKSIZ + 3] = left;
    return write(peer, ask, sizeof(ask)) == (ssize_t)sizeof(ask)
           && dsp_reply_is(peer, &ok);
}

/*!
 * @brief Signal a session for an attention to its client: SIGUSR1 for a
 *        shutdown notice, SIGUSR2 for a server message
 *
 * @param[in] pid   the session
 * @param[in] sig   the signal
 * @param[in] peer  the client's end
 * @returns whether the attention came within ten seconds
 */
static bool dsp_noticed(pid_t pid, int sig, int peer)
{
    uint8_t notice[DSI_BLOCKSIZ + sizeof(AFPUserBytes)];
    return kill(pid, sig) == 0
           && readt(peer, notice, sizeof(notice), 1, 10)
           == (ssize_t)sizeof(notice) && notice[1] == DSIFUNC_ATTN;
}

/*!
 * @brief Read what a session sends on peer until it ends the stream, with a
 *        tickle for every second it sends nothing, as a client's comes: a
 *        session under a shutdown notice looks at a tick with its next
 *        request
 *
 * @returns whether the stream ends within ten such seconds, an attention
 *          before its end
 */
static bool dsp_shuts_down(int peer)
{
    uint8_t tickle[DSI_BLOCKSIZ];
    uint8_t head[DSI_BLOCKSIZ];
    uint8_t body[sizeof(AFPUserBytes)];
    uint32_t len;
    bool attention = false;
    int quiet = 0;
    ssize_t n;
    dsi_test_frame(tickle, DSIFUNC_TICKLE, 10, 0, 0, 0);

    while (quiet < 10) {
        n = readt(peer, head, sizeof(head), 1, 1);

        if (n == 0) {
            return attention;
        }

        if (n != (ssize_t)sizeof(head)) {
            quiet++;
            (void)!write(peer, tickle, sizeof(tickle));
            continue;
        }

        memcpy(&len, head + 8, sizeof(len));
        len = ntohl(len);

        if (len > sizeof(body)) {
            return false;
        }

        if (len != 0 && readt(peer, body, len, 1, 10) != (ssize_t)len) {
            return false;
        }

        attention = attention || head[1] == DSIFUNC_ATTN;
    }

    return false;
}

/* dsp_handoff_timer()'s timers: a shutdown notice's, a due notice's, a tickle
 * timer; the tickle interval and the time left on the first and last, which
 * outlast every test */
#define DSP_NOTICE 0
#define DSP_NOTICE_DUE 1
#define DSP_TICKLE 2
#define DSP_TICKLE_SECONDS 120
#define DSP_LEFT_SECONDS 60

/*!
 * @brief A session whose hand-off fails with no termination answers
 *        AFPERR_MISC and keeps the timer it had with the time left, a
 *        shutdown notice's or a tickle timer; a notice's due tick ends it
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int dsp_handoff_timer(uint8_t timer)
{
    uint8_t frame[DSI_BLOCKSIZ + DSP_HANDOFF_LEN];
    const uint32_t tklen = htonl(SESSIONTOKEN_LEN);
    const uint8_t interval = timer == DSP_TICKLE ? DSP_TICKLE_SECONDS : 0;
    const uint8_t left = timer == DSP_NOTICE_DUE ? 0 : DSP_LEFT_SECONDS;
    const struct dsp_reply failed = { DSIFUNC_CMD, 9, AFPERR_MISC };
    AFPCmd handler = postauth_switch[AFP_DISCTOLDSESS];
    bool kept = false;
    int peer = -1;
    int ipc[2];
    int ret = -1;
    int err;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    dsi_test_frame(frame, DSIFUNC_CMD, 9, 0, DSP_HANDOFF_LEN,
                   AFP_DISCTOLDSESS);
    memcpy(frame + DSI_BLOCKSIZ + 4, &tklen, sizeof(tklen));
    /* the session process copies the table with the handlers in it */
    postauth_switch[AFP_DISCTOLDSESS] = afp_disconnect;
    postauth_switch[DSP_SPARE_COMMAND] = dsp_timer;
    dsp_handoff_fd = ipc[1];
    dsp_handoff_quiet = true;
    fi.write_hook = dsp_handoff_refused;
    pid = dsi_test_serve_as(&obj, DSP_USER, ipc[1], 0, &peer);
    err = errno;
    fi.write_hook = NULL;
    dsp_handoff_quiet = false;
    dsp_handoff_fd = -1;
    postauth_switch[DSP_SPARE_COMMAND] = NULL;
    postauth_switch[AFP_DISCTOLDSESS] = handler;
    close(ipc[1]);

    if (pid == -1) {
        ret = dsi_test_no_loopback(err) ? TEST_SKIP : -1;
    } else {
        /* the notice's attention comes before the replies */
        if (dsp_running(ipc[0])
                && (timer == DSP_TICKLE || dsp_noticed(pid, SIGUSR1, peer))
                && dsp_timer_ok(peer, 8, true, interval, left)
                && write(peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
                && dsp_reply_is(peer, &failed)) {
            kept = timer == DSP_NOTICE_DUE ? dsp_shuts_down(peer)
                   : dsp_timer_ok(peer, 10, false, interval, left);
        }

        if (timer != DSP_NOTICE_DUE || !kept) {
            kill(pid, SIGTERM);
        }

        ret = dsi_test_reap(pid, peer) == 0 && kept ? 0 : -1;
    }

    close(ipc[0]);
    return ret;
}

/*!
 * @brief A failed hand-off leaves a session the timer it stopped: a shutdown
 *        notice's time, a notice's tick that was due when it began, and a
 *        tickle timer's interval and time
 *
 * auth_due_tick() is also called directly: for a tickle timer's due tick,
 * which no kernel returns on demand, for a due notice, and for a timer that
 * never ran.
 *
 * @returns 0, -1, or TEST_SKIP without loopback or the fault injector
 */
static int utest_dsi_handoff_keeps_timer(const struct vol *vol)
{
    struct itimerval due = { .it_interval = { .tv_sec = DSP_TICKLE_SECONDS } };
    struct itimerval shot = { { 0, 0 }, { 0, 0 } };
    struct itimerval none = { { 0, 0 }, { 0, 0 } };
    auth_due_tick(&due, false);
    auth_due_tick(&shot, true);
    auth_due_tick(&none, false);

    if (due.it_value.tv_usec != 1 || shot.it_value.tv_usec != 1
            || none.it_value.tv_usec != 0) {
        return -1;
    }

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    for (uint8_t timer = DSP_NOTICE; timer <= DSP_TICKLE; timer++) {
        const int ret = dsp_handoff_timer(timer);

        if (ret != 0) {
            return ret;
        }
    }

    return 0;
}

/*!
 * @brief Wait for a session to report state to the master on ipc, whatever
 *        it sends first
 *
 * @returns whether the report came, each message within ten seconds
 */
static bool dsp_reports(int ipc, uint16_t state)
{
    return dsp_ipc_sent(ipc, IPC_STATE, &state, sizeof(state), NULL);
}

/* the length of the file dsp_read: far more than loopback buffers hold for a
 * client that reads nothing */
#define DSP_READ_LEN (8 * 1024 * 1024)

/*!
 * @brief A session process of uid with ipc_fd as dsi_test_serve_as() starts
 *        it, that times a silent client out after one tickle of seconds, with
 *        in frame an FPReadExt of the whole DSP_READ_LEN bytes of the new file
 *        dsp_read, and in replay the same request for DSP_REPLAY_LEN bytes
 *
 * @returns the session's pid, or -1 with errno set
 */
static pid_t dsp_read_session(struct vol *vol, uid_t uid, int ipc_fd,
                              int seconds, uint8_t *frame, uint8_t *replay,
                              int *peer)
{
    char path[MAXPATHLEN + 1];
    uint16_t refnum;
    snprintf(path, sizeof(path), "%s/dsp_read", vol->v_path);

    if (createfile(&obj, vol->v_vid, DIRDID_ROOT, "dsp_read") != AFP_OK
            || truncate(path, DSP_READ_LEN) != 0
            || openfork(&obj, vol->v_vid, DIRDID_ROOT, "dsp_read",
                        OPENFORK_DATA, OPENACC_RD, &refnum) != AFP_OK) {
        errno = EIO;
        return -1;
    }

    dsp_read_frame(frame, 1, refnum, DSP_READ_LEN);
    dsp_read_frame(replay, 1, refnum, DSP_REPLAY_LEN);
    return dsp_fork_session(uid, ipc_fd, seconds, false, refnum, peer);
}

/*!
 * @brief A logged-in session whose client stopped taking an FPReadExt reply
 *        part way takes over the connection a reconnect hands it and reads
 *        again for the client's replay of the read: at once during the stall,
 *        or in the disconnected state once the stall timed out when timed_out
 *
 * The session times a silent client out after a second when timed_out, a
 * minute otherwise; the old connection ends without the rest of the reply.
 * The replay keeps the read's request ID, which the replay cache must not
 * answer, as the client never got the reply.
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int dsp_read_reconnect(struct vol *vol, bool timed_out)
{
    static const uint8_t zeros[DSP_REPLAY_LEN];
    static const struct dsp_reply replayed = {
        DSIFUNC_CMD, 1, AFP_OK, zeros, sizeof(zeros)
    };
    struct timespec settle = { .tv_nsec = 200 * 1000 * 1000 };
    uint8_t frame[DSI_BLOCKSIZ + 20];
    uint8_t replay[DSI_BLOCKSIZ + 20];
    uint8_t head[DSI_BLOCKSIZ];
    int newpeer = -1;
    int peer = -1;
    int ipc[2];
    int ret = -1;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    if ((pid = dsp_read_session(vol, DSP_USER, ipc[1], timed_out ? 1 : 60,
                                frame, replay, &peer)) == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else if (write(peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
               /* the reply has begun, and the client takes no more of it */
               && readt(peer, head, sizeof(head), 1, 10)
               == (ssize_t)sizeof(head)
               /* a stall that timed out has closed the old connection */
               && (timed_out
                   ? dsp_reports(ipc[0], DSI_DISCONNECTED) && dsp_drains(peer)
                   : nanosleep(&settle, NULL) == 0)
               && dsp_hand_over(pid, ipc[0], &newpeer)
               && write(newpeer, replay, sizeof(replay))
               == (ssize_t)sizeof(replay)
               && dsp_reply_is(newpeer, &replayed)
               && (timed_out || dsp_drains(peer))) {
        ret = 0;
    }

    if (pid != -1) {
        kill(pid, SIGTERM);

        if (dsi_test_reap(pid, peer) != 0) {
            ret = -1;
        }
    }

    if (newpeer != -1) {
        close(newpeer);
    }

    close(ipc[0]);
    close(ipc[1]);
    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_read");
    return ret;
}

/*! @brief A reconnect takes over a session stalled in a file read */
static int utest_dsi_reconnect_takes_over_stalled_read(struct vol *vol)
{
    return dsp_read_reconnect(vol, false);
}

/*! @brief A reconnect takes over a session whose stalled file read timed out */
static int utest_dsi_reconnect_after_read_timeout(struct vol *vol)
{
    return dsp_read_reconnect(vol, true);
}

/*!
 * @brief Send a SIGTERM to a session with a timeout of a minute 200 ms into
 *        an FPReadExt reply of the 8 MiB file dsp_read, whose client reads up
 *        to 64 KiB every 10 ms, or with reading false only the header
 *
 * @returns 0 when the session exits within the thirty seconds
 *          dsi_test_reap() gives it, half its timeout, with the whole reply
 *          at a client that reads; -1, or TEST_SKIP without loopback
 */
static int dsp_read_ending(struct vol *vol, bool reading)
{
    struct timespec settle = { .tv_nsec = 200 * 1000 * 1000 };
    struct timespec tick = { .tv_nsec = 10 * 1000 * 1000 };
    static char buf[65536];
    uint8_t frame[DSI_BLOCKSIZ + 20];
    uint8_t replay[DSI_BLOCKSIZ + 20];
    int peer = -1;
    int ipc[2];
    int ret = -1;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    if ((pid = dsp_read_session(vol, DSP_USER, ipc[1], 60, frame, replay,
                                &peer)) == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else if (write(peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
               && readt(peer, buf, DSI_BLOCKSIZ, 1, 10) == DSI_BLOCKSIZ
               && nanosleep(&settle, NULL) == 0 && kill(pid, SIGTERM) == 0) {
        size_t got = DSI_BLOCKSIZ;
        ssize_t n;

        while (reading && (n = read(peer, buf, sizeof(buf))) > 0) {
            got += (size_t)n;
            nanosleep(&tick, NULL);
        }

        /* the client end stays open, so only the termination ends the wait */
        ret = dsi_test_reap(pid, -1) == 0
              && (!reading || got >= DSI_BLOCKSIZ + DSP_READ_LEN) ? 0 : -1;
        close(peer);
    } else {
        dsi_test_reap(pid, peer);
    }

    close(ipc[0]);
    close(ipc[1]);
    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_read");
    return ret;
}

/*! @brief A termination ends a session whose client stopped taking a read */
static int utest_dsi_term_ends_stalled_read(struct vol *vol)
{
    return dsp_read_ending(vol, false);
}

/*! @brief A termination lets a read whose client takes it finish */
static int utest_dsi_term_finishes_read(struct vol *vol)
{
    return dsp_read_ending(vol, true);
}

/*!
 * @brief A logged-in session whose client leaves logs out of its UAM once
 *        when a termination, or with expire the first tick past its
 *        reconnect time, ends it in the disconnected state
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int dsp_disconnected_end(bool expire)
{
    struct afp_options options = obj.options;
    int peer = -1;
    int ipc[2];
    int out[2];
    int ret = -1;
    pid_t pid;

    if (dsp_channels(ipc, out) != 0) {
        return -1;
    }

    if (expire) {
        obj.options.disconnected = 0;
    }

    pid = dsp_logged_in(dsp_logout, ipc[1], out[1], &peer);
    obj.options = options;

    if (pid == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else {
        close(peer);

        if (dsp_reports(ipc[0], DSI_DISCONNECTED)
                && kill(pid, expire ? SIGALRM : SIGTERM) == 0) {
            ret = 0;
        } else {
            kill(pid, SIGTERM);
        }

        if (dsi_test_reap(pid, -1) != 0 || !dsp_logged_out(out[0], 1)) {
            ret = -1;
        }
    }

    close(ipc[0]);
    close(out[0]);
    return ret;
}

/*!
 * @brief write_hook that fails, once, the session's send of its connection
 *        over the reconnect pair: a message of one NUL byte
 *
 * @param[in] fd     unused
 * @param[in] buf    the first buffer
 * @param[in] count  its length
 * @returns 1 for that send, 0 for any other write
 */
static int dsp_connection_unsent(int fd, const void *buf, size_t count)
{
    (void)fd;

    if (count != 1 || *(const char *)buf != '\0') {
        return 0;
    }

    fi.write_hook = NULL;
    return 1;
}

/*!
 * @brief A session that fails to send its connection over the reconnect pair
 *        answers AFPERR_MISC and shuts its end, which ends the old session's
 *        wait though the master keeps a copy of it
 *
 * @returns 0, -1, or TEST_SKIP without loopback or the fault injector
 */
static int utest_dsi_handoff_unsent_shuts_pair(const struct vol *vol)
{
    uint8_t frame[DSI_BLOCKSIZ + DSP_HANDOFF_LEN];
    const uint32_t tklen = htonl(SESSIONTOKEN_LEN);
    const uint16_t id = htons(9);
    uint8_t handoff[SESSIONTOKEN_LEN + sizeof(id)] = { 0 };
    const struct dsp_reply failed = { DSIFUNC_CMD, 9, AFPERR_MISC };
    AFPCmd handler = postauth_switch[AFP_DISCTOLDSESS];
    struct pollfd shut = { .fd = -1, .events = POLLIN };
    int pair[2] = { -1, -1 };
    int ipc[2] = { -1, -1 };
    int peer = -1;
    int ret = -1;
    int err;
    char byte;
    pid_t pid;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0
            || socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        goto out;
    }

    dsi_test_frame(frame, DSIFUNC_CMD, 9, 0, DSP_HANDOFF_LEN,
                   AFP_DISCTOLDSESS);
    memcpy(frame + DSI_BLOCKSIZ + 4, &tklen, sizeof(tklen));
    memcpy(handoff + SESSIONTOKEN_LEN, &id, sizeof(id));
    postauth_switch[AFP_DISCTOLDSESS] = afp_disconnect;
    fi.write_hook = dsp_connection_unsent;
    pid = dsi_test_serve_as(&obj, DSP_USER, ipc[1], 0, &peer);
    err = errno;
    fi.write_hook = NULL;
    postauth_switch[AFP_DISCTOLDSESS] = handler;
    close(ipc[1]);
    ipc[1] = -1;

    if (pid == -1) {
        ret = dsi_test_no_loopback(err) ? TEST_SKIP : -1;
        goto out;
    }

    /* pair[1] stays open here, as the master's copy */
    shut.fd = pair[0];

    if (write(peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
            && dsp_ipc_sent(ipc[0], IPC_DISCOLDSESSION, handoff,
                            sizeof(handoff), NULL)
            && ipc_pass(ipc[0], IPC_PASS_HANDOFF, 0, pair[1]) == 0
            && dsp_reply_is(peer, &failed) && poll(&shut, 1, 3000) == 1
            && read(pair[0], &byte, 1) == 0) {
        ret = 0;
    }

    kill(pid, SIGTERM);

    if (dsi_test_reap(pid, peer) != 0) {
        ret = -1;
    }

out:

    for (int i = 0; i < 2; i++) {
        if (pair[i] >= 0) {
            close(pair[i]);
        }

        if (ipc[i] >= 0) {
            close(ipc[i]);
        }
    }

    return ret;
}

/*!
 * @brief A disconnected session a termination ends logs out
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_disconnected_term_logs_out(void)
{
    return dsp_disconnected_end(false);
}

/*!
 * @brief A disconnected session whose reconnect time runs out logs out
 *
 * @returns 0, -1, or TEST_SKIP without loopback or in a build that handles
 *          no tick
 */
static int utest_dsi_disconnected_expiry_logs_out(void)
{
#ifdef DEBUGGING
    /* the build installs no handler for the tickle timer's signal */
    return TEST_SKIP;
#else
    return dsp_disconnected_end(true);
#endif
}

/* what dsp_state_logout() reports of the process state a logout runs in:
 * the working directory is the root directory, as at the volumes' close, a
 * wait for a child gets the child's status, and the signals a fault raises
 * are deliverable where a termination is blocked */
#define DSP_STATE_ROOT_DIR 1
#define DSP_STATE_CHILD 2
#define DSP_STATE_FAULTS 4

/*!
 * @brief A UAM's logout that reports on dsp_logout_fd the DSP_STATE_* bits of
 *        the process state it runs in
 */
static void dsp_state_logout(void)
{
    char cwd[MAXPATHLEN + 1];
    sigset_t blocked;
    int status = 0;
    uint8_t state = 0;
    const pid_t pid = fork();

    if (pid == 0) {
        _exit(0);
    }

    if (dsi_test_closed_in_root && getcwd(cwd, sizeof(cwd)) != NULL
            && strcmp(cwd, "/") == 0) {
        state |= DSP_STATE_ROOT_DIR;
    }

    if (pid > 0 && waitpid(pid, &status, 0) == pid) {
        state |= DSP_STATE_CHILD;
    }

    if (pthread_sigmask(SIG_BLOCK, NULL, &blocked) == 0
            && sigismember(&blocked, SIGTERM) == 1
            && !sigismember(&blocked, SIGSEGV)
            && !sigismember(&blocked, SIGBUS)
            && !sigismember(&blocked, SIGFPE)
            && !sigismember(&blocked, SIGILL)
            && !sigismember(&blocked, SIGTRAP)) {
        state |= DSP_STATE_FAULTS;
    }

    (void)!write(dsp_logout_fd, &state, sizeof(state));
}

/*!
 * @brief A logged-in session that a termination ends inside its volume, where
 *        its requests leave it, logs out in the state the DSP_STATE_* bit
 *        want names
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_logout_state(const struct vol *vol, uint8_t want)
{
    const int cwd = open(".", O_RDONLY);
    uint8_t state = 0;
    bool up;
    int peer = -1;
    int ipc[2];
    int out[2];
    int ret = -1;
    pid_t pid;

    if (cwd == -1) {
        return -1;
    }

    if (chdir(vol->v_path) == 0 && dsp_channels(ipc, out) == 0) {
        pid = dsp_logged_in(dsp_state_logout, ipc[1], out[1], &peer);

        if (pid == -1) {
            ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
        } else {
            up = dsp_running(ipc[0]);
            kill(pid, SIGTERM);

            if (dsi_test_reap(pid, peer) == 0 && up
                    && read(out[0], &state, sizeof(state)) == 1
                    && (state & want) != 0) {
                ret = 0;
            }
        }

        close(ipc[0]);
        close(out[0]);
    }

    if (fchdir(cwd) != 0) {
        ret = -1;
    }

    close(cwd);
    return ret;
}

/*!
 * @brief An FPDisconnectOldSession on a session without a DSI, as an
 *        AppleTalk session is, answers AFPERR_NOOP
 *
 * @returns 0, or -1
 */
static int utest_disconnect_needs_dsi(void)
{
    const uint32_t tklen = htonl(SESSIONTOKEN_LEN);
    char ask[DSP_HANDOFF_LEN] = { AFP_DISCTOLDSESS };
    AFPObj session = obj;
    size_t rlen = 0;
    memcpy(ask + 4, &tklen, sizeof(tklen));
    session.proto = AFPPROTO_ASP;
    session.dsi = NULL;
    return afp_disconnect(&session, ask, sizeof(ask), NULL, &rlen)
           == AFPERR_NOOP ? 0 : -1;
}

#ifndef DEBUGGING
/*!
 * @brief Tell whether the session sends a request on peer within ten
 *        seconds, as a tick does for a client that sent nothing since the
 *        last: a tickle, or the attention of a volume that changed
 */
static bool dsp_ticked(int peer)
{
    const uint16_t changed = htons(AFPATTN_NOTIFY | AFPATTN_VOLCHANGED);
    uint8_t head[DSI_BLOCKSIZ];
    uint16_t code = 0;

    if (readt(peer, head, sizeof(head), 1, 10) != (ssize_t)sizeof(head)
            || head[0] != DSIFL_REQUEST) {
        return false;
    }

    return head[1] == DSIFUNC_TICKLE
           || (head[1] == DSIFUNC_ATTN
               && readt(peer, &code, sizeof(code), 1, 10)
               == (ssize_t)sizeof(code) && code == changed);
}
#endif

/*!
 * @brief A logged-in session the timeout disconnected while idle counts the
 *        new connection's silence afresh once a reconnect takes it over, so
 *        the next tick reaches the client rather than disconnecting it again
 *
 * The session times a client out at its second tick without a request, and
 * each SIGALRM the test sends is a tick, as the tickle timer's would be.
 *
 * @returns 0, -1, or TEST_SKIP without loopback or in a build that handles
 *          no tick
 */
static int utest_dsi_reconnect_counts_ticks_afresh(void)
{
#ifdef DEBUGGING
    /* the build installs no handler for the tickle timer's signal */
    return TEST_SKIP;
#else
    struct afp_options options = obj.options;
    int newpeer = -1;
    int peer = -1;
    int ipc[2];
    int ret = -1;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    obj.options.timeout = 2;
    pid = dsi_test_serve_as(&obj, DSP_USER, ipc[1], 0, &peer);
    obj.options = options;

    if (pid == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else if (dsp_running(ipc[0])
               && kill(pid, SIGALRM) == 0 && dsp_ticked(peer)
               && kill(pid, SIGALRM) == 0 && dsp_drains(peer)
               && dsp_hand_over(pid, ipc[0], &newpeer)
               && kill(pid, SIGALRM) == 0 && dsp_ticked(newpeer)) {
        ret = 0;
    }

    if (pid != -1) {
        kill(pid, SIGTERM);

        if (dsi_test_reap(pid, peer) != 0) {
            ret = -1;
        }
    }

    if (newpeer != -1) {
        close(newpeer);
    }

    close(ipc[0]);
    close(ipc[1]);
    return ret;
#endif
}

#ifndef DEBUGGING
/* the sessions of dsp_reload_leg(): the first ends at the reload */
enum dsp_reload {
    DSP_RELOAD_PAUSED,  /*!< an AFP 3 session whose client paused */
    DSP_RELOAD_AFP2,    /*!< an AFP 2 session, whose client cannot reconnect */
    DSP_RELOAD_FORK,    /*!< an AFP 3 session with a file open */
    DSP_RELOAD_NO_TICK, /*!< an AFP 3 session that has not paused */
    DSP_RELOAD_QUEUED,  /*!< an AFP 3 session with a request waiting */
    DSP_RELOAD_LEGS
};

/*!
 * @brief One reload: a paused AFP 3 session ends at a SIGHUP, the others
 *        serve on
 *
 * SIGALRM stands for a tick, and a session checks a reload before a tick: a
 * tickle after the reload, or a request's answer, shows it serves on.
 *
 * @param[in,out] vol  test volume, which holds the open file's leg's file
 * @param[in]     leg  the session
 * @returns 0, 1 when the session ended or stayed against the rule, -1 when
 *          the setup failed, or TEST_SKIP without loopback
 */
static int dsp_reload_leg(struct vol *vol, enum dsp_reload leg)
{
    static char name[] = "dsp_reload";
    const struct dsp_reply served = { DSIFUNC_CMD, 7, AFPERR_NOOP };
    const struct afp_options options = obj.options;
    const int version = obj.afp_version;
    uint8_t req[DSI_BLOCKSIZ + 1];
    uint16_t refnum = 0;
    int peer = -1;
    int ipc[2];
    int ret = 0;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    /* the session holds its own copy of the harness's fork */
    if (leg == DSP_RELOAD_FORK
            && (createfile(&obj, vol->v_vid, DIRDID_ROOT, name) != AFP_OK
                || openfork(&obj, vol->v_vid, DIRDID_ROOT, name, OPENFORK_DATA,
                            OPENACC_RD, &refnum) != AFP_OK)) {
        close(ipc[0]);
        close(ipc[1]);
        delete (&obj, vol->v_vid, DIRDID_ROOT, name);
        return -1;
    }

    /* without server notifications a tick sends a tickle alone */
    obj.options.flags &= ~OPTION_SERVERNOTIF;
    obj.afp_version = leg == DSP_RELOAD_AFP2 ? 22 : 34;
    pid = dsi_test_serve_as(&obj, DSP_USER, ipc[1], 0, &peer);
    obj.afp_version = version;
    obj.options = options;
    dsi_test_frame(req, DSIFUNC_CMD, 7, 0, 1, 0xff);

    if (leg == DSP_RELOAD_FORK) {
        closefork(&obj, refnum);
    }

    if (pid == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else if (!dsp_running(ipc[0])) {
        ret = -1;
    } else if (leg == DSP_RELOAD_NO_TICK) {
        /* the idle session acts on the signal before the request comes */
        const struct timespec idle = { .tv_nsec = 200 * 1000 * 1000 };

        if (kill(pid, SIGHUP) != 0 || nanosleep(&idle, NULL) != 0) {
            ret = -1;
        } else if (!dsp_serves(peer, 7)) {
            ret = 1;
        }
    } else if (kill(pid, SIGALRM) != 0 || !dsp_ticked(peer)) {
        ret = -1;
    } else if (leg == DSP_RELOAD_QUEUED) {
        if (write(peer, req, sizeof(req)) != (ssize_t)sizeof(req)
                || kill(pid, SIGHUP) != 0) {
            ret = -1;
        } else if (!dsp_reply_is(peer, &served)) {
            ret = 1;
        }
    } else if (kill(pid, SIGHUP) != 0) {
        ret = -1;
    } else if (leg == DSP_RELOAD_PAUSED ? !dsp_drains(peer)
               : kill(pid, SIGALRM) != 0 || !dsp_ticked(peer)) {
        ret = 1;
    }

    if (ret == 1) {
        fprintf(stderr, "reload: session %d %s\n", (int)leg,
                leg == DSP_RELOAD_PAUSED ? "stayed" : "ended");
    }

    if (pid != -1) {
        kill(pid, SIGTERM);

        if (dsi_test_reap(pid, peer) != 0 && ret == 0) {
            ret = -1;
        }
    }

    if (leg == DSP_RELOAD_FORK) {
        delete (&obj, vol->v_vid, DIRDID_ROOT, name);
    }

    close(ipc[0]);
    close(ipc[1]);
    return ret;
}
#endif

/*!
 * @brief At a reload an AFP 3 client's session ends once its client paused;
 *        an AFP 2 one, one with a file open, one that has not paused and one
 *        with a request waiting serve on
 *
 * @param[in,out] vol  test volume
 * @returns 0, 1 when a session ended or stayed against the rule, -1 when the
 *          setup failed, or TEST_SKIP without loopback or a tick handler
 */
static int utest_dsi_reload_keeps_afp2_session(struct vol *vol)
{
#ifdef DEBUGGING
    /* the build installs no handler for the tickle timer's signal */
    return TEST_SKIP;
#else
    int ret = 0;

    for (int leg = 0; leg < DSP_RELOAD_LEGS && ret == 0; leg++) {
        ret = dsp_reload_leg(vol, (enum dsp_reload)leg);
    }

    return ret;
#endif
}

/*!
 * @brief A SIGURG with no takeover from the master leaves the session serving
 *
 * It has the signal by its first request and acts on it before the second.
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_stray_sigurg_keeps_session(void)
{
    static const struct dsp_reply first = { DSIFUNC_CMD, 8, AFPERR_NOOP };
    static const struct dsp_reply second = { DSIFUNC_CMD, 9, AFPERR_NOOP };
    uint8_t req[2][DSI_BLOCKSIZ + 1];
    int peer = -1;
    int ipc[2];
    int ret = -1;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    dsi_test_frame(req[0], DSIFUNC_CMD, 8, 0, 1, 0xff);
    dsi_test_frame(req[1], DSIFUNC_CMD, 9, 0, 1, 0xff);
    pid = dsi_test_serve_as(&obj, DSP_USER, ipc[1], 0, &peer);

    if (pid == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else if (dsp_running(ipc[0]) && kill(pid, SIGURG) == 0
               && write(peer, req[0], sizeof(req[0])) == (ssize_t)sizeof(req[0])
               && dsp_reply_is(peer, &first)
               && write(peer, req[1], sizeof(req[1])) == (ssize_t)sizeof(req[1])
               && dsp_reply_is(peer, &second)) {
        ret = 0;
    }

    if (pid != -1) {
        kill(pid, SIGTERM);

        if (dsi_test_reap(pid, peer) != 0) {
            ret = -1;
        }
    }

    close(ipc[0]);
    close(ipc[1]);
    return ret;
}

/*!
 * @brief A logged-in session that a termination reaches while its client
 *        has sent half a request header ends once the request times out
 *        after a second
 *
 * The half header follows the session's first report, so the session waits
 * in its main loop when it arrives, and the signal follows it after a pause.
 * The client end stays open, so the bound alone can end the read.
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_term_served_after_stalled_header(void)
{
    static const uint8_t half[DSI_BLOCKSIZ / 2];
    struct timespec tick = { .tv_nsec = 300 * 1000 * 1000 };
    struct afp_options options = obj.options;
    int peer = -1;
    int ipc[2];
    int ret = -1;
    pid_t pid;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ipc) != 0) {
        return -1;
    }

    obj.options.timeout = 1;
    obj.options.tickleval = 1;
    pid = dsi_test_serve_as(&obj, DSP_USER, ipc[1], 0, &peer);
    obj.options = options;

    if (pid == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else {
        if (dsp_running(ipc[0])
                && write(peer, half, sizeof(half)) == (ssize_t)sizeof(half)
                && nanosleep(&tick, NULL) == 0) {
            ret = 0;
        }

        kill(pid, SIGTERM);

        if (dsi_test_reap(pid, -1) != 0) {
            ret = -1;
        }

        close(peer);
    }

    close(ipc[0]);
    close(ipc[1]);
    return ret;
}

/*!
 * @brief An FPWrite whose client pauses between the parts of its payload,
 *        each pause shorter than the session's timeout but all of them
 *        longer, completes
 *
 * @returns 0, -1, or TEST_SKIP without loopback
 */
static int utest_dsi_slow_write_completes(struct vol *vol)
{
    static uint8_t frame[DSI_BLOCKSIZ + DSI_WROFF_FPWRITE + DSP_PAYLOAD];
    const size_t part = (sizeof(frame) - DSP_HEAD) / 5;
    struct timespec pause = { .tv_nsec = 500 * 1000 * 1000 };
    uint32_t written = htonl(DSP_PAYLOAD);
    const struct dsp_reply want = {
        DSIFUNC_WRITE, 1, AFP_OK, &written, sizeof(written)
    };
    size_t off = DSP_HEAD;
    int peer = -1;
    int ret = -1;
    pid_t pid;

    /* five half-second pauses against a timeout of one two-second tickle */
    if ((pid = dsp_write_session(vol, 0, -1, 2, false, frame, &peer)) == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else {
        if (write(peer, frame, DSP_HEAD) == DSP_HEAD) {
            while (off < sizeof(frame)
                    && nanosleep(&pause, NULL) == 0
                    && write(peer, frame + off, part) == (ssize_t)part) {
                off += part;
            }

            if (off == sizeof(frame) && shutdown(peer, SHUT_WR) == 0
                    && dsp_reply_is(peer, &want) && dsp_ends(peer)) {
                ret = 0;
            }
        }

        if (dsi_test_reap(pid, peer) != 0) {
            ret = -1;
        }
    }

    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_write");
    return ret;
}

#ifndef DEBUGGING
/* the session's ends: a held read waits on hold, and the gated tickle
 * thread reports on look, then waits on gate, before each sleep */
static int dsp_hold_fd = -1;
static int dsp_look_fd = -1;
static int dsp_gate_fd = -1;

/* the case's ends, closed in the session so the case's close ends a wait */
static int dsp_hold_peer = -1;
static int dsp_gate_peer = -1;

/* whether a look reports its process's ids, as a struct dsp_look, rather
 * than a byte */
static bool dsp_look_ids;

/*!
 * @brief readdir() hook: report a held read on dsp_hold_fd, wait up to a
 *        minute for its release or the channel's end, then end the read
 */
static void dsp_hold(void)
{
    char byte;

    if (dsp_hold_peer != -1) {
        close(dsp_hold_peer);
        dsp_hold_peer = -1;
    }

    if (write(dsp_hold_fd, "", 1) == 1) {
        (void)readt(dsp_hold_fd, &byte, 1, 1, 60);
    }

    /* the session's CNID stub has no cnid_add() for an entry an earlier case
     * left in the folder */
    fi.readdir.armed = 1;
    fi.readdir.errnum = 0;
    fi.readdir.fail_after = 0;
}

/*!
 * @brief Sleep hook: report the tickle thread ready on dsp_look_fd, then wait
 *        for the case's byte on dsp_gate_fd
 *
 * @returns 1 to skip the sleep, or 0 at the gate's end
 */
static int dsp_looked(void)
{
    char byte;

    if (dsp_gate_peer != -1) {
        close(dsp_gate_peer);
        dsp_gate_peer = -1;
    }

    if (dsp_look_ids) {
        const struct dsp_look ids = { geteuid(), getpid() };
        (void)!write(dsp_look_fd, &ids, sizeof(ids));
    } else {
        (void)!write(dsp_look_fd, "", 1);
    }

    return read(dsp_gate_fd, &byte, 1) == 1;
}

/*!
 * @brief Serve a session whose read of the root folder of vol holds on
 *        hold[1], then ends; the caller keeps hold[0]
 *
 * Every FPEnumerate of the root reads it afresh, and the held read lists no
 * entry.
 *
 * @returns the session's pid, or -1 with errno set
 */
static pid_t dsp_held_session(const struct vol *vol, int hold[2], int *peer)
{
    struct stat st;
    pid_t pid;
    int err;

    if (stat(vol->v_path, &st) != 0
            || socketpair(AF_UNIX, SOCK_STREAM, 0, hold) != 0) {
        return -1;
    }

    dsp_hold_fd = hold[1];
    dsp_hold_peer = hold[0];
    fi.readdir_hook.fn = dsp_hold;
    fi.readdir_hook.dev = st.st_dev;
    fi.readdir_hook.ino = st.st_ino;
    pid = dsi_test_serve(&obj, peer);
    err = errno;
    fi.readdir_hook.fn = NULL;
    dsp_hold_peer = -1;
    close(hold[1]);

    if (pid == -1) {
        close(hold[0]);
    }

    errno = err;
    return pid;
}

/*!
 * @brief Serve a held session whose tickle thread takes one look per byte on
 *        gate[0], ready again when it reports on look[0]
 *
 * @returns the session's pid, or -1 with errno set
 */
static pid_t dsp_gated_session(const struct vol *vol, int hold[2], int gate[2],
                               int look[2], int *peer)
{
    pid_t pid;
    int err;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, gate) != 0) {
        return -1;
    }

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, look) != 0) {
        err = errno;
        close(gate[0]);
        close(gate[1]);
        errno = err;
        return -1;
    }

    dsp_gate_fd = gate[1];
    dsp_gate_peer = gate[0];
    dsp_look_fd = look[1];
    fi.sleep_hook = dsp_looked;
    fi.sleep_min = 1;
    pid = dsp_held_session(vol, hold, peer);
    err = errno;
    fi.sleep_hook = NULL;
    dsp_gate_peer = -1;
    close(gate[1]);
    close(look[1]);

    if (pid == -1) {
        close(gate[0]);
        close(look[0]);
    }

    errno = err;
    return pid;
}

/*!
 * @brief Send request id, an FPEnumerate of the root folder of vol, on peer,
 *        and tell whether the socket took it
 */
static bool dsp_list(int peer, uint16_t id, const struct vol *vol)
{
    const cnid_t did = DIRDID_ROOT;
    const uint16_t fbitmap = htons(1 << FILPBIT_FNUM);
    const uint16_t dbitmap = htons(1 << DIRPBIT_DID);
    const uint16_t count = htons(1);
    const uint16_t start = htons(1);
    const uint16_t most = htons(1024);
    uint8_t frame[DSI_BLOCKSIZ + 20];
    uint8_t *p = frame + DSI_BLOCKSIZ + 2;
    size_t len = dsi_test_frame(frame, DSIFUNC_CMD, id, 0, 20, AFP_ENUMERATE);
    memcpy(p, &vol->v_vid, sizeof(vol->v_vid));
    memcpy(p + 2, &did, sizeof(did));
    memcpy(p + 6, &fbitmap, sizeof(fbitmap));
    memcpy(p + 8, &dbitmap, sizeof(dbitmap));
    memcpy(p + 10, &count, sizeof(count));
    memcpy(p + 12, &start, sizeof(start));
    memcpy(p + 14, &most, sizeof(most));
    /* a long name of length 0: the folder itself */
    p[16] = 2;
    return write(peer, frame, len) == (ssize_t)len;
}

/*! @brief Wait up to thirty seconds for a byte on fd */
static bool dsp_byte_comes(int fd)
{
    char byte;
    return readt(fd, &byte, 1, 1, 30) == 1;
}

/*! @brief Release the read held on hold */
static void dsp_release(int hold)
{
    (void)!write(hold, "", 1);
}

/*! @brief Tell whether head is the whole header of a server's tickle */
static bool dsp_is_tickle(const uint8_t *head)
{
    uint8_t expect[DSI_BLOCKSIZ];
    dsi_test_header(expect, DSIFUNC_TICKLE, 0, 0, 0);
    /* any request ID */
    memcpy(expect + 2, head + 2, sizeof(uint16_t));
    return memcmp(head, expect, sizeof(expect)) == 0;
}

/*!
 * @brief Read the next header on peer into head, waiting up to thirty
 *        seconds, and tell whether it is a tickle's
 */
static bool dsp_tickle_comes(int peer, uint8_t *head)
{
    return readt(peer, head, DSI_BLOCKSIZ, 1, 30) == DSI_BLOCKSIZ
           && dsp_is_tickle(head);
}

/*!
 * @brief Tell whether the reply to request id, an empty listing's, comes next
 *        on peer
 */
static bool dsp_listing_comes(int peer, uint16_t id)
{
    const struct dsp_reply empty = { DSIFUNC_CMD, id, AFPERR_NOOBJ, NULL, 0 };
    return dsp_reply_is(peer, &empty);
}

/*!
 * @brief Send request id, an FPZzzzz with flags, on peer, and tell whether
 *        its reply comes
 */
static bool dsp_zzzzz(int peer, uint16_t id, uint32_t flags)
{
    /* the data is the hours the session keeps a sleeping client */
    const struct dsp_reply slept = { DSIFUNC_CMD, id, AFP_OK, NULL, 4 };
    uint8_t frame[DSI_BLOCKSIZ + 6];
    uint8_t got[DSI_BLOCKSIZ + 4];
    uint32_t nflags = htonl(flags);
    size_t len = dsi_test_frame(frame, DSIFUNC_CMD, id, 0, 6, AFP_ZZZZZ);
    memcpy(frame + DSI_BLOCKSIZ + 2, &nflags, sizeof(nflags));
    return write(peer, frame, len) == (ssize_t)len
           && readt(peer, got, sizeof(got), 1, 30) == (ssize_t)sizeof(got)
           && dsp_head_is_reply(got, &slept);
}

/*!
 * @brief Let the gated tickle thread take one look, and wait until it is
 *        ready again, any tickle of that look sent
 */
static bool dsp_look(int gate, int look)
{
    return write(gate, "", 1) == 1 && dsp_byte_comes(look);
}

/*!
 * @brief Close a gated session's case ends, which releases a held read, and
 *        reap the session
 *
 * @returns ret, or -1 when the reap fails
 */
static int dsp_gated_end(pid_t pid, int peer, int hold, int gate, int look,
                         int ret)
{
    close(hold);
    close(gate);
    close(look);
    return dsi_test_reap(pid, peer) == 0 ? ret : -1;
}

/*!
 * @brief A long directory read gets no tickle, then its reply, in a session
 *        asleep or in one whose socket has no room
 *
 * @returns 0, -1, or TEST_SKIP without loopback, the preload's readdir(),
 *          sleep or poll() hook
 */
static int dsp_untickled(const struct vol *vol, bool asleep)
{
    const AFPCmd zzzzz = postauth_switch[AFP_ZZZZZ];
    const uint16_t id = asleep ? 2 : 1;
    int gate[2];
    int look[2];
    int hold[2];
    int peer = -1;
    int ret = -1;
    pid_t pid;

    if (!test_capability(TEST_CAP_READDIR_HOOK, vol)
            || !test_capability(TEST_CAP_SLEEP_HOOK, vol)
            || (!asleep && !test_capability(TEST_CAP_POLL_FULL, vol))) {
        return TEST_SKIP;
    }

    /* a login installs FPZzzzz; the session here has none */
    postauth_switch[AFP_ZZZZZ] = afp_zzzzz;
    fi.poll_full = !asleep;
    pid = dsp_gated_session(vol, hold, gate, look, &peer);
    fi.poll_full = 0;
    postauth_switch[AFP_ZZZZZ] = zzzzz;

    if (pid == -1) {
        return dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    }

    if (dsp_byte_comes(look[0])
            && (!asleep || dsp_zzzzz(peer, 1, AFPZZZ_EXT_SLEEP))
            && dsp_list(peer, id, vol) && dsp_byte_comes(hold[0])
            && dsp_look(gate[0], look[0]) && dsp_look(gate[0], look[0])) {
        dsp_release(hold[0]);

        if (dsp_listing_comes(peer, id)) {
            ret = 0;
        }
    }

    return dsp_gated_end(pid, peer, hold[0], gate[0], look[0], ret);
}
#endif /* DEBUGGING */

/*!
 * @brief A directory read that runs long gets tickles, then its reply
 *
 * @returns 0, -1, or TEST_SKIP without loopback, the preload's readdir() or
 *          sleep hook, or a tickle thread
 */
static int utest_dsi_long_listing_tickles(const struct vol *vol)
{
#ifdef DEBUGGING
    return TEST_SKIP;
#else
    uint8_t head[DSI_BLOCKSIZ];
    int gate[2];
    int look[2];
    int hold[2];
    int peer = -1;
    int ret = -1;
    pid_t pid;

    if (!test_capability(TEST_CAP_READDIR_HOOK, vol)
            || !test_capability(TEST_CAP_SLEEP_HOOK, vol)) {
        return TEST_SKIP;
    }

    pid = dsp_gated_session(vol, hold, gate, look, &peer);

    if (pid == -1) {
        return dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    }

    if (dsp_byte_comes(look[0]) && dsp_list(peer, 1, vol)
            && dsp_byte_comes(hold[0]) && dsp_look(gate[0], look[0])
            && dsp_look(gate[0], look[0]) && dsp_tickle_comes(peer, head)) {
        dsp_release(hold[0]);

        if (dsp_listing_comes(peer, 1)) {
            ret = 0;
        }
    }

    return dsp_gated_end(pid, peer, hold[0], gate[0], look[0], ret);
#endif
}

/*!
 * @brief A directory read that ends within the tickle's 2 s settle gets no
 *        tickle
 *
 * @returns 0, -1, or TEST_SKIP without loopback, the preload's readdir() or
 *          sleep hook, or a tickle thread
 */
static int utest_dsi_short_listing_no_tickle(const struct vol *vol)
{
#ifdef DEBUGGING
    return TEST_SKIP;
#else
    int gate[2];
    int look[2];
    int hold[2];
    int peer = -1;
    int ret = -1;
    pid_t pid;

    if (!test_capability(TEST_CAP_READDIR_HOOK, vol)
            || !test_capability(TEST_CAP_SLEEP_HOOK, vol)) {
        return TEST_SKIP;
    }

    pid = dsp_gated_session(vol, hold, gate, look, &peer);

    if (pid == -1) {
        return dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    }

    if (dsp_byte_comes(look[0]) && dsp_list(peer, 1, vol)
            && dsp_byte_comes(hold[0]) && dsp_look(gate[0], look[0])) {
        dsp_release(hold[0]);

        if (dsp_listing_comes(peer, 1) && dsp_look(gate[0], look[0])
                && shutdown(peer, SHUT_WR) == 0 && dsp_ends(peer)) {
            ret = 0;
        }
    }

    return dsp_gated_end(pid, peer, hold[0], gate[0], look[0], ret);
#endif
}

/*!
 * @brief A long directory read of a session in extended sleep gets no tickle
 *
 * @returns 0, -1, or TEST_SKIP without loopback, the preload's readdir() or
 *          sleep hook, or a tickle thread
 */
static int utest_dsi_no_tickle_asleep(const struct vol *vol)
{
#ifdef DEBUGGING
    return TEST_SKIP;
#else
    return dsp_untickled(vol, true);
#endif
}

/*!
 * @brief With no room on the socket, a long directory read gets no tickle,
 *        and its reply comes
 *
 * @returns 0, -1, or TEST_SKIP without loopback, the preload's readdir(),
 *          sleep or poll() hook, or a tickle thread
 */
static int utest_dsi_no_tickle_without_room(const struct vol *vol)
{
#ifdef DEBUGGING
    return TEST_SKIP;
#else
    return dsp_untickled(vol, false);
#endif
}

/*!
 * @brief A tickle the socket takes a few bytes at a time reaches the client
 *        whole, then the reply
 *
 * @returns 0, -1, or TEST_SKIP without loopback, the preload's readdir(),
 *          sleep or send() hook, or a tickle thread
 */
static int utest_dsi_cut_tickle_finished(const struct vol *vol)
{
#if defined(DEBUGGING) || !defined(__linux__)
    return TEST_SKIP;
#else
    uint8_t head[DSI_BLOCKSIZ];
    int gate[2];
    int look[2];
    int hold[2];
    int peer = -1;
    int ret = -1;
    pid_t pid;

    if (!test_capability(TEST_CAP_READDIR_HOOK, vol)
            || !test_capability(TEST_CAP_SLEEP_HOOK, vol)) {
        return TEST_SKIP;
    }

    fi.send_max = 10;
    pid = dsp_gated_session(vol, hold, gate, look, &peer);
    fi.send_max = 0;

    if (pid == -1) {
        return dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    }

    /* read after the release, so a cut frame shows as a header of two */
    if (dsp_byte_comes(look[0]) && dsp_list(peer, 1, vol)
            && dsp_byte_comes(hold[0]) && dsp_look(gate[0], look[0])
            && dsp_look(gate[0], look[0])) {
        dsp_release(hold[0]);

        if (dsp_tickle_comes(peer, head) && dsp_listing_comes(peer, 1)) {
            ret = 0;
        }
    }

    return dsp_gated_end(pid, peer, hold[0], gate[0], look[0], ret);
#endif
}

#ifndef DEBUGGING
/*!
 * @brief dsp_login() as uid 1, its tickle thread's first look reported with
 *        its process's ids, which name the worker, and then held
 *
 * @param[in] end  how the session ends
 * @returns dsp_login()'s result, or -1 when the fixture failed
 */
static int dsp_login_with_look(enum dsp_end end)
{
    int gate[2];
    int look[2];
    int ret;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, gate) != 0) {
        return -1;
    }

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, look) != 0) {
        close(gate[0]);
        close(gate[1]);
        return -1;
    }

    dsp_gate_fd = gate[1];
    dsp_gate_peer = gate[0];
    dsp_look_fd = look[1];
    dsp_login_look = look[0];
    dsp_look_ids = true;
    fi.sleep_hook = dsp_looked;
    fi.sleep_min = 1;
    ret = dsp_login(1, false, AFP_OK, end);
    fi.sleep_hook = NULL;
    dsp_look_ids = false;
    dsp_login_look = -1;
    dsp_gate_peer = -1;
    close(gate[0]);
    close(gate[1]);
    close(look[0]);
    close(look[1]);
    return ret;
}
#endif

/*!
 * @brief A login from root starts the tickle thread in the worker, after the
 *        drop of root
 *
 * The worker, not its parent, runs the slow disk operations.
 *
 * @returns 0, -1, or TEST_SKIP without loopback, root, the preload's sleep
 *          hook or a tickle thread
 */
static int utest_login_worker_tickles(const struct vol *vol)
{
#ifdef DEBUGGING
    return TEST_SKIP;
#else

    if (getuid() != 0 || !test_capability(TEST_CAP_SLEEP_HOOK, vol)) {
        return TEST_SKIP;
    }

    return dsp_login_with_look(DSP_BYE);
#endif
}

/*!
 * @brief A session whose signal pipe can no longer wake it ends at once
 *
 * A child of the harness sets the pipe up and starts the session, so the
 * sessions of later tests make their own pipe, as afpd's do; its verdict
 * comes down a pipe, as valgrind rewrites the exit status of a child that
 * holds the harness's memory.
 *
 * @returns 0, 1 when the session keeps the connection, -1, or TEST_SKIP
 *          without loopback
 */
static int utest_dsi_dead_signal_pipe_ends_session(void)
{
    int res[2];
    signed char verdict = -1;
    pid_t helper;

    if (pipe(res) != 0) {
        return -1;
    }

    fflush(NULL);

    if ((helper = fork()) == 0) {
        int peer = -1;
        int q[2];
        signed char r = -1;
        pid_t pid;
        close(res[0]);

        /* the session inherits a read end without a writer, which polls
         * POLLHUP */
        if (atalk_sigpipe_init() == 0 && pipe(q) == 0) {
            close(q[1]);
            dup2(q[0], atalk_sigpipe_readfd());
            close(q[0]);

            if ((pid = dsi_test_serve(&obj, &peer)) == -1) {
                r = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
            } else {
                r = dsp_drains(peer) ? 0 : 1;

                if (dsi_test_reap(pid, peer) != 0) {
                    r = -1;
                }
            }
        }

        _exit(write(res[1], &r, 1) == 1 ? 0 : 1);
    }

    close(res[1]);

    if (helper > 0) {
        if (read(res[0], &verdict, 1) != 1) {
            verdict = -1;
        }

        (void)dsi_test_reap(helper, -1);
    }

    close(res[0]);
    return verdict;
}

/*!
 * @brief A write that comes within the second a session's mark wrote the
 *        root reaches the root once that second has passed, with no
 *        further request
 *
 * @returns 0, 1 while the root keeps its stamp from before the writes, -1,
 *          or TEST_SKIP without loopback or for a root written before both
 *          writes were on disk, which leaves no due write to wait for
 */
static int utest_dsi_due_mark_written(struct vol *vol)
{
    static uint8_t frame[2][DSI_BLOCKSIZ + DSI_WROFF_FPWRITE + DSP_PAYLOAD];
    const uint32_t offset = htonl(DSP_PAYLOAD);
    struct timespec tick = { .tv_nsec = 10 * 1000 * 1000 };
    struct timespec marked = { 0 };
    struct timespec last;
    struct stat st;
    int peer = -1;
    int ret = -1;
    pid_t pid;

    /* the file's create marks a fresh second, and both writes fall in it */
    if (next_second(vol->v_path) != 0) {
        return -1;
    }

    if ((pid = dsp_write_session(vol, 0, -1, 10, false, frame[0],
                                 &peer)) == -1) {
        ret = dsi_test_no_loopback(errno) ? TEST_SKIP : -1;
    } else {
        /* the same write as the next request, at the next offset */
        memcpy(frame[1], frame[0], sizeof(frame[1]));
        dsi_test_header(frame[1], DSIFUNC_WRITE, 2, DSI_WROFF_FPWRITE,
                        DSI_WROFF_FPWRITE + DSP_PAYLOAD);
        memcpy(frame[1] + DSI_BLOCKSIZ + 4, &offset, sizeof(offset));

        if (stat(vol->v_path, &st) == 0) {
            /* the root's stamp before the writes */
            marked = atalk_stat_mtime_timespec(&st);

            if (write(peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
                    && dsp_written(vol, 2 * DSP_PAYLOAD)
                    && stat(vol->v_path, &st) == 0) {
                last = atalk_stat_mtime_timespec(&st);
                /* a root written already: a write in a later second, or a
                 * due write made before this check */
                ret = last.tv_sec == marked.tv_sec
                      && last.tv_nsec == marked.tv_nsec ? 1 : TEST_SKIP;
            }
        }

        /* the session writes the root within three seconds */
        for (int i = 0; i < 300 && ret == 1; i++) {
            nanosleep(&tick, NULL);

            if (stat(vol->v_path, &st) == 0) {
                last = atalk_stat_mtime_timespec(&st);
                ret = last.tv_sec != marked.tv_sec
                      || last.tv_nsec != marked.tv_nsec ? 0 : 1;
            }
        }

        if (dsi_test_reap(pid, peer) != 0) {
            ret = -1;
        }
    }

    delete (&obj, vol->v_vid, DIRDID_ROOT, "dsp_write");
    return ret;
}

#ifndef HAVE_EAFD
#define LR_SIDECAR (ADEDOFF_FINDERI_OSX + ADEDLEN_FINDERI + 32 + 100)

/*!
 * @brief FPDelete of a file whose ._ sidecar is the first len bytes of one
 *        that records 100 bytes of resource fork at roff, behind a
 *        FinderInfo of filen bytes at 50
 *
 * @returns 0 when the file and its sidecar are gone, -1 when not
 */
static int lr_delete(struct vol *vol, uint32_t roff, uint32_t filen,
                     size_t len)
{
    const uint32_t entry[] = {
        ADEID_RFORK, roff, 100,
        ADEID_FINDERI, ADEDOFF_FINDERI_OSX, filen,
    };
    uint8_t sidecar[LR_SIDECAR] = { 0 };
    const char *name = "lowrfork";
    char data[MAXPATHLEN + 1];
    char path[MAXPATHLEN + 1];
    struct stat st;
    int ret = -1;
    pack_appledouble(sidecar, entry, 2);
    snprintf(data, sizeof(data), "%s/%s", vol->v_path, name);
    snprintf(path, sizeof(path), "%s/._%s", vol->v_path, name);

    if (createfile(&obj, vol->v_vid, DIRDID_ROOT, name) != AFP_OK) {
        return -1;
    }

    if (write_disk_file(path, sidecar, len) == 0
            && delete (&obj, vol->v_vid, DIRDID_ROOT, name) == AFP_OK
            && stat(path, &st) == -1 && stat(data, &st) == -1) {
        ret = 0;
    }

    unlink(path);
    unlink(data);
    return ret;
}
#endif

/*!
 * @brief FPDelete of a file whose ._ sidecar no reader or writer opens as it
 *        is deletes the file and the sidecar: a resource fork recorded below
 *        offset 82, a FinderInfo that needs converting, an empty sidecar
 */
static int utest_delete_file_whatever_sidecar_holds(struct vol *vol)
{
#ifdef HAVE_EAFD
    /* the resource fork is a native stream, which no ._ file holds */
    return TEST_SKIP;
#else

    /* without EAs the volume keeps AppleDouble v2, with no ._ file */
    if (vol->v_adouble != AD_VERSION_EA) {
        return TEST_SKIP;
    }

    /* the fork at 70, inside the canonical FinderInfo at 50; at 50, inside
     * a 64-byte FinderInfo; at 114, right after it; then no header at all */
    return lr_delete(vol, ADEDOFF_FINDERI_OSX + 20, ADEDLEN_FINDERI,
                     LR_SIDECAR) == 0
           && lr_delete(vol, ADEDOFF_FINDERI_OSX, ADEDLEN_FINDERI + 32,
                        LR_SIDECAR) == 0
           && lr_delete(vol, ADEDOFF_FINDERI_OSX + ADEDLEN_FINDERI + 32,
                        ADEDLEN_FINDERI + 32, LR_SIDECAR) == 0
           && lr_delete(vol, 0, 0, 0) == 0 ? 0 : -1;
#endif
}

/*!
 * @brief Closing an empty resource fork after a path request in another
 *        folder deletes the fork's own ._ sidecar, and a same-named file's
 *        in that folder keeps its resource fork
 */
static int utest_closefork_empty_sidecar_own_folder(struct vol *vol)
{
#ifdef HAVE_EAFD
    /* the resource fork is a native stream, which no ._ file holds */
    return TEST_SKIP;
#else
    const uint16_t rw = OPENACC_RD | OPENACC_WR;
    char own[MAXPATHLEN + 1];
    char other[MAXPATHLEN + 1];
    struct stat before;
    struct stat st;
    cnid_t xdid = 0;
    cnid_t ydid = 0;
    uint16_t xfork;
    uint16_t yfork;
    int ret = -1;

    /* without EAs the volume keeps AppleDouble v2, with no ._ file */
    if (vol->v_adouble != AD_VERSION_EA) {
        return TEST_SKIP;
    }

    snprintf(own, sizeof(own), "%s/sidecar_x/._doc", vol->v_path);
    snprintf(other, sizeof(other), "%s/sidecar_y/._doc", vol->v_path);

    /* afp_createdir() leaves curdir in the directory it made */
    if (createdir(&obj, vol->v_vid, DIRDID_ROOT, "sidecar_x") == AFP_OK) {
        xdid = curdir->d_did;
    }

    if (createdir(&obj, vol->v_vid, DIRDID_ROOT, "sidecar_y") == AFP_OK) {
        ydid = curdir->d_did;
    }

    /* doc in y with a resource fork of 100 bytes */
    if (xdid != 0 && ydid != 0
            && createfile(&obj, vol->v_vid, xdid, "doc") == AFP_OK
            && createfile(&obj, vol->v_vid, ydid, "doc") == AFP_OK
            && openfork(&obj, vol->v_vid, ydid, "doc", OPENFORK_RSCS, rw,
                        &yfork) == AFP_OK) {
        ret = setforkparams(&obj, yfork, 100) == AFP_OK ? 0 : -1;
        closefork(&obj, yfork);
    }

    /* doc's empty resource fork in x, open across a request in y */
    if (ret == 0 && stat(other, &before) == 0
            && openfork(&obj, vol->v_vid, xdid, "doc", OPENFORK_RSCS, rw,
                        &xfork) == AFP_OK) {
        ret = getfiledirparms(&obj, vol->v_vid, ydid, "doc") == AFP_OK
              && closefork(&obj, xfork) == AFP_OK ? 0 : -1;

        if (ret == 0) {
            ret = stat(other, &st) == 0 && st.st_size == before.st_size
                  && stat(own, &st) == -1 ? 0 : 1;
        }
    } else {
        ret = -1;
    }

    delete (&obj, vol->v_vid, xdid, "doc");
    delete (&obj, vol->v_vid, ydid, "doc");
    delete (&obj, vol->v_vid, DIRDID_ROOT, "sidecar_x");
    delete (&obj, vol->v_vid, DIRDID_ROOT, "sidecar_y");
    return ret;
#endif
}

/*!
 * @brief An FPWrite over AppleTalk for count bytes whose data the fault
 *        interposer's asp_wrtcont() answers, failing with errnum or, for
 *        errnum 0, handing back the whole reply buffer
 *
 * @returns 0 when the reply is AFPERR_MISC for the failure and AFPERR_PARAM
 *          for the longer data, strict locking took and cleared the count's
 *          range and the fork is still empty, -1 when not, TEST_SKIP without
 *          AppleTalk, a shared libatalk or the preload
 */
static int asp_write_refused(struct vol *vol, uint32_t count, int errnum)
{
#if defined(NO_DDP) || !defined(AFPDTEST_SHARED_LIBATALK)
    return TEST_SKIP;
#else
    const struct ofork *of;
    char rbuf[DSI_BLOCKSIZ];
    uint8_t req[12] = { 0 };
    uint32_t count_be = htonl(count);
    size_t rbuflen = sizeof(rbuf);
    uint16_t refnum = 0;
    AFPObj o = obj;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (createfile(&obj, vol->v_vid, DIRDID_ROOT, "asp_write") != AFP_OK) {
        return -1;
    }

    if (openfork(&obj, vol->v_vid, DIRDID_ROOT, "asp_write", OPENFORK_DATA,
                 OPENACC_RD | OPENACC_WR, &refnum) != AFP_OK) {
        delete (&obj, vol->v_vid, DIRDID_ROOT, "asp_write");
        return -1;
    }

    /* FPWrite: command, flag, fork, offset 0, count */
    req[0] = AFP_WRITE;
    memcpy(req + 2, &refnum, sizeof(refnum));
    memcpy(req + 8, &count_be, sizeof(count_be));
    o.proto = AFPPROTO_ASP;
    o.dsi = NULL;
    o.options.flags |= OPTION_STRICT_LOCKING;
    fault_inject_reset();
    fi.fcntl_watch = 1;
    fi.asp_wrtcont.armed = errnum != 0;
    fi.asp_wrtcont.errnum = errnum;
    fi.asp_wrtcont_fill = errnum == 0;

    if (afp_write(&o, (char *)req, sizeof(req), rbuf, &rbuflen)
            == (errnum != 0 ? AFPERR_MISC : AFPERR_PARAM)
            && fi.setlk_calls == 2 && fi.lock_last_type == F_UNLCK
            && fi.lock_last_start == 0 && fi.lock_last_len == count
            && (of = of_find(refnum)) != NULL
            && ad_size(of->of_ad, ADEID_DFORK) == 0) {
        ret = 0;
    }

    fault_inject_reset();
    closefork(&obj, refnum);
    delete (&obj, vol->v_vid, DIRDID_ROOT, "asp_write");
    return ret;
#endif
}

/*!
 * @brief An FPWrite over AppleTalk whose data fails to arrive clears the
 *        write lock strict locking took for its range
 */
static int utest_write_fork_asp_failure_unlocks(struct vol *vol)
{
    return asp_write_refused(vol, 100, EIO);
}

/*!
 * @brief An FPWrite over AppleTalk whose data is longer than its ReqCount is
 *        refused before any byte is written
 */
static int utest_write_fork_asp_over_count_refused(struct vol *vol)
{
    return asp_write_refused(vol, 1, 0);
}

#define GI_REPLY 4624
#define GI_ICON  8192
#define GI_SMALL 64
#define GI_PART  1024
/* more than the reply buffer holds and less than the icon */
#define GI_OVER  6000
#define GI_REQ   16
#define GI_INFO  10
#define GI_ENTRY 12

/*! @brief Pack an icon file entry's header: tag, file type, icon type, pad,
 *         the size of the bits after it */
static void gi_entry(uint8_t *entry, uint8_t itype, uint16_t size)
{
    uint16_t size_be = htons(size);
    memset(entry, 0, GI_ENTRY);
    memcpy(entry + 4, "ICN#", 4);
    entry[8] = itype;
    memcpy(entry + 10, &size_be, sizeof(size_be));
}

/*! @brief Pack an FPGetIcon request: command, pad, volume, creator, file
 *         type, icon type, pad, size */
static void gi_req(uint8_t *req, const struct vol *vol, const uint8_t *creator,
                   uint8_t itype, uint16_t size)
{
    uint16_t size_be = htons(size);
    memset(req, 0, GI_REQ);
    req[0] = AFP_GETICON;
    memcpy(req + 2, &vol->v_vid, sizeof(vol->v_vid));
    memcpy(req + 4, creator, 4);
    memcpy(req + 8, "ICN#", 4);
    req[12] = itype;
    memcpy(req + 14, &size_be, sizeof(size_be));
}

/*! @brief Pack an FPGetIconInfo request: command, pad, volume, creator,
 *         index */
static void gi_info(uint8_t *info, const struct vol *vol,
                    const uint8_t *creator, uint16_t index)
{
    uint16_t index_be = htons(index);
    memset(info, 0, GI_INFO);
    info[0] = AFP_GTICNINFO;
    memcpy(info + 2, &vol->v_vid, sizeof(vol->v_vid));
    memcpy(info + 4, creator, 4);
    memcpy(info + 8, &index_be, sizeof(index_be));
}

/*!
 * @brief Does FPGetIconInfo on the session o with the request in info return
 *        the entry? The reply length goes in as the dispatcher sets it
 */
static int gi_info_is(AFPObj *o, uint8_t *info, const uint8_t *entry)
{
    char rbuf[GI_REPLY];
    size_t rbuflen = GI_REPLY;
    return afp_geticoninfo(o, (char *)info, GI_INFO, rbuf, &rbuflen)
           == AFP_OK
           && rbuflen == GI_ENTRY && memcmp(rbuf, entry, GI_ENTRY) == 0;
}

/*!
 * @brief Create the creator's icon file, empty, in the volume's desktop
 *        database, where iconopen() looks for it
 *
 * @returns its descriptor, or -1; *path names it
 */
static int gi_icon_file(const struct vol *vol, uint8_t *creator, char **path)
{
    char dir[MAXPATHLEN + 1];
    snprintf(dir, sizeof(dir), "%s/" APPLEDESKTOP, vol->v_dbpath);
    (void)mkdir(dir, 0700);
    *path = dtfile(vol, creator, ".icon");
    snprintf(dir, sizeof(dir), "%s", *path);
    *strrchr(dir, '/') = '\0';
    (void)mkdir(dir, 0700);
    return open(*path, O_RDWR | O_CREAT | O_TRUNC, 0600);
}

/*! @brief Append an icon to the icon file: its entry header, then size bytes
 *         of fill */
static int gi_store(int fd, uint8_t itype, uint16_t size, int fill)
{
    static char bits[GI_ICON];
    uint8_t entry[GI_ENTRY];
    gi_entry(entry, itype, size);
    memset(bits, fill, size);
    return write(fd, entry, sizeof(entry)) == (ssize_t)sizeof(entry)
           && write(fd, bits, size) == (ssize_t)size ? 0 : -1;
}

/*!
 * @brief FPGetIcon whose read is larger than the reply buffer fails and
 *        writes nothing past the buffer, sized as an ASP session's, and
 *        FPGetIconInfo then returns the second entry, as after FPGetIcon of
 *        part of the icon
 */
static int utest_geticon_within_reply_buffer(struct vol *vol)
{
    static char rbuf[GI_REPLY + GI_ICON];
    static const char zero[GI_ICON];
    char bits[GI_PART];
    uint8_t creator[4] = { 'S', 'F', 'g', 'i' };
    uint8_t entry2[GI_ENTRY];
    uint8_t req[GI_REQ];
    uint8_t part[GI_REQ];
    uint8_t info2[GI_INFO];
    size_t rbuflen = GI_REPLY;
    char *path;
    int fd;
    int ret = -1;

    if ((fd = gi_icon_file(vol, creator, &path)) == -1) {
        return -1;
    }

    gi_entry(entry2, 2, GI_SMALL);
    gi_req(req, vol, creator, 1, GI_OVER);
    gi_req(part, vol, creator, 1, GI_PART);
    gi_info(info2, vol, creator, 2);
    memset(bits, 0xa5, sizeof(bits));
    memset(rbuf, 0, sizeof(rbuf));

    if (gi_store(fd, 1, GI_ICON, 0xa5) == 0
            && gi_store(fd, 2, GI_SMALL, 0x5a) == 0
            && afp_geticon(&obj, (char *)req, sizeof(req), rbuf,
                           &rbuflen) == AFPERR_PARAM
            && rbuflen == 0
            && memcmp(rbuf + GI_REPLY, zero, sizeof(zero)) == 0
            && gi_info_is(&obj, info2, entry2)) {
        rbuflen = GI_REPLY;

        if (afp_geticon(&obj, (char *)part, sizeof(part), rbuf,
                        &rbuflen) == AFP_OK
                && rbuflen == GI_PART
                && memcmp(rbuf, bits, GI_PART) == 0
                && gi_info_is(&obj, info2, entry2)) {
            ret = 0;
        }
    }

    close(fd);
    unlink(path);
    return ret;
}

/*!
 * @brief FPGetIconInfo returns the entry each index names, for the same index
 *        asked again as well, and AFPERR_NOITEM past the last whole entry,
 *        a header whose bits the file cuts short being none, which FPGetIcon
 *        does not find either
 */
static int utest_geticoninfo_walks_by_index(struct vol *vol)
{
    uint8_t creator[4] = { 'S', 'F', 'g', 'w' };
    uint8_t entry[GI_ENTRY];
    uint8_t entry2[GI_ENTRY];
    uint8_t cut[GI_ENTRY];
    uint8_t info1[GI_INFO];
    uint8_t info2[GI_INFO];
    uint8_t info3[GI_INFO];
    uint8_t req3[GI_REQ];
    char rbuf[GI_REPLY];
    size_t rbuflen = GI_REPLY;
    size_t iconlen = GI_REPLY;
    char *path;
    int fd;
    int ret = -1;

    if ((fd = gi_icon_file(vol, creator, &path)) == -1) {
        return -1;
    }

    gi_entry(entry, 1, GI_ICON);
    gi_entry(entry2, 2, GI_SMALL);
    gi_entry(cut, 3, GI_SMALL);
    gi_info(info1, vol, creator, 1);
    gi_info(info2, vol, creator, 2);
    gi_info(info3, vol, creator, 3);
    gi_req(req3, vol, creator, 3, GI_SMALL);

    if (gi_store(fd, 1, GI_ICON, 0xa5) == 0
            && gi_store(fd, 2, GI_SMALL, 0x5a) == 0
            && write(fd, cut, sizeof(cut)) == (ssize_t)sizeof(cut)
            && gi_info_is(&obj, info1, entry)
            && gi_info_is(&obj, info1, entry)
            && gi_info_is(&obj, info2, entry2)
            && gi_info_is(&obj, info1, entry)
            && afp_geticoninfo(&obj, (char *)info3, GI_INFO, rbuf, &rbuflen)
            == AFPERR_NOITEM
            && afp_geticon(&obj, (char *)req3, GI_REQ, rbuf, &iconlen)
            == AFPERR_NOITEM) {
        ret = 0;
    }

    close(fd);
    unlink(path);
    return ret;
}

/* the fault an icon call meets in the icon file: its open fails, its first
 * or second read or lseek() fails, or its reads stop at GI_SMALL bytes or
 * short of a header */
enum gi_fault {
    GI_OPEN_FAILS,
    GI_READ1_FAILS,
    GI_READ2_FAILS,
    GI_READ_SHORT,
    GI_HEADER_SHORT,
    GI_SEEK1_FAILS,
    GI_SEEK2_FAILS
};

/*! @brief Arm the fault interposer for the fault and nothing else */
static void gi_arm(enum gi_fault fault)
{
    fault_inject_reset();

    switch (fault) {
    case GI_OPEN_FAILS:
        fi.open_armed = 1;
        fi.open_errno = EACCES;
        break;

    case GI_READ1_FAILS:
        fi.read.armed = 1;
        fi.read.errnum = EIO;
        break;

    case GI_READ2_FAILS:
        fi.read.armed = 1;
        fi.read.fail_after = 1;
        fi.read.errnum = EIO;
        break;

    case GI_READ_SHORT:
        fi.read_max = GI_SMALL;
        break;

    case GI_HEADER_SHORT:
        fi.read_max = GI_ENTRY - 4;
        break;

    case GI_SEEK1_FAILS:
        fi.lseek.armed = 1;
        fi.lseek.errnum = EIO;
        break;

    case GI_SEEK2_FAILS:
        fi.lseek.armed = 1;
        fi.lseek.fail_after = 1;
        fi.lseek.errnum = EIO;
        break;
    }
}

/*!
 * @brief FPGetIcon with the request in req under the fault
 *
 * @returns its answer when the reply is empty, 1 otherwise
 */
static int gi_fault(uint8_t *req, enum gi_fault fault)
{
    /* a read the bound misses lands past the reply buffer, not on the stack */
    static char rbuf[GI_REPLY + GI_ICON];
    size_t rbuflen = GI_REPLY;
    int rc;
    gi_arm(fault);
    rc = afp_geticon(&obj, (char *)req, GI_REQ, rbuf, &rbuflen);
    fault_inject_reset();
    return rbuflen == 0 ? rc : 1;
}

/*!
 * @brief FPGetIconInfo with the request in info under the fault
 *
 * @returns its answer when the reply is empty, 1 otherwise
 */
static int gi_info_fault(uint8_t *info, enum gi_fault fault)
{
    char rbuf[GI_REPLY];
    size_t rbuflen = GI_REPLY;
    int rc;
    gi_arm(fault);
    rc = afp_geticoninfo(&obj, (char *)info, GI_INFO, rbuf, &rbuflen);
    fault_inject_reset();
    return rbuflen == 0 ? rc : 1;
}

/*!
 * @brief FPGetIconInfo serves no icon through a link in the desktop database
 *
 * Not through a creator folder or an icon file that is a link, nor from an
 * icon of two links; as root, not from a user's desktop folder, but root's.
 *
 * @returns 0, 1 when a link or a user's folder gave an icon, or root's none,
 *          -1 on a failed setup, TEST_SKIP when the root leg cannot run
 */
static int utest_geticoninfo_follows_no_link(struct vol *vol)
{
    uint8_t vialink[4] = { 'Y', 'l', 'n', 'k' };
    uint8_t viafile[4] = { 'X', 'l', 'n', 'k' };
    uint8_t viahard[4] = { 'Z', 'l', 'n', 'k' };
    uint8_t own[2][4] = { { 'P', 'o', 'w', 'n' }, { 'Q', 'o', 'w', 'n' } };
    uint8_t entry[GI_ENTRY];
    uint8_t info[GI_INFO];
    char ownfolder[2][MAXPATHLEN + 16] = { "", "" };
    char ownicon[2][MAXPATHLEN + 32] = { "", "" };
    char desktop[MAXPATHLEN + 1];
    char outside[MAXPATHLEN + 16];
    char icon[MAXPATHLEN + 32];
    char linkfolder[MAXPATHLEN + 16];
    char filefolder[MAXPATHLEN + 16];
    char fileicon[MAXPATHLEN + 32];
    char hardfolder[MAXPATHLEN + 16];
    char hardicon[MAXPATHLEN + 32];
    int ret = -1;
    int stored;
    int fd;
    /* the creator folders and icons, named as dtfile() names them */
    snprintf(desktop, sizeof(desktop), "%s/" APPLEDESKTOP, vol->v_dbpath);
    snprintf(outside, sizeof(outside), "%s/outside", vol->v_dbpath);
    snprintf(icon, sizeof(icon), "%s/Ylnk.icon", outside);
    snprintf(linkfolder, sizeof(linkfolder), "%s/Y", desktop);
    snprintf(filefolder, sizeof(filefolder), "%s/X", desktop);
    snprintf(fileicon, sizeof(fileicon), "%s/Xlnk.icon", filefolder);
    snprintf(hardfolder, sizeof(hardfolder), "%s/Z", desktop);
    snprintf(hardicon, sizeof(hardicon), "%s/Zlnk.icon", hardfolder);
    (void)mkdir(desktop, 0700);

    if (mkdir(outside, 0700) != 0
            || (fd = open(icon, O_RDWR | O_CREAT | O_TRUNC, 0600)) == -1) {
        goto out;
    }

    stored = gi_store(fd, 1, GI_SMALL, 0x11);

    if (close(fd) != 0 || stored != 0 || symlink(outside, linkfolder) != 0) {
        goto out;
    }

    gi_entry(entry, 1, GI_SMALL);
    gi_info(info, vol, vialink, 1);
    ret = 0;

    /* the icon has one link until the folder link's leg is done */
    if (gi_info_is(&obj, info, entry)) {
        fprintf(stderr, "FPGetIconInfo: an icon came through a folder "
                        "link\n");
        ret = 1;
    }

    if (mkdir(filefolder, 0700) != 0 || symlink(icon, fileicon) != 0) {
        ret = -1;
        goto out;
    }

    gi_info(info, vol, viafile, 1);

    if (gi_info_is(&obj, info, entry)) {
        fprintf(stderr, "FPGetIconInfo: an icon came through an icon file "
                        "that is a link\n");
        ret = 1;
    }

    if (mkdir(hardfolder, 0700) != 0 || link(icon, hardicon) != 0) {
        ret = -1;
        goto out;
    }

    gi_info(info, vol, viahard, 1);

    if (gi_info_is(&obj, info, entry)) {
        fprintf(stderr, "FPGetIconInfo: an icon came through a second "
                        "link\n");
        ret = 1;
    }

    /* a private volume's desktop folder is its owner's; the chown needs root */
    if (geteuid() != 0 || (vol->v_flags & AFPVOL_PRIVATE)) {
        ret = ret == 0 ? TEST_SKIP : ret;
        goto out;
    }

    /* icons of their own folders: one served from root's .AppleDesktop, the
     * other asked for, past the creator cache, once a user owns it */
    for (int i = 0; i < 2 && ret != -1; i++) {
        snprintf(ownfolder[i], sizeof(ownfolder[i]), "%s/%c", desktop,
                 own[i][0]);
        snprintf(ownicon[i], sizeof(ownicon[i]), "%s/%c%c%c%c.icon",
                 ownfolder[i], own[i][0], own[i][1], own[i][2], own[i][3]);

        if (mkdir(ownfolder[i], 0700) != 0
                || (fd = open(ownicon[i], O_RDWR | O_CREAT | O_TRUNC, 0600))
                == -1) {
            ret = -1;
        } else if (gi_store(fd, 1, GI_SMALL, 0x11) != 0 || close(fd) != 0) {
            ret = -1;
        }
    }

    if (ret == -1) {
        goto out;
    }

    gi_info(info, vol, own[0], 1);

    if (!gi_info_is(&obj, info, entry)) {
        fprintf(stderr, "FPGetIconInfo: no icon came from root's "
                        "desktop folder\n");
        ret = 1;
    }

    if (chown(desktop, 1, (gid_t) -1) != 0) {
        ret = -1;
        goto out;
    }

    gi_info(info, vol, own[1], 1);
    const bool through = gi_info_is(&obj, info, entry);

    if (chown(desktop, 0, (gid_t) -1) != 0) {
        ret = -1;
    } else if (through) {
        fprintf(stderr, "FPGetIconInfo: an icon came from a user's desktop "
                        "folder\n");
        ret = 1;
    }

out:

    for (int i = 0; i < 2; i++) {
        if (ownicon[i][0] != '\0') {
            unlink(ownicon[i]);
            rmdir(ownfolder[i]);
        }
    }

    unlink(hardicon);
    rmdir(hardfolder);
    unlink(fileicon);
    rmdir(filefolder);
    unlink(linkfolder);
    unlink(icon);
    rmdir(outside);
    return ret;
}

/*!
 * @brief A private volume root's group or mode change follows no desktop link
 *
 * Neither a creator folder nor an icon that is a link passes it on.
 *
 * @returns 0, 1 when a file outside the database took the group or the mode,
 *          -1 when the setup failed, TEST_SKIP without root
 */
static int utest_setdeskowner_follows_no_link(struct vol *vol)
{
    const int saved_flags = vol->v_flags;
    char desktop[MAXPATHLEN + 1];
    char outside[MAXPATHLEN + 16];
    char target[MAXPATHLEN + 32];
    char linkfolder[MAXPATHLEN + 16];
    char folder[MAXPATHLEN + 16];
    char linkicon[MAXPATHLEN + 32];
    struct stat dst;
    struct stat st;
    int ret = -1;

    if (geteuid() != 0) {
        return TEST_SKIP;
    }

    snprintf(desktop, sizeof(desktop), "%s/" APPLEDESKTOP, vol->v_dbpath);
    snprintf(outside, sizeof(outside), "%s/outside", vol->v_dbpath);
    snprintf(target, sizeof(target), "%s/target", outside);
    snprintf(linkfolder, sizeof(linkfolder), "%s/W", desktop);
    snprintf(folder, sizeof(folder), "%s/V", desktop);
    snprintf(linkicon, sizeof(linkicon), "%s/Vlnk.icon", folder);
    (void)mkdir(desktop, 0700);

    if (stat(desktop, &dst) != 0 || mkdir(outside, 0700) != 0
            || create_disk_file(target) != 0 || chown(target, 0, 0) != 0
            || symlink(outside, linkfolder) != 0 || mkdir(folder, 0700) != 0
            || symlink(target, linkicon) != 0) {
        goto out;
    }

    vol->v_flags |= AFPVOL_PRIVATE;
    ret = setdeskowner(vol, (uid_t) -1, 1) == 0 && stat(target, &st) == 0
          && st.st_gid == 0 ? 0 : 1;

    if (ret == 0 && (setdeskmode(vol, 0755) != 0 || stat(target, &st) != 0
                     || (st.st_mode & 07777) != 0600)) {
        ret = 1;
    }

    vol->v_flags = saved_flags;

    if (ret == 1) {
        fprintf(stderr, "setdeskowner, setdeskmode: a file through a link "
                        "took the group or the mode\n");
    }

out:
    unlink(linkicon);
    rmdir(folder);
    unlink(linkfolder);
    unlink(target);
    rmdir(outside);

    if (ret != -1) {
        (void)chown(desktop, (uid_t) -1, dst.st_gid);
        (void)chmod(desktop, dst.st_mode & 07777);
    }

    return ret;
}

/*!
 * @brief FPGetIcon and FPGetIconInfo whose open, read or seek of the icon
 *        file fails, or whose header read stops short of the file's end,
 *        answer AFPERR_MISC, and FPGetIconInfo then returns the entry its
 *        index names
 */
static int utest_icon_failed_io_replies_misc(struct vol *vol)
{
    uint8_t creator[4] = { 'S', 'F', 'g', 'r' };
    uint8_t entry2[GI_ENTRY];
    uint8_t part[GI_REQ];
    uint8_t part2[GI_REQ];
    uint8_t info1[GI_INFO];
    uint8_t info2[GI_INFO];
    char *path;
    int fd;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if ((fd = gi_icon_file(vol, creator, &path)) == -1) {
        return -1;
    }

    gi_entry(entry2, 2, GI_SMALL);
    gi_req(part, vol, creator, 1, GI_PART);
    gi_req(part2, vol, creator, 2, GI_SMALL);
    gi_info(info1, vol, creator, 1);
    gi_info(info2, vol, creator, 2);

    /* the entry FPGetIconInfo finds after each failure, then the answer each
     * failure gives; the failed opens follow FPGetIconInfo's failed read,
     * which closes the file */
    if (gi_store(fd, 1, GI_ICON, 0xa5) == 0
            && gi_store(fd, 2, GI_SMALL, 0x5a) == 0
            && gi_fault(part, GI_READ2_FAILS) < 0
            && gi_info_is(&obj, info2, entry2)
            && gi_fault(part, GI_READ_SHORT) < 0
            && gi_info_is(&obj, info2, entry2)
            && gi_fault(part2, GI_SEEK2_FAILS) < 0
            && gi_info_is(&obj, info2, entry2)
            && gi_info_fault(info2, GI_READ2_FAILS) < 0
            && gi_info_is(&obj, info2, entry2)
            && gi_fault(part, GI_SEEK1_FAILS) == AFPERR_MISC
            && gi_fault(part2, GI_READ2_FAILS) == AFPERR_MISC
            && gi_fault(part2, GI_SEEK2_FAILS) == AFPERR_MISC
            && gi_fault(part, GI_READ2_FAILS) == AFPERR_MISC
            && gi_fault(part, GI_READ_SHORT) == AFPERR_MISC
            && gi_info_fault(info2, GI_READ2_FAILS) == AFPERR_MISC
            && gi_fault(part, GI_HEADER_SHORT) == AFPERR_MISC
            && gi_info_fault(info1, GI_HEADER_SHORT) == AFPERR_MISC
            && gi_fault(part, GI_OPEN_FAILS) == AFPERR_MISC
            && gi_info_fault(info1, GI_OPEN_FAILS) == AFPERR_MISC
            && gi_info_fault(info1, GI_READ1_FAILS) == AFPERR_MISC) {
        ret = 0;
    }

    close(fd);
    unlink(path);
    return ret;
}

#define AI_QUANTUM 2048
#define AI_ICON    1024
#define AI_SENT    512
#define AI_STORED  64
#define AI_REQ     20
#define AI_FRAME   (DSI_BLOCKSIZ + AI_REQ + AI_ICON)
#define AI_CUT     (DSI_BLOCKSIZ + AI_REQ + AI_SENT)

/*! An FPAddIcon session over a socket pair, on an icon file that holds one
 *  stored icon */
struct ai {
    AFPObj o;
    DSI dsi;
    const struct vol *vol;
    uint8_t *creator;         /*!< the icon file's */
    int peer;                 /*!< the client's end */
    char *path;               /*!< the icon file */
    uint8_t entry[GI_ENTRY];  /*!< the stored icon's header */
    uint8_t info[GI_INFO];    /*!< FPGetIconInfo of the stored icon */
};

/*!
 * @brief Store one icon, type 1 of AI_STORED bytes, in the creator's icon
 *        file and open a session on it whose quantum is AI_QUANTUM
 *
 * @returns 0, or -1 with nothing left open
 */
static int ai_setup(struct ai *ai, const struct vol *vol, uint8_t *creator)
{
    int fd;
    ai->vol = vol;
    ai->creator = creator;

    if ((fd = gi_icon_file(vol, creator, &ai->path)) == -1) {
        return -1;
    }

    if (gi_store(fd, 1, AI_STORED, 0x5a) != 0) {
        close(fd);
        unlink(ai->path);
        return -1;
    }

    close(fd);

    if (dsi_test_open(&ai->dsi, AI_QUANTUM, &ai->peer) != 0) {
        unlink(ai->path);
        return -1;
    }

    ai->o = obj;
    ai->o.dsi = &ai->dsi;
    ai->o.proto = AFPPROTO_DSI;
    gi_entry(ai->entry, 1, AI_STORED);
    gi_info(ai->info, vol, creator, 1);
    return 0;
}

/*! @brief End the session and remove the icon file */
static void ai_teardown(struct ai *ai)
{
    close(ai->peer);
    dsi_test_cleanup(&ai->dsi);
    unlink(ai->path);
}

/*!
 * @brief Pack a DSIWrite of FPAddIcon to the session's icon file for an icon
 *        of type itype and size bytes whose payload is the request and len
 *        bytes of bits: command, pad, volume, creator, file type, icon type,
 *        pad, tag, size
 */
static void ai_frame(const struct ai *ai, uint8_t *frame, uint16_t id,
                     uint8_t itype, uint16_t size, uint32_t len)
{
    uint8_t *req = frame + DSI_BLOCKSIZ;
    uint16_t size_be = htons(size);
    dsi_test_frame(frame, DSIFUNC_WRITE, id, AI_REQ, AI_REQ + len,
                   AFP_ADDICON);
    memcpy(req + 2, &ai->vol->v_vid, sizeof(ai->vol->v_vid));
    memcpy(req + 4, ai->creator, 4);
    memcpy(req + 8, "ICN#", 4);
    req[12] = itype;
    memcpy(req + 18, &size_be, sizeof(size_be));

    /* each byte of the bits tells its place, for a reply read back */
    for (uint32_t i = 0; i < len; i++) {
        req[AI_REQ + i] = (uint8_t)(i * 7);
    }
}

/*! @brief Receive the next DSIWrite and run it as FPAddIcon, as the
 *         dispatcher does */
static int ai_dispatch(struct ai *ai)
{
    size_t rbuflen = DSI_DATASIZ;

    if (dsi_stream_receive(&ai->dsi) != DSIFUNC_WRITE) {
        return -1;
    }

    return afp_addicon(&ai->o, (char *)ai->dsi.commands, ai->dsi.cmdlen,
                       (char *)ai->dsi.data, &rbuflen);
}

/*! @brief One FPAddIcon under a file size limit of cap bytes, where the
 *         write of the icon stops short or fails as on a volume filling up */
static int ai_dispatch_capped(struct ai *ai, off_t cap)
{
    struct fsize_cap limit;
    int rc;

    if (fsize_cap(&limit, (rlim_t)cap) != 0) {
        return -1;
    }

    rc = ai_dispatch(ai);
    return fsize_uncap(&limit) == 0 ? rc : -1;
}

/*! @brief Is the session's icon file size bytes long? */
static int ai_size_is(const struct ai *ai, off_t size)
{
    struct stat st;
    return stat(ai->path, &st) == 0 && st.st_size == size;
}

/*! @brief The icon file holds the stored icon alone, and FPGetIconInfo
 *         reads it */
static int ai_stored_alone(struct ai *ai)
{
    return ai_size_is(ai, GI_ENTRY + AI_STORED)
           && gi_info_is(&ai->o, ai->info, ai->entry);
}

/*! @brief Set the tag of an FPAddIcon request ai_frame() packed */
static void ai_tag(uint8_t *frame, const uint8_t *tag)
{
    memcpy(frame + DSI_BLOCKSIZ + 14, tag, 4);
}

/*!
 * @brief The stored icon's entry, at its length, carries the tag and holds a
 *        run of the bits ai_frame() packs from their start, the stored bits
 *        after them, as a replacement whose write failed part way leaves it
 */
static int ai_replaced_part_way(struct ai *ai, const uint8_t *tag)
{
    uint8_t entry[GI_ENTRY];
    uint8_t req[GI_REQ];
    size_t rbuflen = DSI_DATASIZ;
    uint16_t i = 0;
    gi_entry(entry, 1, AI_STORED);
    memcpy(entry, tag, 4);
    gi_req(req, ai->vol, ai->creator, 1, AI_STORED);

    if (!ai_size_is(ai, GI_ENTRY + AI_STORED)
            || !gi_info_is(&ai->o, ai->info, entry)
            || afp_geticon(&ai->o, (char *)req, GI_REQ, (char *)ai->dsi.data,
                           &rbuflen) != AFP_OK || rbuflen != AI_STORED) {
        return 0;
    }

    while (i < AI_STORED && ai->dsi.data[i] == (uint8_t)(i * 7)) {
        i++;
    }

    while (i < AI_STORED && ai->dsi.data[i] == 0x5a) {
        i++;
    }

    return i == AI_STORED;
}

/*!
 * @brief FPAddIcon of a new icon under the fault replies AFPERR_MISC and
 *        stores no new icon; tag ends the creator
 *
 * @returns 0, or -1
 */
static int ai_fault_misc(struct vol *vol, enum gi_fault fault, uint8_t tag)
{
    static uint8_t frame[AI_FRAME];
    uint8_t creator[4] = { 'S', 'F', 'a', tag };
    struct ai ai;
    int rc = -1;
    int ret = -1;

    if (ai_setup(&ai, vol, creator) != 0) {
        return -1;
    }

    ai_frame(&ai, frame, 1, 2, AI_ICON, AI_ICON);
    gi_arm(fault);

    if (write(ai.peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)) {
        rc = ai_dispatch(&ai);
    }

    fault_inject_reset();

    if (rc == AFPERR_MISC && ai_stored_alone(&ai)) {
        ret = 0;
    }

    ai_teardown(&ai);
    return ret;
}

/*!
 * @brief FPAddIcon whose icon file cannot be opened, whose scan meets a
 *        failed read() of it, a read() short of the stored icon's header or
 *        a failed lseek() over the stored icon, or whose seek to the new
 *        entry's offset fails, replies AFPERR_MISC and stores no new icon
 */
static int utest_addicon_failed_io_replies_misc(struct vol *vol)
{
    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    return ai_fault_misc(vol, GI_OPEN_FAILS, 'o') == 0
           && ai_fault_misc(vol, GI_READ1_FAILS, 'r') == 0
           && ai_fault_misc(vol, GI_HEADER_SHORT, 'h') == 0
           && ai_fault_misc(vol, GI_SEEK1_FAILS, 'k') == 0
           && ai_fault_misc(vol, GI_SEEK2_FAILS, 'p') == 0 ? 0 : -1;
}

/*!
 * @brief Receive and run the next FPAddIcon with its first lock attempt
 *        failing with errnum, the interposer's lock record kept
 */
static int ai_dispatch_lock_refused(struct ai *ai, int errnum)
{
    int rc;
    fi.fcntl_armed = 1;
    fi.fcntl_fail_after = 0;
    fi.fcntl_errno = errnum;
    rc = ai_dispatch(ai);
    fi.fcntl_armed = 0;
    return rc;
}

/*!
 * @brief ai_dispatch_lock_refused() with the scan's first read() armed to
 *        fail
 */
static int ai_dispatch_lock_fails(struct ai *ai, int errnum)
{
    int rc;
    fi.read.armed = 1;
    fi.read.fail_after = 0;
    fi.read.errnum = EIO;
    rc = ai_dispatch_lock_refused(ai, errnum);
    fi.read.armed = 0;
    return rc;
}

/*!
 * @brief FPAddIcon takes a write lock on the whole icon file before its scan,
 *        tries again while another process holds it, writes without one on a
 *        file system that takes none, gives up on any other error, and takes
 *        none for a request refused before the file opens
 */
static int utest_addicon_locks_icon_file(struct vol *vol)
{
    static uint8_t full[AI_FRAME];
    static uint8_t frame[DSI_BLOCKSIZ + AI_REQ + AI_QUANTUM];
    static uint8_t again[AI_FRAME];
    uint8_t creator[4] = { 'S', 'F', 'a', 'l' };
    struct ai ai;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (ai_setup(&ai, vol, creator) != 0) {
        return -1;
    }

    /* a request the server stores, one whose payload is not the icon's
     * size, three stored without a lock, one whose lock fails before its scan
     * reads anything, and one whose scan, reached on the second lock
     * attempt, fails its read */
    ai_frame(&ai, full, 1, 2, AI_ICON, AI_ICON);
    ai_frame(&ai, frame, 2, 2, AI_ICON, AI_QUANTUM);
    ai_frame(&ai, again, 3, 2, AI_ICON, AI_ICON);
    fault_inject_reset();
    fi.fcntl_watch = 1;

    if (write(ai.peer, full, sizeof(full)) == (ssize_t)sizeof(full)
            && write(ai.peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
            && ai_dispatch(&ai) == AFP_OK
            && fi.lock_last_cmd == F_SETLK && fi.lock_last_type == F_WRLCK
            && fi.lock_last_start == 0 && fi.lock_last_len == 0
            && ai_dispatch(&ai) == AFPERR_PARAM && fi.setlk_calls == 1
            && write(ai.peer, again, sizeof(again)) == (ssize_t)sizeof(again)
            && ai_dispatch_lock_refused(&ai, ENOLCK) == AFP_OK
            && fi.setlk_calls == 2
            && write(ai.peer, again, sizeof(again)) == (ssize_t)sizeof(again)
            && ai_dispatch_lock_refused(&ai, EINVAL) == AFP_OK
            && fi.setlk_calls == 3
            && write(ai.peer, again, sizeof(again)) == (ssize_t)sizeof(again)
            && ai_dispatch_lock_refused(&ai, EOPNOTSUPP) == AFP_OK
            && fi.setlk_calls == 4
            && write(ai.peer, again, sizeof(again)) == (ssize_t)sizeof(again)
            && ai_dispatch_lock_fails(&ai, EIO) == AFPERR_MISC
            && fi.setlk_calls == 5 && fi.read.calls == 0
            && write(ai.peer, again, sizeof(again)) == (ssize_t)sizeof(again)
            && ai_dispatch_lock_fails(&ai, EAGAIN) == AFPERR_MISC
            && fi.setlk_calls == 7 && fi.read.calls == 1) {
        ret = 0;
    }

    fault_inject_reset();
    ai_teardown(&ai);
    return ret;
}

/*!
 * @brief FPAddIcon gives up on an icon file another process keeps locked,
 *        replying AFPERR_MISC and storing nothing
 */
static int utest_addicon_lock_wait_bounded(struct vol *vol)
{
    static uint8_t frame[AI_FRAME];
    uint8_t creator[4] = { 'S', 'F', 'a', 'w' };
    struct peer peer;
    struct ai ai;
    int ret = -1;

    if (ai_setup(&ai, vol, creator) != 0) {
        return -1;
    }

    ai_frame(&ai, frame, 1, 2, AI_ICON, AI_ICON);

    if (peer_hold_lock(&peer, ai.path, F_RDLCK, 0, 0) == 0) {
        if (write(ai.peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
                && ai_dispatch(&ai) == AFPERR_MISC
                && ai_stored_alone(&ai)) {
            ret = 0;
        }

        peer_release(&peer);
    }

    ai_teardown(&ai);
    return ret;
}

#if !defined(NO_DDP) && defined(AFPDTEST_SHARED_LIBATALK)
/*!
 * @brief One FPAddIcon over AppleTalk of the request in frame under the
 *        fault, the icon handed over whole
 */
static int ai_asp_dispatch(struct ai *ai, uint8_t *frame, enum gi_fault fault)
{
    char rbuf[AI_ICON];
    size_t rbuflen = sizeof(rbuf);
    int rc;
    gi_arm(fault);
    fi.asp_wrtcont_fill = 1;
    rc = afp_addicon(&ai->o, (char *)frame + DSI_BLOCKSIZ, AI_REQ, rbuf,
                     &rbuflen);
    fault_inject_reset();
    return rc;
}
#endif

/*!
 * @brief FPAddIcon over AppleTalk whose scan fails, or whose icon file cannot
 *        be opened, replies AFPERR_MISC and stores no icon
 */
static int utest_addicon_asp_failure_reported(struct vol *vol)
{
#if defined(NO_DDP) || !defined(AFPDTEST_SHARED_LIBATALK)
    return TEST_SKIP;
#else
    static uint8_t frame[AI_FRAME];
    uint8_t creator[4] = { 'S', 'F', 'a', 'a' };
    struct ai ai;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    if (ai_setup(&ai, vol, creator) != 0) {
        return -1;
    }

    ai.o.proto = AFPPROTO_ASP;
    ai.o.dsi = NULL;
    ai_frame(&ai, frame, 1, 2, AI_ICON, 0);

    if (ai_asp_dispatch(&ai, frame, GI_READ1_FAILS) == AFPERR_MISC
            && ai_asp_dispatch(&ai, frame, GI_OPEN_FAILS) == AFPERR_MISC
            && ai_stored_alone(&ai)) {
        ret = 0;
    }

    ai_teardown(&ai);
    return ret;
#endif
}

/*!
 * @brief FPAddIcon whose payload differs from the announced icon size, whose
 *        write of the icon fails at a file size limit, for a new entry or
 *        over the stored icon, or whose client ends the stream before the
 *        icon is complete, fails the request and adds no entry; the stored
 *        icon's entry stays readable at its length
 */
static int utest_addicon_failed_request_adds_no_entry(struct vol *vol)
{
    static uint8_t frame[DSI_BLOCKSIZ + AI_REQ + AI_QUANTUM];
    static uint8_t full[AI_FRAME];
    static uint8_t over[DSI_BLOCKSIZ + AI_REQ + AI_STORED];
    static uint8_t cut[AI_FRAME];
    static const uint8_t tag[4] = { 0, 0, 0, 7 };
    uint8_t creator[4] = { 'S', 'F', 'a', 'i' };
    /* room for the stored icon, the new entry's header and half its bits */
    off_t cap = GI_ENTRY + AI_STORED + GI_ENTRY + AI_SENT;
    /* room for half the stored icon's bits */
    off_t inside = GI_ENTRY + AI_STORED / 2;
    struct ai ai;
    int ret = -1;

    if (ai_setup(&ai, vol, creator) != 0) {
        return -1;
    }

    /* the first frame is longer than the session's read-ahead buffer */
    ai_frame(&ai, frame, 1, 2, AI_ICON, AI_QUANTUM);
    ai_frame(&ai, full, 2, 2, AI_ICON, AI_ICON);
    ai_frame(&ai, over, 3, 1, AI_STORED, AI_STORED);
    ai_tag(over, tag);
    ai_frame(&ai, cut, 4, 2, AI_ICON, AI_ICON);

    if (write(ai.peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
            && write(ai.peer, full, sizeof(full)) == (ssize_t)sizeof(full)
            && write(ai.peer, over, sizeof(over)) == (ssize_t)sizeof(over)
            && write(ai.peer, cut, AI_CUT) == AI_CUT
            && shutdown(ai.peer, SHUT_WR) == 0
            && ai_dispatch(&ai) == AFPERR_PARAM
            && ai_stored_alone(&ai)
            && ai_dispatch_capped(&ai, cap) == AFPERR_MISC
            && ai_stored_alone(&ai)
            && ai_dispatch_capped(&ai, inside) == AFPERR_MISC
            && ai_replaced_part_way(&ai, tag)
            && ai_dispatch(&ai) == AFPERR_PARAM
            && ai_replaced_part_way(&ai, tag)) {
        ret = 0;
    }

    ai_teardown(&ai);
    return ret;
}

/*!
 * @brief Does FPGetIcon of the session's icon of type itype return size
 *        bytes, each the one ai_frame() put at its place?
 */
static int ai_icon_is(struct ai *ai, uint8_t itype, uint16_t size)
{
    uint8_t req[GI_REQ];
    size_t rbuflen = DSI_DATASIZ;
    gi_req(req, ai->vol, ai->creator, itype, size);

    if (afp_geticon(&ai->o, (char *)req, GI_REQ, (char *)ai->dsi.data,
                    &rbuflen) != AFP_OK || rbuflen != size) {
        return 0;
    }

    for (uint16_t i = 0; i < size; i++) {
        if (ai->dsi.data[i] != (uint8_t)(i * 7)) {
            return 0;
        }
    }

    return 1;
}

/*!
 * @brief FPAddIcon stores an icon whose payload comes in two pieces whole,
 *        replaces the stored icon of its type under another tag, header and
 *        bits, and refuses that icon at another size with AFPERR_ITYPE
 */
static int utest_addicon_stores_icon_by_type(struct vol *vol)
{
    static uint8_t two[DSI_BLOCKSIZ + AI_REQ + AI_QUANTUM];
    static uint8_t same[DSI_BLOCKSIZ + AI_REQ + AI_STORED];
    static uint8_t other[DSI_BLOCKSIZ + AI_REQ + 2 * AI_STORED];
    static const uint8_t tag[4] = { 0, 0, 0, 7 };
    static const uint8_t tag2[4] = { 0, 0, 0, 9 };
    uint8_t creator[4] = { 'S', 'F', 'a', 's' };
    /* the stored icon, then the new one's header and bits */
    off_t size = GI_ENTRY + AI_STORED + GI_ENTRY + AI_QUANTUM;
    struct ai ai;
    int ret = -1;

    if (ai_setup(&ai, vol, creator) != 0) {
        return -1;
    }

    ai_frame(&ai, two, 1, 2, AI_QUANTUM, AI_QUANTUM);
    ai_frame(&ai, same, 2, 1, AI_STORED, AI_STORED);
    ai_tag(same, tag);
    ai_frame(&ai, other, 3, 1, 2 * AI_STORED, 2 * AI_STORED);
    ai_tag(other, tag2);
    /* the stored icon's header as the second request leaves it */
    memcpy(ai.entry, tag, sizeof(tag));

    if (write(ai.peer, two, sizeof(two)) == (ssize_t)sizeof(two)
            && write(ai.peer, same, sizeof(same)) == (ssize_t)sizeof(same)
            && write(ai.peer, other, sizeof(other)) == (ssize_t)sizeof(other)
            && ai_dispatch(&ai) == AFP_OK
            && ai_icon_is(&ai, 2, AI_QUANTUM)
            && ai_dispatch(&ai) == AFP_OK && ai_size_is(&ai, size)
            && gi_info_is(&ai.o, ai.info, ai.entry)
            && ai_icon_is(&ai, 1, AI_STORED)
            && ai_dispatch(&ai) == AFPERR_ITYPE && ai_size_is(&ai, size)) {
        ret = 0;
    }

    ai_teardown(&ai);
    return ret;
}

/*! @brief Append len bytes of tail to the icon file, after the stored icon */
static int ai_append(const struct ai *ai, const uint8_t *tail, size_t len)
{
    ssize_t n = -1;
    int fd;

    if ((fd = open(ai->path, O_WRONLY | O_APPEND)) != -1) {
        n = write(fd, tail, len);
        close(fd);
    }

    return n == (ssize_t)len;
}

/*!
 * @brief FPAddIcon of an icon of type 2 and the stored icon's size lands
 *        right after the stored icon, in place of what follows it, and
 *        FPGetIconInfo and FPGetIcon read it there
 */
static int ai_add_after_stored(struct ai *ai)
{
    static uint8_t frame[DSI_BLOCKSIZ + AI_REQ + AI_STORED];
    uint8_t entry2[GI_ENTRY];
    uint8_t info2[GI_INFO];
    gi_entry(entry2, 2, AI_STORED);
    gi_info(info2, ai->vol, ai->creator, 2);
    ai_frame(ai, frame, 1, 2, AI_STORED, AI_STORED);
    return write(ai->peer, frame, sizeof(frame)) == (ssize_t)sizeof(frame)
           && ai_dispatch(ai) == AFP_OK
           && ai_size_is(ai, 2 * (GI_ENTRY + AI_STORED))
           && gi_info_is(&ai->o, info2, entry2)
           && ai_icon_is(ai, 2, AI_STORED);
}

/*!
 * @brief FPAddIcon on an icon file that ends in a torn header stores the
 *        icon after the last whole entry, over the torn bytes, where FPGetIcon
 *        finds no icon before it
 */
static int utest_addicon_overwrites_torn_header(struct vol *vol)
{
    uint8_t creator[4] = { 'S', 'F', 'a', 't' };
    uint8_t entry3[GI_ENTRY];
    uint8_t req[GI_REQ];
    size_t rbuflen = DSI_DATASIZ;
    struct ai ai;
    int ret = -1;

    if (ai_setup(&ai, vol, creator) != 0) {
        return -1;
    }

    gi_entry(entry3, 3, AI_STORED);
    gi_req(req, vol, creator, 3, AI_STORED);

    /* an icon's header, the stored one's size, cut before its size */
    if (ai_append(&ai, entry3, GI_ENTRY - 2)
            && afp_geticon(&ai.o, (char *)req, GI_REQ, (char *)ai.dsi.data,
                           &rbuflen) == AFPERR_NOITEM
            && ai_add_after_stored(&ai)) {
        ret = 0;
    }

    ai_teardown(&ai);
    return ret;
}

/*!
 * @brief FPAddIcon on an icon file that ends in an entry whose bits stop
 *        short of its size stores the icon after the last whole entry and
 *        cuts off what is left of the short one
 */
static int utest_addicon_overwrites_short_entry(struct vol *vol)
{
    uint8_t creator[4] = { 'S', 'F', 'a', 'u' };
    uint8_t cut[GI_ENTRY + AI_SENT];
    struct ai ai;
    int ret = -1;

    if (ai_setup(&ai, vol, creator) != 0) {
        return -1;
    }

    /* an icon of AI_ICON bytes whose bits stop after AI_SENT, which run past
     * the entry that takes its place */
    gi_entry(cut, 3, AI_ICON);
    memset(cut + GI_ENTRY, 0x5a, AI_SENT);

    if (ai_append(&ai, cut, sizeof(cut))
            && ai_add_after_stored(&ai)) {
        ret = 0;
    }

    ai_teardown(&ai);
    return ret;
}

/*!
 * @brief FPGetIconInfo of the null creator walks its icon file as any other
 *        creator's: AFPERR_NOITEM without one, its stored entry with one,
 *        and AFPERR_NOITEM for index 0
 */
static int utest_geticoninfo_null_creator_walks_file(struct vol *vol)
{
    uint8_t creator[4] = { 0, 0, 0, 0 };
    uint8_t entry[GI_ENTRY];
    uint8_t info0[GI_INFO];
    uint8_t info1[GI_INFO];
    char rbuf[GI_REPLY];
    size_t rbuflen = GI_REPLY;
    char *path;
    int fd;
    int ret = -1;
    gi_entry(entry, 1, GI_SMALL);
    gi_info(info0, vol, creator, 0);
    gi_info(info1, vol, creator, 1);

    if (afp_geticoninfo(&obj, (char *)info1, GI_INFO, rbuf, &rbuflen)
            != AFPERR_NOITEM
            || (fd = gi_icon_file(vol, creator, &path)) == -1) {
        return -1;
    }

    rbuflen = GI_REPLY;

    if (gi_store(fd, 1, GI_SMALL, 0x5a) == 0
            && gi_info_is(&obj, info1, entry)
            && afp_geticoninfo(&obj, (char *)info0, GI_INFO, rbuf, &rbuflen)
            == AFPERR_NOITEM) {
        ret = 0;
    }

    close(fd);
    unlink(path);
    return ret;
}

/* three of copy_fork()'s 8 KiB pieces and part of a fourth */
#define CF_LEN (3 * 8192 + 100)

/*! @brief copy_fork() of the data fork, each write() capped at max bytes and
 *         the first zero of them writing nothing */
static int cf_copy(struct ofork *dst, struct ofork *src, int max, int zero)
{
    int rc;
    fault_inject_reset();
    fi.write_max = max;
    fi.write_zero = zero;
    rc = copy_fork(ADEID_DFORK, dst->of_ad, src->of_ad, NULL, 0);
    fault_inject_reset();
    return rc;
}

/*! @brief copy_fork() whose writes stop short copies the data fork whole,
 *         and one whose write writes nothing fails with EIO */
static int utest_copy_fork_writes_whole_or_fails(struct vol *vol)
{
    static char data[CF_LEN];
    static char back[CF_LEN];
    struct ofork *src;
    struct ofork *dst;
    uint16_t srefnum = 0;
    uint16_t drefnum = 0;
    int ret = -1;

    if (!test_capability(TEST_CAP_FAULT_INJECT, vol)) {
        return TEST_SKIP;
    }

    /* no two of copy_fork()'s pieces alike */
    for (size_t i = 0; i < sizeof(data); i++) {
        data[i] = (char)(i * 7 + i / 8192);
    }

    /* each write takes 1000 of the 8192 bytes copy_fork() hands it, then a
     * write that writes nothing ends the copy */
    if (createfile(&obj, vol->v_vid, DIRDID_ROOT, "cf_src") == AFP_OK
            && createfile(&obj, vol->v_vid, DIRDID_ROOT, "cf_dst") == AFP_OK
            && openfork(&obj, vol->v_vid, DIRDID_ROOT, "cf_src", OPENFORK_DATA,
                        OPENACC_RD | OPENACC_WR, &srefnum) == AFP_OK
            && openfork(&obj, vol->v_vid, DIRDID_ROOT, "cf_dst", OPENFORK_DATA,
                        OPENACC_RD | OPENACC_WR, &drefnum) == AFP_OK
            && (src = of_find(srefnum)) != NULL
            && (dst = of_find(drefnum)) != NULL
            && ad_write(src->of_ad, ADEID_DFORK, 0, 0, data, sizeof(data))
            == (ssize_t)sizeof(data)
            && cf_copy(dst, src, 1000, 0) == 0
            && ad_read(dst->of_ad, ADEID_DFORK, 0, back, sizeof(back))
            == (ssize_t)sizeof(back)
            && memcmp(back, data, sizeof(data)) == 0
            && cf_copy(dst, src, 0, 1) == -1 && errno == EIO) {
        ret = 0;
    }

    if (srefnum != 0) {
        closefork(&obj, srefnum);
    }

    if (drefnum != 0) {
        closefork(&obj, drefnum);
    }

    delete (&obj, vol->v_vid, DIRDID_ROOT, "cf_src");
    delete (&obj, vol->v_vid, DIRDID_ROOT, "cf_dst");
    return ret;
}

_Static_assert(offsetof(struct guarded_adouble,
                        guard) == sizeof(struct adouble),
               "guard must immediately follow struct adouble");

static int utest_ad_copy_header_valid_finderinfo(void)
{
    struct adouble src;
    struct adouble dst;
    char *src_finderinfo;
    const char *dst_finderinfo;
    ad_init_old(&src, AD_VERSION2, 0);
    ad_init_old(&dst, AD_VERSION2, 0);

    if (ad_init_offsets(&src) != 0 || ad_init_offsets(&dst) != 0) {
        return 1;
    }

    src_finderinfo = ad_entry(&src, ADEID_FINDERI);

    if (src_finderinfo == NULL) {
        return 2;
    }

    memset(src_finderinfo, 'F', ADEDLEN_FINDERI);

    if (ad_copy_header(&dst, &src) != 0) {
        return 3;
    }

    dst_finderinfo = ad_entry(&dst, ADEID_FINDERI);

    if (dst_finderinfo == NULL
            || ad_getentrylen(&dst, ADEID_FINDERI) != ADEDLEN_FINDERI
            || memcmp(dst_finderinfo, src_finderinfo, ADEDLEN_FINDERI) != 0) {
        return 4;
    }

    return 0;
}

static int utest_ad_copy_header_bounds_finderinfo(void)
{
    static const uint8_t guard_byte = 0xa5;
    struct adouble src;
    struct guarded_adouble dst;
    const uint32_t finderi_len = AD_DATASZ2 - 1;
    int copy_ret;
    ad_init_old(&src, AD_VERSION2, 0);
    ad_init_old(&dst.ad, AD_VERSION2, 0);

    if (ad_init_offsets(&src) != 0 || ad_init_offsets(&dst.ad) != 0) {
        return 1;
    }

    memset(src.ad_data, 'A', src.valid_data_len);
    ad_setentryoff(&src, ADEID_FINDERI, 1);
    ad_setentrylen(&src, ADEID_FINDERI, finderi_len);
    memset(dst.guard, guard_byte, sizeof(dst.guard));

    /* Both operands pass the same ad_entry() checks used by
     * ad_copy_header(): source against 740 bytes, destination against its old
     * 32-byte length. */
    if (ad_entry(&src, ADEID_FINDERI) == NULL
            || ad_entry(&dst.ad, ADEID_FINDERI) == NULL) {
        return 2;
    }

    copy_ret = ad_copy_header(&dst.ad, &src);

    for (size_t i = 0; i < sizeof(dst.guard); i++) {
        if (dst.guard[i] != guard_byte) {
            return 3;
        }
    }

    /* An oversized entry must be rejected without committing its length. */
    if (copy_ret != -1) {
        return 4;
    }

    if (ad_getentrylen(&dst.ad, ADEID_FINDERI) != ADEDLEN_FINDERI) {
        return 5;
    }

    return 0;
}

/*!
 * @brief A rejected entry leaves every earlier entry of the destination intact
 *
 * ADEID_NAME precedes ADEID_FINDERI, so the name is what a per-entry copy
 * would already have committed when the oversized FinderInfo is refused.
 */
static int utest_ad_copy_header_rejects_before_writing(void)
{
    struct adouble src;
    struct adouble dst;
    const char *dst_name;
    ad_init_old(&src, AD_VERSION2, 0);
    ad_init_old(&dst, AD_VERSION2, 0);

    if (ad_init_offsets(&src) != 0 || ad_init_offsets(&dst) != 0) {
        return 1;
    }

    ad_setentrylen(&src, ADEID_NAME, 4);
    memcpy(ad_entry(&src, ADEID_NAME), "NAME", 4);
    memset(ad_entry(&src, ADEID_FINDERI), 'F', ADEDLEN_FINDERI);
    ad_setentryoff(&src, ADEID_FINDERI, 1);
    ad_setentrylen(&src, ADEID_FINDERI, AD_DATASZ2 - 1);

    if (ad_copy_header(&dst, &src) != -1) {
        return 2;
    }

    dst_name = dst.ad_data + ad_getentryoff(&dst, ADEID_NAME);

    if (ad_getentrylen(&dst, ADEID_NAME) != 0
            || memcmp(dst_name, "\0\0\0\0", 4) != 0) {
        return 3;
    }

    return 0;
}

static int utest_ad_copy_header_skips_dfork(void)
{
    static const uint8_t guard_byte = 0xa5;
    struct adouble src;
    struct guarded_adouble dst;
    int copy_ret;
    ad_init_old(&src, AD_VERSION2, 0);
    ad_init_old(&dst.ad, AD_VERSION2, 0);

    if (ad_init_offsets(&src) != 0 || ad_init_offsets(&dst.ad) != 0) {
        return 1;
    }

    /* Each entry fits by itself, but copying the source length at the
     * destination offset would write 739 bytes beyond valid_data_len. */
    memset(src.ad_data, 'D', src.valid_data_len);
    ad_setentryoff(&src, ADEID_DFORK, 1);
    ad_setentrylen(&src, ADEID_DFORK, AD_DATASZ2 - 1);
    ad_setentryoff(&dst.ad, ADEID_DFORK, AD_DATASZ2 - 1);
    ad_setentrylen(&dst.ad, ADEID_DFORK, 1);
    memset(dst.guard, guard_byte, sizeof(dst.guard));
    copy_ret = ad_copy_header(&dst.ad, &src);

    if (copy_ret != 0) {
        return 2;
    }

    for (size_t i = 0; i < sizeof(dst.guard); i++) {
        if (dst.guard[i] != guard_byte) {
            return 3;
        }
    }

    /* Fork contents and their entry metadata are not header metadata. */
    if (ad_getentryoff(&dst.ad, ADEID_DFORK) != AD_DATASZ2 - 1
            || ad_getentrylen(&dst.ad, ADEID_DFORK) != 1) {
        return 4;
    }

    return 0;
}

#ifdef WITH_SPOTLIGHT
static uint64_t spotlight_test_get_le64(const char *buf, size_t offset)
{
    const uint8_t *p = (const uint8_t *)buf + offset;
    return (uint64_t)p[0]
           | ((uint64_t)p[1] << 8)
           | ((uint64_t)p[2] << 16)
           | ((uint64_t)p[3] << 24)
           | ((uint64_t)p[4] << 32)
           | ((uint64_t)p[5] << 40)
           | ((uint64_t)p[6] << 48)
           | ((uint64_t)p[7] << 56);
}

static int utest_spotlight_rejects_empty_long_cnids(void)
{
    char rpcbuf[DSI_DATASIZ - 64];
    TALLOC_CTX *tmp = talloc_new(NULL);
    DALLOC_CTX *packed = talloc_zero(tmp, DALLOC_CTX);
    DALLOC_CTX *unpacked = talloc_zero(tmp, DALLOC_CTX);
    sl_cnids_t *cnids = talloc_zero(packed, sl_cnids_t);
    const uint16_t ca_unkn1 = 0x0fec;
    const uint32_t ca_context = 0x5a17c0de;
    uint64_t cnid = 0x1122334455667788;
    uint64_t cnid_header;
    int rpclen;
    int result = 0;

    if (tmp == NULL || packed == NULL || unpacked == NULL || cnids == NULL) {
        goto cleanup;
    }

    cnids->ca_cnids = talloc_zero(cnids, DALLOC_CTX);

    if (cnids->ca_cnids == NULL) {
        goto cleanup;
    }

    cnids->ca_unkn1 = ca_unkn1;
    cnids->ca_context = ca_context;
    dalloc_add_copy(cnids->ca_cnids, &cnid, uint64_t);
    dalloc_add(packed, cnids, sl_cnids_t);
    rpclen = sl_pack(packed, rpcbuf);

    if (rpclen < 0) {
        goto cleanup;
    }

    cnid_header = ((uint64_t)ca_context << 32)
                  | ((uint64_t)ca_unkn1 << 16) | 1;

    for (size_t offset = 16;
            offset + sizeof(uint64_t) <= (size_t)rpclen;
            offset += sizeof(uint64_t)) {
        if (spotlight_test_get_le64(rpcbuf, offset) != cnid_header) {
            continue;
        }

        rpcbuf[offset] = 0;
        rpcbuf[offset + 1] = 0;
        result = sl_unpack_len(unpacked, rpcbuf, (size_t)rpclen);
        break;
    }

cleanup:
    talloc_free(tmp);
    return result == -1 ? 0 : -1;
}

static int utest_spotlight_cnid_array_types(void)
{
    TALLOC_CTX *tmp = talloc_new(NULL);
    slq_t *slq = talloc_zero(tmp, slq_t);
    sl_array_t *items = talloc_zero(tmp, sl_array_t);
    sl_bool_t bool_item = true;
    uint64_t cnid1 = 9;
    uint64_t cnid2 = 3;
    int result = -1;

    if (tmp == NULL || slq == NULL || items == NULL) {
        goto cleanup;
    }

    dalloc_add_copy(items, &bool_item, sl_bool_t);

    if (sl_createCNIDArray(slq, items) != -1
            || slq->slq_cnids != NULL
            || slq->slq_cnids_num != 0) {
        goto cleanup;
    }

    talloc_free(items);
    items = talloc_zero(tmp, sl_array_t);

    if (items == NULL) {
        goto cleanup;
    }

    dalloc_add_copy(items, &cnid1, uint64_t);
    dalloc_add_copy(items, &cnid2, uint64_t);

    if (sl_createCNIDArray(slq, items) != 0
            || slq->slq_cnids == NULL
            || slq->slq_cnids_num != 2
            || slq->slq_cnids[0] != cnid2
            || slq->slq_cnids[1] != cnid1) {
        goto cleanup;
    }

    result = 0;
cleanup:
    talloc_free(tmp);
    return result;
}

/* Send the real storeAttributes RPC through the AFP dispatcher, using CNID 2
 * so that no CNID database fixture or file ownership assumptions are needed. */
static int spotlight_test_store_date(struct vol *vol, const char *key,
                                     time_t date, size_t *reply_len)
{
    static const char method[] = "storeAttributes:forOIDArray:context:";
    TALLOC_CTX *tmp = talloc_new(NULL);
    DALLOC_CTX *outer = talloc_zero(tmp, DALLOC_CTX);
    sl_array_t *request = talloc_zero(outer, sl_array_t);
    sl_array_t *rpc_args = talloc_zero(request, sl_array_t);
    sl_array_t *attrs = talloc_zero(request, sl_array_t);
    sl_dict_t *dates = talloc_zero(attrs, sl_dict_t);
    sl_cnids_t *cnids = talloc_zero(request, sl_cnids_t);
    sl_time_t when = { .tv_sec = date };
    uint64_t root_cnid = 2;
    uint64_t unused = 0;
    char rpc[DSI_DATASIZ - 64];
    char reply[DSI_DATASIZ];
    char *request_buf = NULL;
    size_t request_len;
    int rpc_len;
    int result = -1;

    if (!tmp || !outer || !request || !rpc_args || !attrs || !dates || !cnids) {
        goto cleanup;
    }

    cnids->ca_cnids = talloc_zero(cnids, DALLOC_CTX);

    if (!cnids->ca_cnids
            || dalloc_add(rpc_args, dalloc_strdup(rpc_args, method), char *) < 0
            || dalloc_add_copy(attrs, &unused, uint64_t) < 0
            || dalloc_add(dates, dalloc_strdup(dates, key), char *) < 0
            || dalloc_add_copy(dates, &when, sl_time_t) < 0
            || dalloc_add(attrs, dates, sl_dict_t) < 0
            || dalloc_add_copy(cnids->ca_cnids, &root_cnid, uint64_t) < 0
            || dalloc_add(request, rpc_args, sl_array_t) < 0
            || dalloc_add(request, attrs, sl_array_t) < 0
            || dalloc_add(request, cnids, sl_cnids_t) < 0
            || dalloc_add(outer, request, sl_array_t) < 0) {
        goto cleanup;
    }

    rpc_len = sl_pack(outer, rpc);

    if (rpc_len < 0) {
        goto cleanup;
    }

    request_len = (size_t)rpc_len + 24;
    request_buf = talloc_zero_array(tmp, char, request_len);

    if (request_buf == NULL) {
        goto cleanup;
    }

    request_buf[0] = AFP_SPOTLIGHT_PRIVATE;
    memcpy(request_buf + 2, &vol->v_vid, sizeof(vol->v_vid));
    request_buf[11] = SPOTLIGHT_CMD_RPC;
    memcpy(request_buf + 24, rpc, (size_t)rpc_len);
    *reply_len = sizeof(reply);
    result = afp_spotlight_rpc(&obj, request_buf, request_len, reply, reply_len);
cleanup:
    talloc_free(tmp);
    return result;
}

static int utest_spotlight_store_date_respects_readonly(struct vol *vol)
{
    static const char last_used_key[] = "kMDItemLastUsedDate";
    const time_t content_change_date = 1000000000;
    const struct {
        const char *key;
        time_t date;
    } updates[] = {
        { "kMDItemFSContentChangeDate", content_change_date },
        { last_used_key, 1000000100 },
    };
    struct stat before, after;
    struct timespec original[2];
    char missing[MAXPATHLEN + 1];
    char *original_path = vol->v_path;
    unsigned int original_flags = vol->v_flags;
    unsigned int original_options = obj.options.flags;
    size_t reply_len = 0;
    int result = -1;

    if (stat(original_path, &before) < 0) {
        return -1;
    }

#ifdef __APPLE__
    original[0] = before.st_atimespec;
    original[1] = before.st_mtimespec;
#else
    original[0] = before.st_atim;
    original[1] = before.st_mtim;
#endif
    obj.options.flags |= OPTION_SPOTLIGHT;
    vol->v_flags |= AFPVOL_RO;

    for (size_t i = 0; i < sizeof(updates) / sizeof(updates[0]); i++) {
        if (spotlight_test_store_date(vol, updates[i].key, content_change_date,
                                      &reply_len) != AFPERR_VLOCK
                || reply_len != 0
                || stat(original_path, &after) < 0
                || after.st_mtime != before.st_mtime
                || after.st_atime != before.st_atime) {
            goto cleanup;
        }
    }

    vol->v_flags &= ~AFPVOL_RO;

    /* The last used date preserves the mtime set by the content change date. */
    for (size_t i = 0; i < sizeof(updates) / sizeof(updates[0]); i++) {
        if (spotlight_test_store_date(vol, updates[i].key, updates[i].date,
                                      &reply_len) != AFP_OK
                || stat(original_path, &after) < 0
                || after.st_mtime != content_change_date
                || after.st_atime != updates[i].date) {
            goto cleanup;
        }
    }

    /* A missing target must fail rather than return a false success. */
    if (snprintf(missing, sizeof(missing), "%s/spotlight-missing-target",
                 original_path) >= (int)sizeof(missing)) {
        goto cleanup;
    }

    vol->v_path = missing;

    if (spotlight_test_store_date(vol, last_used_key, content_change_date,
                                  &reply_len) != AFPERR_MISC
            || reply_len != 0) {
        goto cleanup;
    }

    result = 0;
cleanup:
    vol->v_path = original_path;
    vol->v_flags = original_flags;
    obj.options.flags = original_options;
    utimensat(AT_FDCWD, original_path, original, 0);
    return result;
}

/*!
 * @brief Convert a Spotlight query and compare it with its expected form
 *
 * @param[in] vol    the volume
 * @param[in] query  the query
 * @param[in] want   its expected conversion
 * @returns true when they agree
 */
static bool long_query_converts(const struct vol *vol, const char *query,
                                const char *want)
{
    char *got = sl_query_to_volume(NULL, vol, query);
    bool same = got != NULL && strcmp(got, want) == 0;
    talloc_free(got);
    return same;
}

/*!
 * @brief A query of over 3 * MAXPATHLEN bytes converts whole and composes
 *
 * A piece that would end inside a decomposed letter ends before the letter,
 * and one that ends inside a run of letters outside ASCII ends at a letter's
 * start.
 *
 * @param[in] vol  a volume of UTF-8 names
 * @returns 0, -1 when the conversion loses or changes a byte, or TEST_SKIP on
 *          a volume not of UTF-8 names
 */
static int utest_spotlight_long_query(const struct vol *vol)
{
    static const char unit[] = "kMDItemContentType==\"e\xcc\x81\"||";
    static const char unit_host[] = "kMDItemContentType==\"\xc3\xa9\"||";
    static const char tail[] = "kMDItemFSName==\"cafe\xcc\x81*\"cd)";
    static const char tail_host[] = "kMDItemFSName==\"caf\xc3\xa9*\"cd)";
    static const char open[] = "kMDItemFSName==\"";
    const size_t n = 3 * MAXPATHLEN / (sizeof(unit) - 1) + 1;
    char *query = malloc(n * (sizeof(unit) - 1) + sizeof(tail) + 1);
    char *want = malloc(n * (sizeof(unit_host) - 1) + sizeof(tail_host) + 1);
    char *got = NULL;
    char edge[MAXPATHLEN + 16];
    char edge_host[MAXPATHLEN + 16];
    char run[MAXPATHLEN + sizeof(open) + 8];
    size_t len = sizeof(open) - 1;
    int result = -1;

    if (vol->v_volcharset != CH_UTF8) {
        free(query);
        free(want);
        return TEST_SKIP;
    }

    if (query != NULL && want != NULL) {
        strcpy(query, "(");
        strcpy(want, "(");

        for (size_t i = 0; i < n; i++) {
            strcat(query, unit);
            strcat(want, unit_host);
        }

        strcat(query, tail);
        strcat(want, tail_host);
        got = sl_query_to_volume(NULL, vol, query);
        result = got != NULL && strcmp(got, want) == 0 ? 0 : -1;
    }

    /* a piece would start at the mark of a decomposed letter */
    memcpy(edge, open, len);
    memset(edge + len, 'x', MAXPATHLEN - 1 - len);
    memcpy(edge_host, edge, MAXPATHLEN - 1);
    strcpy(edge + MAXPATHLEN - 1, "e\xcc\x81*\"cd");
    strcpy(edge_host + MAXPATHLEN - 1, "\xc3\xa9*\"cd");
    /* letters of two bytes past MAXPATHLEN, no byte of ASCII among them */
    memcpy(run, open, len);

    while (len < MAXPATHLEN + 4) {
        memcpy(run + len, "\xc3\xa9", 2);
        len += 2;
    }

    strcpy(run + len, "\"");

    if (result == 0 && (!long_query_converts(vol, edge, edge_host)
                        || !long_query_converts(vol, run, run))) {
        result = -1;
    }

    talloc_free(got);
    free(query);
    free(want);
    return result;
}

/*!
 * @brief Tell whether a run of a decomposed letter past MAXPATHLEN composes
 *
 * @param[in] vol   a volume of UTF-8 names
 * @param[in] open  the query before the run
 * @param[in] nfd   the letter decomposed
 * @param[in] nfc   the letter composed
 * @returns true when they agree
 */
static bool query_run_composes(const struct vol *vol, const char *open,
                               const char *nfd, const char *nfc)
{
    const size_t before = strlen(open);
    const size_t dlen = strlen(nfd);
    const size_t clen = strlen(nfc);
    const size_t many = MAXPATHLEN / dlen + 8;
    char *query = malloc(before + dlen * many + 4);
    char *want = malloc(before + clen * many + 4);
    bool same = false;

    if (query != NULL && want != NULL) {
        memcpy(query, open, before);
        memcpy(want, open, before);

        for (size_t i = 0; i < many; i++) {
            memcpy(query + before + i * dlen, nfd, dlen);
            memcpy(want + before + i * clen, nfc, clen);
        }

        strcpy(query + before + many * dlen, "\"cd");
        strcpy(want + before + many * clen, "\"cd");
        same = long_query_converts(vol, query, want);
    }

    free(query);
    free(want);
    return same;
}

/*!
 * @brief Long runs of letters that compose or decompose convert whole
 *
 * Each run is over MAXPATHLEN bytes, so a piece ends inside it. Checks 1 and
 * 2 convert a run of decomposed letters to UTF-8 and to Latin-1; 3 keeps a
 * query's comparisons for a volume that folds names to upper case; 4
 * converts letters that decompose into more units than bytes for a volume of
 * decomposed names; 5 and 6 compose runs of decomposed Hangul and Greek, no
 * ASCII letter among them.
 *
 * @param[in] vol  a volume of UTF-8 names
 * @returns 0, the number of the first failed check, 9 out of memory, or
 *          TEST_SKIP on a volume not of UTF-8 names
 */
static int utest_spotlight_query_pieces(const struct vol *vol)
{
    static const char open[] = "kMDItemFSName==\"*b";
    const size_t n = MAXPATHLEN / 3 + 8;
    const size_t room = sizeof(open) + 3 * n + 4;
    char *query = malloc(room);
    char *want = malloc(room);
    char *latin = malloc(room);
    struct vol other = *vol;
    struct sl_name_query *names = NULL;
    char *got = NULL;
    int result = 0;

    if (vol->v_volcharset != CH_UTF8) {
        free(query);
        free(want);
        free(latin);
        return TEST_SKIP;
    }

    if (query == NULL || want == NULL || latin == NULL) {
        result = 9;
    } else {
        size_t q = sizeof(open) - 1;
        size_t w = q;
        size_t l = q;
        memcpy(query, open, q);
        memcpy(want, open, q);
        memcpy(latin, open, q);

        for (size_t i = 0; i < n; i++) {
            memcpy(query + q, "a\xcc\x81", 3);
            memcpy(want + w, "\xc3\xa1", 2);
            latin[l] = '\xe1';
            q += 3;
            w += 2;
            l++;
        }

        strcpy(query + q, "\"cd");
        strcpy(want + w, "\"cd");
        strcpy(latin + l, "\"cd");

        if (!long_query_converts(vol, query, want)) {
            result = 1;
        }
    }

    if (result == 0
            && (other.v_volcharset = add_charset("ISO-8859-1"))
            != (charset_t) -1 && !long_query_converts(&other, query, latin)) {
        result = 2;
    }

    other = *vol;
    other.v_mtou_flags |= CONV_TOUPPER;

    if (result == 0
            && ((got = sl_query_to_volume(NULL, &other,
                                          "kMDItemFSName==\"report*\"cdw"))
                == NULL
                || (names = sl_name_query_parse(got, 0, 8)) == NULL
                || !sl_name_query_match(names, "Q3 report.pdf", 13))) {
        result = 3;
    }

    /* on a volume of decomposed names each 2-byte ǜ takes 3 units */
    other = *vol;
    other.v_volcharset = CH_UTF8_MAC;
    talloc_free(got);
    got = NULL;

    if (result == 0
            && (got = sl_query_to_volume(NULL, &other, "\xc7\x9c")) != NULL) {
        const size_t unit = strlen(got);
        const size_t many = MAXPATHLEN / 2 + 8;
        char *mac = malloc(sizeof(open) + 2 * many + 4);
        char *mac_want = malloc(sizeof(open) + unit * many + 4);

        if (mac != NULL && mac_want != NULL) {
            size_t q = sizeof(open) - 1;
            size_t w = q;
            memcpy(mac, open, q);
            memcpy(mac_want, open, q);

            for (size_t i = 0; i < many; i++) {
                memcpy(mac + q, "\xc7\x9c", 2);
                memcpy(mac_want + w, got, unit);
                q += 2;
                w += unit;
            }

            strcpy(mac + q, "\"cd");
            strcpy(mac_want + w, "\"cd");
        }

        if (mac == NULL || mac_want == NULL
                || !long_query_converts(&other, mac, mac_want)) {
            result = 4;
        }

        free(mac);
        free(mac_want);
    } else if (result == 0) {
        result = 4;
    }

    /* 각 in three jamo, whose vowel and final consonant compose with the
     * jamo before them */
    if (result == 0
            && !query_run_composes(vol, open,
                                   "\xe1\x84\x80\xe1\x85\xa1\xe1\x86\xa8",
                                   "\xea\xb0\x81")) {
        result = 5;
    }

    /* ά as α and its acute */
    if (result == 0
            && !query_run_composes(vol, open, "\xce\xb1\xcc\x81", "\xce\xac")) {
        result = 6;
    }

    sl_name_query_free(names);
    talloc_free(got);
    free(query);
    free(want);
    free(latin);
    return result;
}
#endif

/*! @brief Receive one request with this header and payload on a new session */
static int dsi_test_receive(uint8_t command, uint32_t code_or_doff,
                            uint32_t len, const uint8_t *payload,
                            size_t payload_len, uint32_t quantum, DSI *dsi)
{
    uint8_t block[DSI_BLOCKSIZ];
    int peer;
    ssize_t written;

    if (dsi_test_open(dsi, quantum, &peer) != 0) {
        return -1;
    }

    dsi_test_header(block, command, 0x1234, code_or_doff, len);
    written = write(peer, block, sizeof(block));

    if (written != sizeof(block)) {
        close(peer);
        return -1;
    }

    if (payload_len > 0) {
        written = write(peer, payload, payload_len);

        if (written != (ssize_t)payload_len) {
            close(peer);
            return -1;
        }
    }

    close(peer);
    return dsi_stream_receive(dsi);
}

/* dsi_len = quantum + doff is spec-legal: the quantum bounds write data,
 * not the whole frame.  Only the header drives accept/reject, so the
 * harness sends just doff payload bytes; data is consumed by dsi_write. */
static int utest_dsi_receive_accepts_full_quantum_write(uint32_t doff)
{
    DSI dsi;
    uint8_t cmd[DSI_WROFF_FPWRITEEXT];
    int ret;
    memset(cmd, 0, sizeof(cmd));
    ret = dsi_test_receive(DSIFUNC_WRITE, doff, 4096 + doff, cmd, doff,
                           4096, &dsi);
    dsi_test_cleanup(&dsi);
    return ret == DSIFUNC_WRITE ? 0 : -1;
}

/* One byte of data beyond the quantum is rejected. */
static int utest_dsi_receive_rejects_overquantum_write(uint32_t doff)
{
    DSI dsi;
    uint8_t cmd[DSI_WROFF_FPWRITEEXT];
    int ret;
    memset(cmd, 0, sizeof(cmd));
    ret = dsi_test_receive(DSIFUNC_WRITE, doff, 4096 + doff + 1, cmd, doff,
                           4096, &dsi);
    dsi_test_cleanup(&dsi);
    return ret == 0 ? 0 : -1;
}

/* doff outside {12, 20} is malformed; doff 0 maps to 12 (ASC 3.7). */
static int utest_dsi_receive_validates_doff(void)
{
    DSI dsi;
    uint8_t cmd[DSI_WROFF_FPWRITEEXT + 1];
    int ret;
    memset(cmd, 0, sizeof(cmd));
    ret = dsi_test_receive(DSIFUNC_WRITE, 13, 64, cmd, 13, 4096, &dsi);
    dsi_test_cleanup(&dsi);

    if (ret != 0) {
        return -1;
    }

    ret = dsi_test_receive(DSIFUNC_WRITE, 21, 64, cmd, 21, 4096, &dsi);
    dsi_test_cleanup(&dsi);

    if (ret != 0) {
        return -1;
    }

    ret = dsi_test_receive(DSIFUNC_WRITE, 0, DSI_WROFF_FPWRITE + 8, cmd,
                           DSI_WROFF_FPWRITE + 8, 4096, &dsi);
    dsi_test_cleanup(&dsi);
    return ret == DSIFUNC_WRITE ? 0 : -1;
}

/* Alignment search: grows to the smallest page multiple at or above the
 * configured value meeting the fill threshold; growth bounded by 256
 * KiB and DSI_SERVQUANT_MAX; never returns less than configured. */
static int utest_dsi_align_quantum(void)
{
    static const uint32_t mss_cases[] = { 1448, 1460, 8948, 8960, 65483, 536 };
    static const uint32_t quanta[] = { 0x100000, 0x400000, 0x100ABC };

    for (size_t q = 0; q < sizeof(quanta) / sizeof(quanta[0]); q++) {
        for (size_t m = 0; m < sizeof(mss_cases) / sizeof(mss_cases[0]); m++) {
            uint32_t mss = mss_cases[m];
            uint32_t configured = quanta[q];
            uint32_t d = dsi_align_quantum(configured, mss);

            if (d < configured || d > configured + DSI_QUANTUM_GROWTH_MAX
                    || d % 4096 != 0 || d > DSI_SERVQUANT_MAX) {
                return -1;
            }
        }
    }

    /* No usable MSS: page-align up only. */
    if (dsi_align_quantum(0x100000, 0) != 0x100000) {
        return -1;
    }

    if (dsi_align_quantum(0x100ABC, 0) != 0x101000) {
        return -1;
    }

    /* MSS shaping not worthwhile (4 * mss >= quantum): page-align up. */
    if (dsi_align_quantum(32768, 8960) != 32768) {
        return -1;
    }

    /* Fill search: 36864 + 36 fills poorly at mss 8960; first hit is
     * 53248 (53284 % 8960 = 8484 >= 7840). */
    if (dsi_align_quantum(33000, 8960) != 53248) {
        return -1;
    }

    /* Fill search: first hit above 32768 at mss 1448 is 49152
     * (49188 % 1448 = 1404 >= 1267). */
    if (dsi_align_quantum(32001, 1448) != 49152) {
        return -1;
    }

    /* Values above the maximum cap to it; page-up must not wrap. */
    if (dsi_align_quantum(0xFFFFFF00, 1448) != DSI_SERVQUANT_MAX) {
        return -1;
    }

    if (dsi_align_quantum(DSI_SERVQUANT_MAX, 0) != DSI_SERVQUANT_MAX) {
        return -1;
    }

    return 0;
}

/* Read-ahead product clamp: the limit always wins, floored at 1. */
static int utest_readbuf_clamp(void)
{
    if (netatalk_readbuf_clamp(32, 0x10000000, NETATALK_READBUF_LIMIT) != 4) {
        return -1;
    }

    if (netatalk_readbuf_clamp(1024, 0x10000000, UINT64_MAX) != 1024) {
        return -1;
    }

    if (netatalk_readbuf_clamp(32, 0x10000000, 0x10000000) != 1) {
        return -1;
    }

    return 0;
}

/* Buffered write payload must be handed off, not copied out.  eof - start
 * == 64 holds because the peer closes before dsi_stream_receive, so one
 * recv coalesces header and payload. */
static int utest_dsi_writeinit_no_duplicate_copy(void)
{
    DSI dsi;
    uint8_t frame[DSI_WROFF_FPWRITE + 64];
    char *wbuf = NULL;
    size_t i;
    size_t cc;
    int ret;
    memset(frame, 0, DSI_WROFF_FPWRITE);

    for (i = 0; i < 64; i++) {
        frame[DSI_WROFF_FPWRITE + i] = (uint8_t)i;
    }

    ret = dsi_test_receive(DSIFUNC_WRITE, DSI_WROFF_FPWRITE,
                           DSI_WROFF_FPWRITE + 64, frame, sizeof(frame),
                           4096, &dsi);

    if (ret != DSIFUNC_WRITE || dsi.eof - dsi.start != 64) {
        dsi_test_cleanup(&dsi);
        return -1;
    }

    memset(dsi.commands, 0xAA, 4096);
    cc = dsi_writeinit(&dsi, &wbuf);

    if (cc != 64 || dsi.datasize != 0) {
        dsi_test_cleanup(&dsi);
        return -1;
    }

    for (i = 0; i < 64; i++) {
        if (dsi.commands[i] != 0xAA) {
            dsi_test_cleanup(&dsi);
            return -1;
        }
    }

    if (wbuf == NULL || wbuf < dsi.buffer || wbuf + cc > dsi.end
            || wbuf[0] != 0 || (uint8_t)wbuf[63] != 63) {
        dsi_test_cleanup(&dsi);
        return -1;
    }

    dsi_test_cleanup(&dsi);
    return 0;
}

/* Non-write commands: dsi_len itself is bounded by the quantum. */
static int utest_dsi_receive_rejects_overquantum_cmd(void)
{
    DSI dsi;
    uint8_t payload[1] = { AFP_LOGOUT };
    int ret;
    ret = dsi_test_receive(DSIFUNC_CMD, 0, 4097, payload, 1, 4096, &dsi);
    dsi_test_cleanup(&dsi);
    return ret == 0 ? 0 : -1;
}

/* A command frame with no payload at all: the dispatcher reads commands[0] to
 * pick the AFP call, so it would take it from whatever the previous request
 * left behind. Every other length check here is an upper bound. */
static int utest_dsi_receive_rejects_zero_length_cmd(void)
{
    DSI dsi;
    uint8_t payload[1] = { AFP_LOGOUT };
    int ret;
    ret = dsi_test_receive(DSIFUNC_CMD, 0, 0, payload, 0, 4096, &dsi);
    dsi_test_cleanup(&dsi);
    return ret == 0 ? 0 : -1;
}

static void dsi_test_noop_close(DSI *dsi)
{
    (void)dsi;
}

/*!
 * @brief dsi_disconnect() on dsi, a session never logged in, then on one
 *        logged in without a logout hook, then on one without a session
 *
 * @returns 0, or the number of the check that failed
 */
static int dsi_disconnect_checks(DSI *dsi, AFPObj *sess)
{
    int stdin_open = fcntl(STDIN_FILENO, F_GETFD) != -1;
    dsi->proto_close = dsi_test_noop_close;
    dsi->AFPobj = sess;

    if (dsi_disconnect(dsi) != -1 || !(dsi->flags & DSI_DISCONNECTED)) {
        return 1;
    }

    sess->uid = 1000;
    sess->logout = NULL;
    dsi->flags = 0;

    if (dsi_disconnect(dsi) != 0 || !(dsi->flags & DSI_DISCONNECTED)) {
        return 2;
    }

    dsi->AFPobj = NULL;

    if (dsi_disconnect(dsi) != -1) {
        return 3;
    }

    /* the session had no recvfile pipe to close */
    if (stdin_open && fcntl(STDIN_FILENO, F_GETFD) == -1) {
        return 4;
    }

    return 0;
}

/* dsi_disconnect() enters the disconnected state for a session that logged
 * in and refuses one that did not. login() refuses uid 0 and sets obj->uid
 * only on success, so that is the mark; the UAM's logout hook is not, since
 * the SRP, passwd and guest UAMs register none. */
static int utest_dsi_disconnect_needs_login(void)
{
    DSI dsi;
    AFPObj sess;
    int peer;
    int ret;

    if (dsi_test_open(&dsi, DSI_DATASIZ, &peer) != 0) {
        return 5;
    }

    close(peer);
    memset(&sess, 0, sizeof(sess));
    ret = dsi_disconnect_checks(&dsi, &sess);
    dsi_test_cleanup(&dsi);
    return ret;
}

static int utest_dsi_receive_valid_cmd(void)
{
    uint8_t payload[2] = {AFP_LOGIN, 0};
    DSI dsi;
    int ret;
    ret = dsi_test_receive(DSIFUNC_CMD, 0, sizeof(payload), payload,
                           sizeof(payload), 16, &dsi);

    if (ret != DSIFUNC_CMD || dsi.cmdlen != sizeof(payload)
            || memcmp(dsi.commands, payload, sizeof(payload)) != 0) {
        dsi_test_cleanup(&dsi);
        return -1;
    }

    dsi_test_cleanup(&dsi);
    return 0;
}

static int utest_dsi_receive_rejects_oversized_payload(void)
{
    DSI dsi;
    int ret;
    ret = dsi_test_receive(DSIFUNC_CMD, 0, 17, NULL, 0, 16, &dsi);

    if (ret != 0) {
        dsi_test_cleanup(&dsi);
        return -1;
    }

    dsi_test_cleanup(&dsi);
    return 0;
}

static int utest_dsi_receive_rejects_write_offset_past_payload(void)
{
    uint8_t payload[4] = {AFP_WRITE, 0, 0, 0};
    DSI dsi;
    int ret;
    ret = dsi_test_receive(DSIFUNC_WRITE, 8, sizeof(payload), payload,
                           sizeof(payload), 16, &dsi);

    if (ret != 0) {
        dsi_test_cleanup(&dsi);
        return -1;
    }

    dsi_test_cleanup(&dsi);
    return 0;
}

/* the folder of /var fixtures_keep_owners() made, and the process it made */
static char fixtures_dir[] = "/var/afpdtest-XXXXXX";
static pid_t fixtures_pid;

/*!
 * @brief Remove one entry of the fixtures' folder, its contents first
 *
 * @param[in] path  the entry, a link itself rather than its target
 * @param[in] st    unused
 * @param[in] flag  unused
 * @param[in] ftw   unused
 * @returns 0, to go on
 */
static int fixtures_entry_remove(const char *path, const struct stat *st _U_,
                                 int flag _U_, struct FTW *ftw _U_)
{
    (void)remove(path);
    return 0;
}

/*!
 * @brief Remove the folder of /var at the exit of the process that made it
 *
 * The harness's forked sessions exit too, while the folder is in use.
 */
static void fixtures_dir_remove(void)
{
    if (getpid() == fixtures_pid && chdir("/") == 0) {
        (void)nftw(fixtures_dir, fixtures_entry_remove, 16,
                   FTW_DEPTH | FTW_PHYS);
    }
}

/*!
 * @brief Make the fixtures in a folder of /var when files made in the working
 *        directory keep no owner there, as on an sshfs mount or an NFS one
 *        that maps root
 *
 * /var, unlike /tmp, lets no other user write it, as a build directory's
 * parents do not. The folder goes at the harness's exit.
 *
 * @returns 0, or -1 when no such folder could be made
 */
static int fixtures_keep_owners(void)
{
    char *const dir = fixtures_dir;
    char probe[] = "afpdtest-owner-XXXXXX";
    struct stat st;
    const int fd = mkstemp(probe);
    const bool kept = fd >= 0 && fstat(fd, &st) == 0 && st.st_uid == geteuid()
                      && (geteuid() != 0 || (fchown(fd, 1, 1) == 0
                                             && fstat(fd, &st) == 0
                                             && st.st_uid == 1));

    if (fd >= 0) {
        close(fd);
        unlink(probe);
    }

    if (kept) {
        return 0;
    }

    /* other users reach the fixtures, as they do in a build directory */
    if (mkdtemp(dir) == NULL) {
        return -1;
    }

    fixtures_pid = getpid();
    (void)atexit(fixtures_dir_remove);

    if (chmod(dir, 0755) != 0 || chdir(dir) != 0) { //NOSONAR c:S2612: the test needs this mode
        return -1;
    }

    fprintf(test_stream(), "# fixtures in %s: the working directory keeps no "
            "owners\n", dir);
    return 0;
}

/*!
 * @brief Run the afpd unit tests
 *
 * Load the test volume configuration, run the enabled tests, and report
 * their results. With --tap, report through a TAP stream and emit its plan.
 *
 * @param[in] argc  argument count
 * @param[in] argv  arguments
 * @returns 0 once every test has reported; a failed check exits with 1
 */
int main(int argc, char *argv[])
{
    int reti;
    uint16_t vid;
    uint16_t vidsys;
    struct vol *vol;
    struct vol *volsys;
    struct dir *retdir;
    struct path *path;
    int test_report_fd;
    signal(SIGPIPE, SIG_IGN);
    /* no test has logged in yet */
    dsi_test_preauth_table = afp_switch;

    /* Resolve test.conf to an absolute path before any chdir (see args[] note). */
    if (realpath("test.conf", confpath) == NULL) {
        /* fall back to the relative name; single-volume use still works */
        snprintf(confpath, sizeof(confpath), "test.conf");
    }

    if (argc == 2 && strcmp(argv[1], "--tap") == 0) {
        test_output_tap = 1;
    }

    test_report_fd = dup(STDOUT_FILENO);

    if (test_report_fd != -1) {
        test_report_stream = fdopen(test_report_fd, "w");

        if (test_report_stream == NULL) {
            close(test_report_fd);
        }
    }

    if (test_report_stream == NULL) {
        if (test_output_tap) {
            printf("Bail out! failed to initialize TAP output\n");
            fflush(stdout);
            exit(1);
        }

        test_report_stream = stdout;
    }

    if (test_output_tap) {
        setvbuf(test_report_stream, NULL, _IONBF, 0);
    }

    if (fixtures_keep_owners() != 0) {
        fprintf(test_stream(), "Bail out! no folder of /var for the fixtures: "
                               "%s\n", strerror(errno));
        exit(1);
    }

    /* initialize */
    test_section("Initializing", "============");
    /* Log to stderr, not /dev/tty: under a non-interactive runner (CI, meson
     * test, docker run) there is no controlling terminal, so /dev/tty writes
     * fail with ENXIO and every LOG() is silently dropped.  stderr is captured. */
    TEST(setuplog("default:note", "/dev/stderr", true),
         "init logging to stderr");
    TEST_int(utest_delete_veto_symlink_stays_in_volume(), 0,
             "delete veto files unlinks directory symlinks without following them");
    TEST_int(utest_delete_veto_recursive(), 0,
             "delete veto files removes matching trees and preserves ordinary files");
    TEST_int_or_skip(utest_delete_veto_dirfd_failure(), 0,
                     "delete veto files closes its directory stream when dirfd fails");
    TEST_int(utest_delete_veto_any_case(), 0,
             "delete veto files matches in either case when asked");
    TEST_int(utest_logger_reopen_keeps_files(), 0,
             "logger: log_close_all/log_reopen preserve files and private permissions");
    TEST_int(utest_lockfile_restores_umask(), 0,
             "PID files: creation and startup errors restore the caller's umask");
    TEST_int(utest_decompose_reserves_terminator(), 0,
             "decompose_w reserves space for its UTF-16 terminator");
    TEST_int(utest_fork_range_rejects_wrapped_read(), 0,
             "fork read bounds reject signed offset-plus-count overflow");
    TEST_int(utest_ad_copy_header_valid_finderinfo(), 0,
             "ad_copy_header copies a valid FinderInfo entry");
    TEST_int(utest_ad_copy_header_bounds_finderinfo(), 0,
             "ad_copy_header rejects oversized FinderInfo without overwriting destination");
    TEST_int(utest_ad_copy_header_rejects_before_writing(), 0,
             "ad_copy_header leaves the destination untouched when an entry is rejected");
    TEST_int(utest_ad_copy_header_skips_dfork(), 0,
             "ad_copy_header does not copy data-fork entries");
    /* DSI unit tests: frame acceptance, write handoff, quantum shaping. */
    TEST_int(utest_dsi_receive_accepts_full_quantum_write(DSI_WROFF_FPWRITE), 0,
             "dsi_stream_receive accepts full-quantum FPWrite in one record");
    TEST_int(utest_dsi_receive_accepts_full_quantum_write(DSI_WROFF_FPWRITEEXT), 0,
             "dsi_stream_receive accepts full-quantum FPWriteExt in one record");
    TEST_int(utest_dsi_receive_rejects_overquantum_write(DSI_WROFF_FPWRITE), 0,
             "dsi_stream_receive rejects over-quantum FPWrite data");
    TEST_int(utest_dsi_receive_rejects_overquantum_write(DSI_WROFF_FPWRITEEXT), 0,
             "dsi_stream_receive rejects over-quantum FPWriteExt data");
    TEST_int(utest_dsi_receive_rejects_overquantum_cmd(), 0,
             "dsi_stream_receive keeps strict bound for non-write commands");
    TEST_int(utest_dsi_receive_validates_doff(), 0,
             "dsi_stream_receive validates write data offset");
    TEST_int(utest_dsi_writeinit_no_duplicate_copy(), 0,
             "dsi_writeinit hands buffered payload off without copying");
    TEST_int(utest_dsi_align_quantum(), 0,
             "dsi_align_quantum terminates within floors and page-aligns");
    TEST_int(utest_readbuf_clamp(), 0,
             "netatalk_readbuf_clamp bounds the read-ahead product");
    TEST_int(utest_dsi_receive_valid_cmd(), 0,
             "DSI receive accepts valid command frame");
    TEST_int(utest_dsi_receive_rejects_oversized_payload(), 0,
             "DSI receive rejects payload larger than server quantum");
    TEST_int(utest_dsi_receive_rejects_write_offset_past_payload(), 0,
             "DSI receive rejects DSIWrite offset beyond payload");
#ifdef WITH_SPOTLIGHT
    TEST_int(utest_spotlight_rejects_empty_long_cnids(), 0,
             "Spotlight rejects long-form empty CNID array");
    TEST_int(utest_spotlight_cnid_array_types(), 0,
             "Spotlight accepts only uint64_t query item arrays");
#endif
    TEST_int(utest_dsi_receive_rejects_zero_length_cmd(), 0,
             "DSI receive rejects a command frame with no AFP function byte");
    TEST_int(utest_dsi_disconnect_needs_login(), 0,
             "dsi_disconnect enters the disconnected state for a login whose UAM has no logout hook");
#ifndef NO_DDP
    TEST_int(utest_atp_queue_push_evicts_oldest(), 0,
             "ATP queue: full queue evicts the oldest, not the arrival");
    TEST_int(utest_atp_queue_push_keeps_newest(), 0,
             "ATP queue: the packet just received is never the victim");
#endif /* NO_DDP */
    /* Config-resolution tests: self-contained fixtures with their own
     * AFPObj + temp configs.  They MUST run before the harness's own
     * config/volume init below, which leaves process state live for the
     * lock/fork tests. */
    TEST_int_or_skip(utest_conf_parse_bool(), 0,
                     "conf_parse_bool: strict boolean spellings, invalid values warn");
    TEST_int(utest_signature_rejects_stale_line_bytes(), 0,
             "signature: a line without a separator cannot reuse previous buffer bytes");
    TEST_int(utest_signature_skips_full_buffer_lines(), 0,
             "signature: full-buffer plain and quoted lines do not hide a valid signature");
    TEST_int_or_skip(utest_conf_uuid_skips_full_buffer_lines(), 0,
                     "volume UUID: full-buffer plain and quoted lines do not hide a valid UUID");
    TEST_int_or_skip(utest_conf_uuid_file_one_link(), 0,
                     "volume UUID: a user's UUID file with a second link names "
                     "no volume, root's names its volumes");
    TEST_int_or_skip(utest_conf_uuid_line_else_derived(), 0,
                     "volume UUID: a line wins, else the UUID the server's "
                     "signature and the name imply, and nothing is written");
    TEST_int_or_skip(utest_conf_uuid_quoted_or_malformed(), 0,
                     "volume UUID: a quoted UUID names its volume, a "
                     "malformed one names none, and a derived one is logged "
                     "with the line that keeps it");
    TEST_int_or_skip(utest_conf_uuid_one_run_signature(), 0,
                     "volume UUID: a signature that lasts one run derives "
                     "none, and a line still names its volume");
    TEST_int_or_skip(utest_conf_singleuser_state_paths(), 0,
                     "single-user: signature and volume uuid files live under vol dbpath, created 0700");
    TEST_int_or_skip(utest_conf_singleuser_dbpath_volume_root(), 0,
                     "single-user: a [Global] vol dbpath at a volume's path is refused");
    TEST_int_or_skip(utest_conf_dbpath_in_volume_refused(), 0,
                     "config: a volume that holds a shared volume's vol "
                     "dbpath is refused, and that volume loads");
    TEST_int_or_skip(utest_conf_private_link_refuses_itself(), 0,
                     "config: a private volume linked to / refuses itself "
                     "alone");
    TEST_int_or_skip(utest_conf_user_state_loads_private_only(), 0,
                     "config: root takes no shared volume from a config whose "
                     "state is a user's");
    TEST_int_or_skip(utest_conf_unreachable_path_logged(), 0,
                     "config: a volume path that does not exist is logged");
    TEST_int_or_skip(utest_conf_unsearchable_path_loaded(), 0,
                     "config: a shared volume whose path root may not search "
                     "loads, so its state is made");
    TEST_int_or_skip(utest_conf_session_variables_refused(), 0,
                     "config: a shared volume naming its user is skipped");
    TEST_int_or_skip(utest_conf_shared_volume_needs_group(), 0,
                     "config: a shared volume without the sessions' group is "
                     "skipped, and a private one loads");
    TEST_int_or_skip(utest_set_groups_adds_sessions_group(), 0,
                     "login: root gives a session the sessions' group, and "
                     "no group without one");
    TEST_int_or_skip(utest_conf_session_loads_after_login(), 0,
                     "session: a load before login builds no volume list, a "
                     "load after it does");
    TEST_int_or_skip(utest_conf_private_volume_state(), 0,
                     "private volume: the owner, sqlite and cnid search "
                     "inside it, a section option warned, a volume-section "
                     "$u refused");
    TEST_int_or_skip(utest_conf_private_unresolved_quiet(), 0,
                     "private volume: the master logs none whose path it "
                     "cannot resolve, and logs a shared one");
    TEST_int_or_skip(utest_conf_unchanged_conf_read_once(), 0,
                     "loader: an unchanged afp.conf is read once for an empty "
                     "volume list, a changed one again");
    TEST_int_or_skip(utest_conf_open_volume_reload(), 0,
                     "loader: a held volume is rebuilt after a failed read, "
                     "and a dropped one swept once closed");
    TEST_int_or_skip(utest_conf_reload_follows_sections(), 0,
                     "loader: a reload follows the volume names and paths of "
                     "afp.conf");
    TEST_int_or_skip(utest_conf_permission_options_require_unix_priv(), 0,
                     "volume permission options are ignored when unix priv is disabled");
    TEST_int_or_skip(utest_conf_cnid_server_listen_ignored(), 0,
                     "config: cnid server and cnid listen are ignored");
    TEST_int_or_skip(utest_conf_vol_dbnest_ignored(), 0,
                     "config: vol dbnest is ignored");
    TEST_int_or_skip(utest_conf_deprecated_options_ignored(), 0,
                     "config: retired options and a root force user are ignored");
    TEST_int_or_skip(utest_conf_force_user_no_password_change(), 0,
                     "config: force user turns set password off");
    TEST_int_or_skip(utest_conf_derived_uuid_pinned(), 0,
                     "config: the UUID a signature and a volume name imply "
                     "never changes");
    TEST_int_or_skip(utest_conf_removed_options_appletalk_parse(), 0,
                     "config: the AppleTalk parse repeats no removed-option warning");
    TEST_int_or_skip(utest_conf_ea_fallback(), 0,
                     "ea resolves volume -> preset -> [Global] -> auto-detect");
    TEST_int_or_skip(utest_conf_strict_locking_keys(), 0,
                     "strict locking key, afp read locks alias, precedence, explicitness");
    TEST_int_or_skip(utest_conf_srp_verifier_path_keys(), 0,
                     "SRP verifier path key, deprecated passwd-file alias, precedence");
    TEST_int_or_skip(utest_conf_k5_keytab_env(), 0,
                     "k5 keytab overrides the environment and survives config cleanup");
    TEST_int_or_skip(utest_conf_spotlight_results_limit_keys(), 0,
                     "spotlight results limit key, sparql results limit alias, precedence");
    TEST_int_or_skip(utest_conf_multiproto_defaults(), 0,
                     "multi protocol = yes applies the coherency defaults with notes");
    TEST_int_or_skip(utest_conf_multiproto_explicit_wins(), 0,
                     "multi protocol never overrides explicit settings, warns instead");
    TEST_int_or_skip(utest_conf_no_multiproto_regression(), 0,
                     "no multi protocol: strict locking off, freq honoured");
    TEST_int_or_skip(utest_conf_stock_defaults(), 0,
                     "stock config gets the single-accessor posture (freq 100)");
    TEST_int_or_skip(utest_conf_dircache_validation_freq_range(), 0,
                     "dircache validation freq is bounded at parse, unusable values not explicit");
    TEST_int_or_skip(utest_conf_splice_size_bounds(), 0,
                     "splice size: 4096 to 8 MiB, power of two, 1 MiB default");
    TEST_int_or_skip(utest_conf_multiproto_reverts_unusable_freq(), 0,
                     "multi protocol still defaults an unusable explicit freq to 1");
    TEST_int_or_skip(utest_conf_ea_samba_no_defaults(), 0,
                     "ea = samba selects the storage format only, no coherency defaults");
    TEST_int_or_skip(utest_conf_multiproto_ea_recommendation(), 0,
                     "multi protocol volume without ea = samba logs the recommendation");
    TEST_int_or_skip(utest_conf_samba_requires_ea(), 0,
                     "ea = samba volume without filesystem EAs fails to load");
    TEST_int_or_skip(utest_conf_samba_ea_failure_keeps_vid(), 0,
                     "volume refused for missing EAs returns its volume id");
    TEST_int_or_skip(utest_conf_multiproto_defaults_not_leaked_on_failed_volume(),
                     0,
                     "failed multi protocol volume leaves process defaults untouched");
    TEST_int_or_skip(utest_conf_multiproto_reverts_compiled_defaults(), 0,
                     "multi protocol reverts performance-oriented compiled defaults");
    TEST_int_or_skip(utest_conf_load_afp_conf_vols_locked(), 0,
                     "config loader fails closed under lock contention, state-neutral");
    TEST_int(utest_cnid_wrapper_sets_errno(), 0,
             "CNID wrapper rejection sets its own errno, not a stale one");
    TEST_int(utest_cnid_error_codes_distinct(), 0,
             "CNID error codes are distinct and clear of the errno range");
    TEST_int(utest_cnid_volume_tag_identity(), 0,
             "volume tag names the CNID table, independent of v_vid");
    TEST_int(utest_cnid_valide_byteorder(), 0,
             "CNID wrapper validates returned ids in host byte order");
    TEST_int(utest_cnid_resolve_dot_names_rejected(), 0,
             "CNID wrapper refuses '.' and '..' names as corrupt");
    TEST_int(utest_cnid_dirtab_rows(), 0,
             "CNID folder table: refused rows go to the backend");
    TEST_int(utest_cnid_dirtab_collisions(), 0,
             "CNID folder table: names that collide turn it off");
    TEST_int(utest_cnid_find_name_bound(), 0,
             "CNID wrapper accepts a MAXPATHLEN name, rejects one byte more");
    TEST_int(utest_cnid_find_seeds_together(), 0,
             "CNID wrapper: a query's seeds reach the backend in one search");
    TEST_int_or_skip(utest_conf_dircache_resolve_size(), 0,
                     "dircache_resolve_size: default, minimum, round-up, clamp");
    TEST_int_or_skip(utest_conf_listen_skips_failed_address(), 0,
                     "afp listen: an address that cannot start leaves the "
                     "others and no wildcard");
    {
        AFPObj singleuser_obj = { 0 };
        char *singleuser_args[] = { "afpd", "-u" };
        TEST(afp_options_parse_cmdline(&singleuser_obj, 2, singleuser_args),
             "parse afpd single-user command-line option");
        TEST_expr(reti = 0,
                  (singleuser_obj.cmdlineflags & OPTION_SINGLEUSER) != 0,
                  "afpd single-user command-line option sets its flag");
        singleuser_obj.options.flags = OPTION_SINGLEUSER;
        TEST_expr(reti = 0, singleuser_admits_uid(&singleuser_obj, getuid()),
                  "single-user login admits the uid that started the server");
        TEST_expr(reti = 0, !singleuser_admits_uid(&singleuser_obj, getuid() + 1),
                  "single-user login refuses every other uid");
        singleuser_obj.options.flags = 0;
        TEST_expr(reti = 0, singleuser_admits_uid(&singleuser_obj, getuid() + 1),
                  "a root service's login admits other uids");
    }
    TEST(afp_options_parse_cmdline(&obj, 3, &args[0]),
         "parse afpd command-line options");
    TEST_int(afp_config_parse(&obj, NULL), 0,
             "parse afp.conf into AFPObj config");
    obj.options.netatalk_gid = test_sessions_gid();
    TEST_int(configinit(&obj, &aspobj), 0,
             "initialize server config state");
    /* the tests act as a session of the user who runs them */
    obj.euid = geteuid();
    TEST(cnid_init(), "initialize CNID subsystem");
    TEST_int_or_skip(utest_cnid_sqlite_symlinks_rejected(), 0,
                     "sqlite CNID rejects main, WAL, and SHM symlink attacks");
    TEST_int_or_skip(utest_cnid_open_unknown_scheme_uses_sqlite(), 0,
                     "cnid_open: an unknown scheme opens the sqlite backend");
    TEST_int_or_skip(utest_cnid_was_reset(), 0,
                     "cnid_was_reset: a reset is seen by a connection opened "
                     "before it and by no other");
    TEST_int_or_skip(utest_cnid_prepare_shared_sqlite(), 0,
                     "cnid_prepare: a shared sqlite volume's state is shared "
                     "and root's for the scheme sqlite serves; a link or a "
                     "user-owned directory is refused, and a user's file or "
                     "directory at a database name gives way");
    TEST_int_or_skip(utest_cnid_prepare_widens_nothing(), 0,
                     "cnid_prepare: widens no file, folder or directory it "
                     "did not make, renames or removes no file of root's, "
                     "narrows only the volume's own directory of an earlier "
                     "release and only with no link in it, and refuses one "
                     "others may rename in");
    TEST_int_or_skip(utest_cnid_prepare_resolves_links(), 0,
                     "cnid_prepare, cnid_open: the master and a tool run as "
                     "root refuse a vol dbpath whose links lead through a "
                     "user's directory, and make nothing there");
    TEST_int_or_skip(utest_xapian_state_dirs_rooted(), 0,
                     "xapian backend: the master gives the state directories "
                     "their exact modes, refuses a user's, and moves aside an "
                     "index entry of another group or a link");
    TEST_int_or_skip(utest_cnid_prepare_refuses_open_parent(), 0,
                     "cnid_prepare: the master refuses a vol dbpath below a "
                     "directory a user owns or others may write");
    TEST_int_or_skip(utest_cnid_prepare_refuses_default_acl(), 0,
                     "cnid_prepare: on Linux the master refuses a vol dbpath "
                     "below a directory with a default ACL");
    TEST_int_or_skip(utest_cnid_shared_companions(), 0,
                     "cnid_open: a shared volume's -wal, -shm and -journal "
                     "files are root's and stay, and a session refuses "
                     "others and a directory others may rename in");
    TEST_int_or_skip(utest_cnid_unsearchable_reported(), 0,
                     "cnid_open: a shared volume that other users cannot "
                     "search to is reported at preparation and at a "
                     "session's refusal, and one the sessions' group may "
                     "search to is not");
    TEST_int_or_skip(utest_cnid_vfs_refuses_super_journal(), 0,
                     "cnid_open: SQLite deletes no file but a journal or a "
                     "WAL, empties root's in place of a delete and deletes a "
                     "link or a user's by its name, and opens no super-journal");
    TEST_int_or_skip(utest_cnid_open_scheme_case_insensitive(), 0,
                     "cnid_open: scheme names match without regard to case");
    TEST_int_or_skip(utest_cnid_open_missing_backend_refused(), 0,
                     "cnid_open: a backend this build lacks is refused");
    TEST_int(utest_cnid_scheme_registered(), 0,
             "cnid_scheme_registered: names the registered backends");
    TEST_int_or_skip(utest_cnid_sqlite_orphan_reported(), 0,
                     "cnid_open: a sqlite database left in the share root is reported");
    TEST_int_or_skip(utest_cnid_sqlite_creation_logged(), 0,
                     "cnid_open: creating a new sqlite database is logged once");
    TEST_int_or_skip(utest_cnid_sqlite_open_failure_named(), 0,
                     "cnid_open: a sqlite database that does not open is "
                     "named");
    TEST_int_or_skip(utest_cnid_sqlite_keeps_shm_lock(), 0,
                     "cnid_open: an open sqlite database keeps its shm lock");
    TEST_int_or_skip(utest_cnid_find_syntax(), 0,
                     "cnid_find: wildcards, literal '%' and '_', and case");
    TEST_int_or_skip(utest_cnid_find_exact_name(), 0,
                     "cnid_find_exact: the whole name alone, past a buffer of "
                     "names that contain it");
    TEST_int_or_skip(utest_cnid_find_query_limit(), 0,
                     "cnid_find: the results are matches of the whole query");
    TEST_int_or_skip(utest_cnid_find_name_index(), 0,
                     "cnid_find: a new sqlite database reads its name index");
    TEST_int_or_skip(utest_cnid_wipe_recreates_table(), 0,
                     "cnid_wipe: the sqlite table comes back as a new one");
    TEST_int_or_skip(utest_cnid_sqlite_schema_check(), 0,
                     "cnid_open: a sqlite table or name index unlike "
                     "netatalk's logs the dbd command that rebuilds it");
    TEST_int_or_skip(utest_cnid_sqlite_emptied_keeps_sequence(), 0,
                     "cnid_open: an emptied sqlite table hands out no CNID "
                     "twice");
    TEST_int_or_skip(utest_cnid_name_index_moves(), 0,
                     "cnid_find: the shared change log moves in bounded steps");
    TEST_int_or_skip(utest_cnid_name_index_partial(), 0,
                     "cnid_find: part of a name index on an empty table gives "
                     "way to a whole one");
    TEST_int_or_skip(utest_cnid_name_index_kept(), 0,
                     "cnid_find: the name index outlasts a failed search and "
                     "a failed move");
    TEST_int_or_skip(utest_cnid_name_index_refused(), 0,
                     "cnid_find: a name index that fails to create leaves "
                     "nothing behind");
    TEST_int_or_skip(utest_cnid_name_index_unused(), 0,
                     "cnid_find: a name index a connection cannot use stays, "
                     "and its searches read the table");
    TEST_int_or_skip(utest_cnid_name_index_prepare_broken(), 0,
                     "cnid_find: a two-seed search that does not prepare on a "
                     "broken name index ends its use");
    TEST_int_or_skip(utest_cnid_name_index_move_broken(), 0,
                     "cnid_find: a move that finds the name index broken ends "
                     "its use");
    TEST_int_or_skip(utest_cnid_name_index_long_pattern(), 0,
                     "cnid_find: a pattern past the GLOB limit reads the "
                     "table and keeps the name index");
    TEST_int_or_skip(utest_cnid_stale_names_kept(), 0,
                     "cnid_open: a stale volume keeps its row while its "
                     "full-text table stays, and goes once the table does");
    TEST_int_or_skip(utest_cnid_find_scoped_order(), 0,
                     "cnid_find: a folder search answers the folder's matches, "
                     "those above its Id first, at once and in batches, with "
                     "and without the name index");
    TEST_int_or_skip(utest_cnid_find_scoped_abandon(), 0,
                     "cnid_find: a folder search whose name index fails in "
                     "its second pass answers from the table");
    TEST_int_or_skip(utest_cnid_find_scoped_corrupt(), 0,
                     "cnid_find: a folder search leaves out entries under a "
                     "damaged or dot-named folder row or of a folder Id no "
                     "CNID holds");
    TEST_int_or_skip(utest_cnid_find_invalid_ids(), 0,
                     "cnid_find: rows whose Ids no CNID holds leave the "
                     "buffer full and more matches reported");
    TEST_int_or_skip(utest_cnid_find_latin1(), 0,
                     "cnid_find: a volume of Latin-1 names folds their "
                     "letters' case and matches no other letter");
    TEST_int_or_skip(utest_cnid_find_seeds_once(), 0,
                     "cnid_find: two seeds over the index take each match "
                     "once");
    TEST(load_afp_conf_vols(&obj, LV_ALL), "load all volumes from config");
    obj.afp_version = 34;
    /* No IPC channel or dircache hint pipe in test harness */
    obj.ipc_fd = -1;
    obj.hint_fd = -1;
    /* Set global AFPobj — normally done by afp_over_dsi() which tests bypass.
     * Before dircache_init() so the cache runs in the configured (default:
     * ARC) mode, as in production. */
    AFPobj = &obj;
    /* Both cache modes ship, so the suite runs once under each; the LRU leg
     * is the only cover for index_queue and dircache_evict() */
    const char *dcmode = getenv("AFPDTEST_DIRCACHE_MODE");

    if (dcmode != NULL && strcmp(dcmode, "lru") == 0) {
        obj.options.dircache_mode = 0;
    }

    TEST_int(dircache_init(8192), 0, "initialize dircache (8192 entries)");
    test_section(obj.options.dircache_mode ? "dircache mode: ARC"
                 : "dircache mode: LRU", "");
    TEST_int(dircache_test_ghost_trim_selection(), 0,
             "ARC ghost trim never releases the ghost being promoted");

    if (!test_output_tap) {
        fprintf(test_stream(), "\n");
    }

    /* now run tests */
    test_section("Running tests", "=============");
    TEST_expr(vid = afpd_test_openvol(&obj, "afpd_test"), vid != 0,
              "open the afpd_test volume");
    TEST_expr(vol = getvolbyvid(vid), vol != NULL,
              "resolve volume by volume id");
    /* Second volume on the ea=sys backend (metadata in EAs, not a ._ sidecar), so
     * the backend-specific tests can run both legs in-process — but only where the
     * filesystem actually supports user xattrs. The open helper does not
     * check writes, so gate on a real xattr round-trip to skip elsewhere. */
    volsys = NULL;

    if (test_capability(TEST_CAP_EA_SYS, vol)) {
        TEST_expr(vidsys = afpd_test_openvol(&obj, "afpd_test_sys"),
                  vidsys != 0,
                  "open the afpd_test_sys (ea=sys) volume");
        TEST_expr(volsys = getvolbyvid(vidsys), volsys != NULL,
                  "resolve ea=sys volume by volume id");
    }

    TEST_int_or_skip(utest_cnid_add_busy_not_fatal(vol), 0,
                     "cnid_add: contended backend classifies BUSY, not session-fatal");
    TEST_int_or_skip(utest_cnid_resolve_notfound_errno(vol), 0,
                     "cnid_resolve: not-found classifies out of the syscall errno range");
    TEST_int_or_skip(utest_cnid_corrupt_row_classified(vol), 0,
                     "cnid_get/resolve: 64-bit rows classify corrupt, never truncate");
    TEST_int_or_skip(utest_cnid_find_no_truncated_id(vol), 0,
                     "cnid_find: search results never carry a truncated id");
    TEST_int_or_skip(utest_cnid_dup_row_no_truncated_delete(vol), 0,
                     "cnid_lookup: duplicate cleanup never deletes through a truncated id");
    TEST_int_or_skip(utest_cnid_dup_row_parent_out_of_range(vol), 0,
                     "cnid_lookup: a surplus row whose parent is out of range "
                     "goes by its CNID");
    TEST_int(utest_cnid_delete_row_conditional(vol), 0,
             "cnid_delete_row: removes a row only while it records the "
             "parent, name, device and inode");
    TEST_int(utest_cnid_update_row_conditional(vol), 0,
             "cnid_update_row: rewrites a row only while it records the "
             "parent, name, device and inode");
    TEST_int_or_skip(utest_cnid_update_row_moved_keeps_other(vol), 0,
                     "cnid_update_row: a row another session moved before "
                     "the update held it keeps the other row");
    TEST_int(utest_cnid_update_row_replace_calls(vol), 0,
             "cnid_update_row: a replace that reads another row leaves it, "
             "and the row takes the stat");
    TEST_int_or_skip(utest_cnid_update_row_after_reconnect(vol), 0,
                     "cnid_update_row: a connection the server dropped "
                     "reconnects and prepares its statements again");
    TEST_int_or_skip(utest_cnid_mysql_lookup_after_drop(vol), 0,
                     "cnid_get: a lookup on a dropped MySQL session finds its "
                     "row, after a folder search that answers, or first");
    TEST_int_or_skip(utest_cnid_mysql_isdir(vol), 0,
                     "cnid_add: a MySQL table's folder flag follows the "
                     "object; its repair inserts no row and fails no "
                     "lookup");
    TEST_int_or_skip(utest_cnid_mysql_schema_check(vol), 0,
                     "cnid_open: a MySQL table unlike netatalk's logs the "
                     "dbd command that rebuilds it");
    TEST_int_or_skip(utest_cnid_mysql_find_scoped(vol), 0,
                     "cnid_find: a MySQL folder search answers the folder's "
                     "matches on every table layout, in batches that list "
                     "the folders once, and after a dropped session");
    TEST_int_or_skip(utest_cnid_mysql_failed_open_closes(vol), 0,
                     "cnid_open: a MySQL open that fails after its connect "
                     "closes the connection");
    TEST_int_or_skip(utest_cnid_update_row_dropped_in_hold(vol), 0,
                     "cnid_update_row: a connection dropped inside the hold "
                     "fails the update and leaves the row");
    TEST_int_or_skip(utest_cnid_lookup_row_changed(vol), 0,
                     "cnid_add: a stale row another session rewrote for the "
                     "object before the lookup's delete keeps its CNID");
    TEST_int_or_skip(utest_cnid_lookup_rows_changed(vol), 0,
                     "cnid_lookup: a stale row another session changed "
                     "before the lookup's delete stays");
    TEST_int(utest_cnid_row_case_renamed(vol), 0,
             "cnid_delete_row, cnid_update_row: a row renamed by case alone "
             "stays");
    TEST_int_or_skip(utest_cnid_uuid_case_keeps_table(vol), 0,
                     "cnid_open: a case-flipped volume UUID reuses the live table");
    TEST_int_or_skip(utest_cnid_sqlite_owner_only(vol), 0,
                     "cnid_open: a private volume's state is 0700/0600 and a "
                     "shared open widens it");
    TEST_int_or_skip(utest_cnid_desktop_folder_as_owner(&obj, vol), 0,
                     "FPOpenDT: the owner's session makes a private volume's "
                     "desktop folder");
    /* Last of the CNID group: recovering from the reset empties the volume's
     * table, so anything expecting a CNID minted earlier must run before it */
    TEST_int_or_skip(utest_cnid_add_depletion_resets(vol), 0,
                     "cnid_add: exhausting the CNID space reports CNID_ERR_RESET");
    /* test directory.c stuff */
    TEST_expr(retdir = dirlookup(vol, DIRDID_ROOT_PARENT), retdir != NULL,
              "dirlookup: root parent directory");
    TEST_expr(retdir = dirlookup(vol, DIRDID_ROOT), retdir != NULL,
              "dirlookup: root directory");
    TEST_expr(path = cname(vol, retdir, cnamewrap("Network Trash Folder")),
              path != NULL,
              "cname: resolve 'Network Trash Folder'");
    TEST_expr(retdir = dirlookup(vol, DIRDID_ROOT), retdir != NULL,
              "dirlookup: root directory again");
    TEST_int(getfiledirparms(&obj, vid, DIRDID_ROOT_PARENT, "afpd_test"), 0,
             "getfiledirparms: volume root");
    TEST_int(getfiledirparms(&obj, vid, DIRDID_ROOT, ""), 0,
             "getfiledirparms: root dir, empty name");
    TEST_expr(reti = createdir(&obj, vid, DIRDID_ROOT, "dir1"),
              reti == 0 || reti == AFPERR_EXIST,
              "createdir: 'dir1' (created or already exists)");
    TEST_int(getfiledirparms(&obj, vid, DIRDID_ROOT, "dir1"), 0,
             "getfiledirparms: 'dir1'");
    TEST_int(getfiledirparms(&obj, vid, DIRDID_ROOT, "\000\000"), 0,
             "getfiledirparms: null-name edge case");
    TEST_int(createfile(&obj, vid, DIRDID_ROOT, "dir1/file1"), 0,
             "createfile: 'dir1/file1'");
    TEST_int(delete (&obj, vid, DIRDID_ROOT, "dir1/file1"), 0,
             "delete: 'dir1/file1'");
    TEST_int(delete (&obj, vid, DIRDID_ROOT, "dir1"), 0,
             "delete: 'dir1' directory");
    TEST_int(createfile(&obj, vid, DIRDID_ROOT, "file1"), 0,
             "createfile: 'file1' at root");
    TEST_int(getfiledirparms(&obj, vid, DIRDID_ROOT, "file1"), 0,
             "getfiledirparms: 'file1'");
    TEST_int(delete (&obj, vid, DIRDID_ROOT, "file1"), 0,
             "delete: 'file1'");
    /* test enumerate.c stuff */
    TEST_int(enumerate(&obj, vid, DIRDID_ROOT), 0,
             "enumerate: root directory contents");
    /* dircache lifetime: dir_add error path must not double-free a stray
     * entry already queued on invalid_dircache_entries (sanitizer leg
     * aborts on the second free) */
    TEST_int(test003_dir_add_error_no_double_free(vol), 0,
             "dir_add error path: queued stray entry not freed twice");
    /* getmetadata must not expunge a valid entry when the caller's stat
     * was never filled (LNAME-only FPGetForkParms shape) */
    TEST_int(test004_getmetadata_nostat_keeps_cache(vol), 0,
             "getmetadata: unfilled stat is not external-replacement evidence");
    /* an open fork outlives its path: identity comes from the held fd,
     * and the dead path must not be minted into the dircache */
    TEST_int(test005_getmetadata_open_fork_outlives_path(vol), 0,
             "getmetadata: open fork identified via held fd when path is gone");
    /* ea=sys can hold a resource fork with no metadata EA (foreign
     * writers); the negative AD cache must not mask its length */
    TEST_int_or_skip(volsys ? test006_rflen_rfork_without_metadata(volsys)
                     : TEST_SKIP, 0,
                     "getmetadata: rfork without metadata EA reports real RFLEN");
    TEST_int(test007_add_over_existing_key_leaves_one(vol), 0,
             "dircache: adding over an existing key leaves exactly one entry");
    TEST_int(test008_reindex_over_stale_key_expunges(vol), 0,
             "dircache: re-keying onto a held name retires the stale holder");
    TEST_int(test009_file_add_over_curdir_did(vol), 0,
             "dircache: a file expunging curdir hands curdir to the volume root");
    TEST_int(test010_full_cache_accepts_adds(vol, 8192), 0,
             "dircache: a full cache keeps accepting inserts");
    TEST_int(test011_stat_refresh_drops_rights(vol), 0,
             "dircache: a stat refresh with a new ctime drops cached rights");
    TEST_int(test012_movecwd_retry_names_directory(&obj, vol), 0,
             "movecwd: a failed CNID retry logs the directory it tried");
    TEST_int(utest_movecwd_retry_refuses_link(&obj, vol), 0,
             "movecwd: a CNID retry refuses a link that took the folder's "
             "name");
    TEST_int_or_skip(utest_dangling_link_by_cnid_resolves_once(&obj, vol, vid),
                     0, "getfiledirparms: a dangling link named by its CNID "
                     "resolves once");
    TEST_int(test013_movecwd_refuses_symlinked_path(vol), 0,
             "movecwd: a path through a symlink to a folder is refused");
    TEST_int(test014_movecwd_folder_became_file(vol), 0,
             "movecwd: a file or a symlink to one fails with ENOTDIR");
    TEST_int(test015_movecwd_refuses_dotdot(vol), 0,
             "movecwd: a .. path component is refused");
    TEST_int(test016_cname_refuses_dot_names(&obj, vol), 0,
             "cname: a request naming . or .. is refused");
    TEST_int_or_skip(test017_cname_vetoes_any_case(&obj, vol), 0,
                     "cname: a vetoed or reserved name is refused in any case");
    TEST_int(utest_veto_file_any_case(), 0,
             "veto files: a name matches in either case only when asked");
    TEST_int(utest_veto_file_list_end(), 0,
             "veto files: the list's end closes its last entry, none past it");
    TEST_int(utest_veto_file_matches_elements(), 0,
             "veto files: a name matches a '/'-delimited element exactly");
    TEST_int(test018_listing_vetoes_any_case(&obj, vol), 0,
             "veto files: listings and requests fold case only when asked");
    TEST_int(utest_path_probe_case_agrees(vol), 0,
             "path_probe_case: folders are passed over, a file agrees");
    TEST_int_or_skip(utest_path_probe_case_skips_links(vol), 0,
                     "path_probe_case: a link or another file is no match");
    TEST_int(test019_cname_volume_vetoed(&obj, vol), 0,
             "cname: a veto entry for the volume's name keeps the volume");
    /* pfd cache: strict ostat equivalence (quiescent), and the
     * divergence window — probe bound + three-way sync-check no-thrash */
    TEST_int(test_pfd_ostat_equivalence(vol), 0,
             "pfd_ostat: byte-identical to ostat across the quiescent matrix");
    TEST_int(test_pfd_rename_repairs_child_path(vol), 0,
             "pfd_ostat: stale child d_fullpath repaired from re-pathed parent");
    TEST_int(test_pfd_probe_rename_detection(vol), 0,
             "pfd_ostat: rename-away caught by probe bound; no refill thrash");
    /* fork/adouble fault-injection unit tests (TEST_int_or_skip: tests that
     * cannot run on this platform/build return TEST_SKIP rather than failing) */
    TEST_int_or_skip(utest_faultinject_selftest(vol), 0,
                     "fault-injection: LD_PRELOAD interposer is active");
    TEST_int_or_skip(utest_openfork_no_fd_leak(vol), 0,
                     "afp_openfork() error path closes the leaked fork");
    TEST_int_or_skip(utest_shared_adouble_refcount_balance(vol), 0,
                     "shared adouble: ad_close() refcount balance, no early fd close");
    TEST_int_or_skip(utest_adclose_underflow_aborts(vol), 0,
                     "ad_close() hard-fails (abort) on adf_refcount underflow");
    TEST_int_or_skip(utest_ro_retry_strips_destructive_flags(vol), 0,
                     "read-only downgrade retry strips O_TRUNC (no truncate)");
    TEST_int_or_skip(utest_ad2openflags_accmode(vol), 0,
                     "ad2openflags: SETSHRMD|RDONLY promoted to O_RDWR, plain RDONLY stays RO");
    /* temporary-lock conflict scan */
    TEST_int(utest_tmplock_whole_file_meets_every_lock(vol), 0,
             "ad_tmplock: a whole-file range meets another fork's lock");
    /* delete-conflict GET / of_get_locks / ad_testlock_range unit tests */
    TEST_int_or_skip(utest_testlock_range_clamp(vol), 0,
                     "ad_testlock_range: data-zone probe is clamped, never sweeps the band");
    TEST_int_or_skip(utest_testlock_whole(vol), 0,
                     "ad_testlock_whole: one unclamped F_GETLK spanning content + band");
    TEST_int_or_skip(utest_testlock_range_no_self_report(vol), 0,
                     "ad_testlock_range: F_GETLK does not report our own band entry");
    TEST_int_or_skip(utest_testlock_range_wrlck_sees_rdlck(vol), 0,
                     "ad_testlock_range: F_WRLCK probe sees a peer's F_RDLCK band entry");
    TEST_int_or_skip(utest_of_get_locks_contract(vol), 0,
                     "of_get_locks: positional band bitmap, independent df/rf, tri-valued");
    TEST_int_or_skip(utest_of_get_locks_fastpath(vol), 0,
                     "of_get_locks: >=2-dimension whole-fd fast path, per-bit on a hit");
    TEST_int_or_skip(utest_of_get_locks_failclosed(vol), 0,
                     "of_get_locks: fail-closed/NOENT/absent-rfork (v2 backend)");
    /* same fail-closed + NORF error-handling contract on the ea=sys backend */
    TEST_int_or_skip(volsys ? utest_of_get_locks_failclosed(volsys) : TEST_SKIP, 0,
                     "of_get_locks: fail-closed/NOENT/absent-rfork (ea=sys backend)");
    TEST_int_or_skip(utest_deletefile_quirk_hazard(vol), 0,
                     "POSIX close-drops-locks hazard is real here (negative control)");
    TEST_int_or_skip(utest_deletefile_quirk(vol), 0,
                     "deletefile conflict GET through a held fd preserves the held lock");
    TEST_int_or_skip(utest_deletefile_nodelete(vol), 0,
                     "deletefile honours NODELETE (v2 backend)");
    /* ea=sys leg: only where the filesystem supports user xattrs (else volsys is
     * NULL and the test skips, like any other unmet capability). */
    TEST_int_or_skip(volsys ? utest_deletefile_nodelete(volsys) : TEST_SKIP, 0,
                     "deletefile honours NODELETE (ea=sys backend)");
    TEST_int_or_skip(utest_enumerate_hides_unreadable(&obj, vol), 0,
                     "a file its user cannot read stays out of a listing "
                     "and a search, and its parameters, rename and delete "
                     "are refused (v2 backend)");
    TEST_int_or_skip(utest_enumerate_v2_rename_refused(&obj, vol), 0,
                     "version 2: a rename and an EA listing are refused for a "
                     "file its user cannot read, a rename for one whose "
                     "metadata only root reads, and a rename moves one whose "
                     "metadata the user may only read; a write-only file's "
                     "comment is neither set nor removed");
    TEST_int_or_skip(utest_enumerate_root_batches_skip_unreadable(&obj, vol),
                     0, "the volume root in batches of one lists each name "
                     "once beside a file its user cannot read");
    TEST_int_or_skip(utest_enumerate_readable_file_shows(&obj, vol), 0,
                     "a hidden file shows in the next pass of its saved "
                     "listing once its user may read it");
    TEST_int_or_skip(volsys ? utest_enumerate_hides_unreadable(&obj, volsys)
                     : TEST_SKIP, 0,
                     "a file its user cannot read stays out of a listing "
                     "and a search, and its parameters, rename and delete "
                     "are refused (ea=sys backend)");
    /* release path: per-fork unlock, overlap release, failed-unlock log */
    TEST_int_or_skip(utest_shared_rlock(vol), 0,
                     "shared read lock: kernel lock survives first release, drops on last");
    TEST_int_or_skip(utest_overlap_strand(vol), 0,
                     "overlapping read locks: per-fork releases leave no "
                     "stranded remainder");
    TEST_int_or_skip(utest_freelock_unlck_fail_logs(vol), 0,
                     "adf_freelock: a failed F_UNLCK is logged and the entry still dropped");
    TEST_int(utest_departing_fork_frees_its_own_bytes(vol), 0,
             "adf_freelock: a departing fork's read lock frees the bytes the "
             "staying fork's lock does not hold");
    TEST_int(utest_band_slot_overlap_released_per_fork(vol), 0,
             "adf_freelock: a read lock up to another fork's band slot leaves "
             "the slot to that fork");
    TEST_int_or_skip(utest_fork_setmode_fdeny(vol), 0,
                     "fork_setmode_deny: each access mode maps to the correct deny bits");
    TEST_int(utest_of_alloc_fifo(vol), 0,
             "of_alloc: refnum==slot, never 0, of_find round-trip, FIFO reuse window");
    TEST_int(utest_of_breakdown(vol), 0,
             "of_breakdown: live forks counted by fork and access mode");
    TEST_int_or_skip(utest_recvfile_write_lands_intact(&obj, vol), 0,
                     "recvfile: a write lands intact, the next request parses");
    TEST_int_or_skip(utest_recvfile_dfull_drains_request(&obj, vol), 0,
                     "recvfile: a disk-full write drains its request");
    TEST_int_or_skip(utest_recvfile_error_drains_request(&obj, vol), 0,
                     "recvfile: a failed write drains its request");
    TEST_int_or_skip(utest_recvfile_error_leaves_no_residue(&obj, vol), 0,
                     "recvfile: a failed write leaves nothing for the next");
    TEST_int_or_skip(utest_recvfile_readonly_replies_access(&obj, vol), 0,
                     "recvfile: a read-only refusal replies access denied");
    TEST_int_or_skip(utest_recvfile_peer_close_ends_write(&obj, vol), 0,
                     "recvfile: a client closing mid-write ends the write");
    TEST_int_or_skip(utest_write_fork_eof_fails_request(&obj, vol), 0,
                     "write_fork: a payload cut by EOF fails the request");
    TEST_int_or_skip(utest_recvfile_counting_arm_fails_nothing(&obj, vol), 0,
                     "recvfile: a counting fault arm fails no splice() call");
    TEST_int_or_skip(utest_recvfile_urgent_byte_finishes_write(&obj, vol), 0,
                     "recvfile: a write past an urgent byte finishes in step");
    TEST_int_or_skip(utest_recvfile_urgent_byte_at_eof(&obj, vol), 0,
                     "recvfile: an urgent byte before EOF finishes the write");
    TEST_int_or_skip(utest_recvfile_symlink_refused(&obj, vol), 0,
                     "recvfile: a write to a symlink is refused and drained");
    TEST_int_or_skip(utest_recvfile_rfork_length(&obj, vol), 0,
                     "recvfile: a resource fork write extends its length");
    TEST_int_or_skip(utest_recvfile_rfork_failure_keeps_length(&obj, vol), 0,
                     "recvfile: a failed resource fork write keeps its length");
    TEST_int_or_skip(utest_recvfile_high_fd_waits(&obj, vol), 0,
                     "recvfile: a socket above FD_SETSIZE waits for its data");
    TEST_int_or_skip(utest_recvfile_urgent_byte_ahead_waits(&obj, vol), 0,
                     "recvfile: an urgent byte past a gap leaves the write "
                     "waiting for data");
    TEST_int_or_skip(utest_recvfile_unsplicable_fs_falls_back(&obj, vol), 0,
                     "recvfile: unsplicable files take the userspace path");
    TEST_int_or_skip(utest_recvfile_failed_copy_keeps_splice(&obj, vol), 0,
                     "recvfile: a failed copy leaves the file splicing");
    TEST_int_or_skip(utest_recvfile_socket_error_fails_request(&obj, vol), 0,
                     "recvfile: a socket error on the first splice fails the "
                     "write");
    TEST_int_or_skip(utest_recvfile_no_socket_splice_falls_back(&obj, vol), 0,
                     "recvfile: a refused socket splice falls back");
    TEST_int_or_skip(utest_recvfile_spent_budget_retries(&obj, vol), 0,
                     "recvfile: a spent pipe budget is tried again next write");
    TEST_int_or_skip(utest_recvfile_pipe2_failure_retries(&obj, vol), 0,
                     "recvfile: a write after a failed pipe2() splices");
    TEST_int_or_skip(utest_recvfile_unsplicable_file_not_spliced(&obj, vol), 0,
                     "recvfile: an unsplicable file is not spliced again");
    TEST_int_or_skip(utest_recvfile_pipe_takes_splice_size(&obj, vol), 0,
                     "recvfile: the pipe takes the size splice size asks for");
    TEST_int_or_skip(utest_recvfile_pipe_never_shrinks(&obj, vol), 0,
                     "recvfile: a small splice size leaves the pipe alone");
    TEST_int_or_skip(utest_recvfile_pipe_steps_down(&obj, vol), 0,
                     "recvfile: a refused pipe size is halved until granted");
    TEST_int_or_skip(utest_write_fork_short_write_fails_request(&obj, vol), 0,
                     "write_fork: a short fork write fails the request");
    TEST_int_or_skip(utest_write_fork_payload_over_count_refused(&obj, vol), 0,
                     "write_fork: a payload past its ReqCount is refused");
    TEST_int_or_skip(utest_write_fork_asp_over_count_refused(vol), 0,
                     "write_fork: AppleTalk data past its ReqCount is refused");
    TEST_int_or_skip(utest_write_fork_zero_count_replies_offset(&obj, vol), 0,
                     "write_fork: a ReqCount of 0 replies its offset");
    TEST_int_or_skip(utest_write_fork_end_past_2gib_refused(&obj, vol), 0,
                     "write_fork: a 32-bit end write past 2 GiB is refused");
    TEST_int_or_skip(utest_write_fork_dfork_past_off_t_refused(&obj, vol), 0,
                     "write_fork: a data fork write past off_t is refused");
    TEST_int_or_skip(utest_write_fork_rfork_past_off_t_refused(&obj, vol), 0,
                     "write_fork: a resource fork write past off_t is refused");
    TEST_int_or_skip(utest_write_fork_rfork_end_after_append(&obj, vol), 0,
                     "write_fork: a resource fork end write follows an append");
    TEST_int_or_skip(utest_byte_lock_rfork_end_after_append(&obj, vol), 0,
                     "FPByteRangeLock: a resource fork end lock follows an append");
    TEST_int_or_skip(utest_write_fork_short_block_refused(&obj, vol), 0,
                     "write_fork: a block too short for its ReqCount is refused");
    TEST_int_or_skip(utest_dsi_write_command_refused_in_command_frame(), 0,
                     "DSI: a write command in a DSICommand is refused");
    TEST_int_or_skip(utest_dsi_write_frame_drained(), 0,
                     "DSI: a DSIWrite no write command takes is drained");
    TEST_int_or_skip(utest_dsi_spurious_command_drains_nothing(), 0,
                     "DSI: a spurious command leaves the next request whole");
    TEST_int_or_skip(utest_dsi_write_refused_pwdexpired_drained(), 0,
                     "DSI: an expired password's refusal drains a DSIWrite");
    TEST_int_or_skip(utest_dsi_replayed_read_reads_again(vol), 0,
                     "DSI: a replayed read reads again");
    TEST_int_or_skip(utest_dsi_replayed_refusal_carries_no_data(vol), 0,
                     "DSI: a replayed refusal carries no read data");
    TEST_int_or_skip(utest_dsi_streamed_read_takes_replay_slot(vol), 0,
                     "DSI: a streamed read leaves no older entry in its slot");
    TEST_int_or_skip(utest_dsi_stalled_write_disconnects(vol), 0,
                     "DSI: a write whose client falls silent times out");
    TEST_int_or_skip(utest_recvfile_stalled_write_disconnects(vol), 0,
                     "recvfile: a write whose client falls silent times out");
    TEST_int_or_skip(utest_dsi_term_lets_write_finish(vol), 0,
                     "DSI: a termination lets a write still arriving finish");
    TEST_int_or_skip(utest_login_user_logs_out(), 0,
                     "FPLogin: a login from root serves from a worker with no "
                     "root and none of the login's descriptors, and its parent "
                     "logs out with root's rights");
    TEST_int_or_skip(utest_login_parent_passes_term(), 0,
                     "FPLogin: the master's SIGTERM reaches the worker through "
                     "its parent, which then logs out");
    TEST_int_or_skip(utest_login_parent_passes_signals(vol), 0,
                     "FPLogin: the master's SIGUSR1, SIGUSR2, SIGQUIT and "
                     "SIGHUP reach the worker through its parent");
    TEST_int_or_skip(utest_login_stopped_worker_ended(), 0,
                     "FPLogin: a stopped worker is ended, and its parent "
                     "logs out");
    TEST_int_or_skip(utest_login_worker_dies_with_parent(), 0,
                     "FPLogin: a worker ends with the parent a SIGKILL ends");
    TEST_int_or_skip(utest_login_worker_sends_veto_notice(), 0,
                     "FPLogin: a worker tells its client of a vetoed name");
    TEST_int_or_skip(utest_login_drops_kept_capabilities(), 0,
                     "FPLogin: a session drops capabilities kept past its "
                     "setuid() and logs in");
    TEST_int_or_skip(utest_login_hooks_lack_sessions_group(), 0,
                     "FPLogin: a split session's FCE notify script runs as "
                     "the user, with the session's umask, outside the "
                     "sessions' group");
    TEST_int_or_skip(utest_login_stopped_hook_ended(), 0,
                     "FPLogin: a split session's parent ends a stopped "
                     "command, and the worker waiting for it serves on");
    TEST_int_or_skip(utest_login_stop_amid_request_ended(), 0,
                     "FPLogin: a split session's parent ends a worker "
                     "stopped amid a command's request");
    TEST_int_or_skip(utest_login_held_hook_wait_ends(), 0,
                     "FPLogin: the master's SIGTERM ends a worker waiting "
                     "for a held command");
    TEST_int_or_skip(utest_login_worker_child_holds_socket(), 0,
                     "FPLogin: a split session's parent ends with its "
                     "worker, though the worker's child holds their socket");
    TEST_int_or_skip(utest_dsi_close_hints_written_fork(vol), 0,
                     "DSI: a closed session hints the file it wrote");
    TEST_int_or_skip(utest_dsi_term_closes_ipc_first(vol), 0,
                     "DSI: a terminated session closes its IPC channel first");
    TEST_int_or_skip(utest_dsi_handoff_logs_out(), 0,
                     "DSI: a session handing its connection over holds it "
                     "until the old session has it, and logs out");
    TEST_int_or_skip(utest_dsi_handoff_term_logs_out(vol), 0,
                     "DSI: a session ending in a failed hand-off logs out");
    TEST_int_or_skip(utest_dsi_handoff_refused_at_once(), 0,
                     "DSI: a hand-off the master refuses answers the refusal");
    TEST_int_or_skip(utest_dsi_handoff_unsent_shuts_pair(vol), 0,
                     "DSI: a hand-off whose send fails answers AFPERR_MISC and "
                     "shuts the session's end of the pair");
    TEST_int_or_skip(utest_dsi_handoff_keeps_timer(vol), 0,
                     "DSI: a failed hand-off keeps the timer it stopped");
    TEST_int_or_skip(utest_dsi_disconnected_term_logs_out(), 0,
                     "DSI: a disconnected session a termination ends logs out");
    TEST_int_or_skip(utest_dsi_disconnected_expiry_logs_out(), 0,
                     "DSI: a disconnected session logs out as its time ends");
    TEST_int_or_skip(utest_login_refused_logs_out(), 0,
                     "FPLogin: a refused login logs out of the accepting UAM");
    TEST_int_or_skip(utest_login_again_refused(), 0,
                     "FPLogin: a logged-in session takes no second login or "
                     "FPLoginCont, and keeps its first logout");
    TEST_int_or_skip(utest_dsi_forced_user_logs_out(), 0,
                     "DSI: a session under force user, and force group, serves "
                     "as the forced ids and logs out at its close");
    TEST_int_or_skip(utest_dsi_logout_state(vol, DSP_STATE_ROOT_DIR), 0,
                     "DSI: a session logs out from the root directory");
    TEST_int_or_skip(utest_dsi_logout_state(vol, DSP_STATE_CHILD), 0,
                     "DSI: a logout's child process leaves its exit status");
    TEST_int_or_skip(utest_dsi_logout_state(vol, DSP_STATE_FAULTS), 0,
                     "DSI: a logout leaves the fault signals deliverable");
    TEST_int_or_skip(utest_disconnect_needs_dsi(), 0,
                     "FPDisconnectOldSession: a session without DSI refuses");
    TEST_int_or_skip(utest_dsi_reconnect_takes_over_stalled_write(vol), 0,
                     "DSI: a reconnect takes over a session stalled in a write");
    TEST_int_or_skip(utest_dsi_reconnect_drops_stalled_tick(vol), 0,
                     "DSI: a reconnect drops a tick its stalled write left");
    TEST_int_or_skip(utest_dsi_reconnect_after_write_timeout(vol), 0,
                     "DSI: a reconnect takes over a session whose write timed out");
    TEST_int_or_skip(utest_dsi_reconnect_takes_over_stalled_read(vol), 0,
                     "DSI: a reconnect takes over a session stalled in a read");
    TEST_int_or_skip(utest_dsi_reconnect_after_read_timeout(vol), 0,
                     "DSI: a reconnect takes over a read that timed out");
    TEST_int_or_skip(utest_dsi_term_ends_stalled_read(vol), 0,
                     "DSI: a termination ends a session stalled in a read");
    TEST_int_or_skip(utest_dsi_term_finishes_read(vol), 0,
                     "DSI: a termination lets a read the client takes finish");
    TEST_int_or_skip(utest_dsi_reconnect_counts_ticks_afresh(), 0,
                     "DSI: a reconnect counts the new connection's silence afresh");
    TEST_int_or_skip(utest_dsi_stray_sigurg_keeps_session(), 0,
                     "DSI: a SIGURG with no takeover leaves the session serving");
    TEST_int_or_skip(utest_dsi_reload_keeps_afp2_session(vol), 0,
                     "DSI: a reload ends an AFP 3 session after a pause, and "
                     "an AFP 2 one, one with a file open, one not paused and "
                     "one with a request waiting serve on");
    TEST_int_or_skip(utest_dsi_term_served_after_stalled_header(), 0,
                     "DSI: a termination is served once a stalled header times out");
    TEST_int_or_skip(utest_dsi_slow_write_completes(vol), 0,
                     "DSI: a write with pauses shorter than the timeout completes");
    TEST_int_or_skip(utest_dsi_long_listing_tickles(vol), 0,
                     "DSI: a long directory read sends the client tickles meanwhile");
    TEST_int_or_skip(utest_dsi_short_listing_no_tickle(vol), 0,
                     "DSI: a directory read that ends within 2 s gets no tickle");
    TEST_int_or_skip(utest_dsi_no_tickle_asleep(vol), 0,
                     "DSI: a sleeping session's long directory read gets no tickle");
    TEST_int_or_skip(utest_dsi_no_tickle_without_room(vol), 0,
                     "DSI: a tickle goes out only when the socket has room");
    TEST_int_or_skip(utest_dsi_cut_tickle_finished(vol), 0,
                     "DSI: a tickle the socket takes in pieces reaches the client whole");
    TEST_int_or_skip(utest_login_worker_tickles(vol), 0,
                     "FPLogin: a split session's worker runs the tickle "
                     "thread");
    TEST_int_or_skip(utest_dsi_dead_signal_pipe_ends_session(), 0,
                     "DSI: a session whose signal pipe fails ends");
    TEST_int_or_skip(utest_delete_file_whatever_sidecar_holds(vol), 0,
                     "FPDelete: a file is deleted whatever its sidecar holds");
    TEST_int_or_skip(utest_closefork_empty_sidecar_own_folder(vol), 0,
                     "FPCloseFork: the fork's own empty sidecar is deleted");
    TEST_int_or_skip(utest_write_fork_asp_failure_unlocks(vol), 0,
                     "write_fork: a failed AppleTalk write clears its lock");
    TEST_int_or_skip(utest_sendfile_read_lands_intact(&obj, vol), 0,
                     "sendfile: a reply through a small buffer lands intact");
    TEST_int_or_skip(utest_sendfile_header_failure_sends_nothing(&obj, vol), 0,
                     "sendfile: no file data follows a failed header send");
    TEST_int_or_skip(utest_sendfile_partial_header_lands_intact(&obj, vol), 0,
                     "sendfile: a header sent in pieces lands whole");
    TEST_int(utest_dsi_close_frame_unless_mid_reply(&obj, vol), 0,
             "dsi_close: CloseSession goes out unless a reply is under way");
    TEST_int_or_skip(utest_sendfile_short_fork_ends_session(&obj, vol), 0,
                     "sendfile: a fork short of its length ends the session");
    TEST_int_or_skip(utest_buffered_short_fork_ends_session(&obj, vol), 0,
                     "FPRead: a buffered reply the fork cuts short ends the "
                     "session");
    TEST_int_or_skip(utest_sendfile_large_reply_keeps_session(&obj, vol), 0,
                     "sendfile: a 32-bit reply of 2 GiB keeps the session");
    TEST_int_or_skip(utest_sendfile_read_ext_fits_dsi_length(&obj, vol), 0,
                     "FPReadExt: an 8 GiB read gets the largest DSI reply");
    TEST_int_or_skip(utest_buffered_read_ext_fits_dsi_length(&obj, vol), 0,
                     "FPReadExt: an 8 GiB buffered read gets the largest "
                     "DSI reply");
    TEST_int_or_skip(utest_sendfile_refused_file_sent_from_buffer(&obj, vol), 0,
                     "sendfile: a file sendfile refuses goes through a buffer");
    TEST_int(utest_geticon_within_reply_buffer(vol), 0,
             "FPGetIcon: a read larger than the reply buffer is refused");
    TEST_int(utest_geticoninfo_walks_by_index(vol), 0,
             "FPGetIconInfo: each index finds its entry, in any order");
    TEST_int_or_skip(utest_geticoninfo_follows_no_link(vol), 0,
                     "FPGetIconInfo: no icon comes through a link in the "
                     "desktop database, nor from a user's desktop folder");
    TEST_int_or_skip(utest_setdeskowner_follows_no_link(vol), 0,
                     "desktop database: a volume root's group or mode change "
                     "reaches no file through a link");
    TEST_int_or_skip(utest_icon_failed_io_replies_misc(vol), 0,
                     "FPGetIcon, FPGetIconInfo: a failed open, read or seek "
                     "answers AFPERR_MISC");
    TEST_int_or_skip(utest_addicon_failed_io_replies_misc(vol), 0,
                     "FPAddIcon: a failed icon file open, read or seek "
                     "replies AFPERR_MISC");
    TEST_int_or_skip(utest_addicon_locks_icon_file(vol), 0,
                     "FPAddIcon: a request locks the icon file it writes");
    TEST_int(utest_addicon_lock_wait_bounded(vol), 0,
             "FPAddIcon: a lock another process keeps is given up on");
    TEST_int_or_skip(utest_addicon_asp_failure_reported(vol), 0,
                     "FPAddIcon: AppleTalk reports a failed scan or open");
    TEST_int(utest_addicon_failed_request_adds_no_entry(vol), 0,
             "FPAddIcon: a request that fails adds no entry");
    TEST_int(utest_addicon_stores_icon_by_type(vol), 0,
             "FPAddIcon: an icon is stored whole and replaced by its type");
    TEST_int(utest_addicon_overwrites_torn_header(vol), 0,
             "FPAddIcon: an icon goes over a torn header, not after it");
    TEST_int(utest_addicon_overwrites_short_entry(vol), 0,
             "FPAddIcon: an icon goes over an entry short of its bits");
    TEST_int(utest_geticoninfo_null_creator_walks_file(vol), 0,
             "FPGetIconInfo: the null creator walks its icon file");
    TEST_int(utest_virtual_icon_fork_frees_adouble(&obj, vol), 0,
             "virtual icon: closing the fork frees its adouble");
    TEST_int(utest_virtual_icon_read_from_reply_buffer(&obj, vol), 0,
             "virtual icon: a read is answered from the reply buffer");
    TEST_int_or_skip(utest_sendfile_reconnect_session_ends(&obj, vol), 0,
                     "FPRead: a failed read ends a session left by a "
                     "failed reconnect");
    TEST_int_or_skip(utest_dsi_broken_reply_ends_session(&obj, vol), 0,
                     "DSI: a handler's broken reply ends the session");
    TEST_int_or_skip(utest_reconnect_sigterm_sends_attention(&obj, vol), 0,
                     "afp_dsi_die: a session left by a failed reconnect gets "
                     "the shutdown notice");
    TEST_int_or_skip(utest_copy_fork_writes_whole_or_fails(vol), 0,
                     "copy_fork: writes that stop short still copy the fork, "
                     "a write of nothing fails it");
    TEST_int(utest_rfork_cache_held_open_append_read_whole(&obj, vol), 0,
             "rfork cache: a fork grown while held open reads whole");
    TEST_int(utest_rfork_cache_stale_length_read_whole(&obj, vol), 0,
             "rfork cache: a fork longer than its recorded length reads "
             "whole");
    TEST_int(utest_buffered_read_stays_in_quantum(&obj, vol), 0,
             "FPRead: buffered reply pieces stay inside the quantum");
    TEST_int(utest_rfork_cache_read_stays_in_quantum(&obj, vol), 0,
             "rfork cache: reply pieces stay inside the quantum");
    TEST_int_or_skip(utest_buffered_short_first_piece_replies(&obj, vol), 0,
                     "FPRead: a short first buffered piece is the reply");
    TEST_int_or_skip(utest_buffered_read_error_replies_misc(&obj, vol), 0,
                     "FPRead: a failed read of the fork answers AFPERR_MISC");
    TEST_int_or_skip(utest_asp_read_unlocks_its_range(&obj, vol), 0,
                     "FPRead: AppleTalk clears the range it locked");
    TEST_int(utest_symlink_read_from_offset(&obj, vol), 0,
             "FPRead: a symlink reads from the offset asked for");
    TEST_int(utest_offcnt_stat_causes(&obj, vid), 0,
             "offspring count: each walk is attributed to one cause");
    TEST_int(utest_offcnt_hard_create_existing(&obj, vid), 0,
             "offspring count: hard create over an existing file adds nothing");
    TEST_int_or_skip(volsys
                     ? utest_offcnt_hard_create_over_symlink(&obj, vidsys)
                     : TEST_SKIP, 0,
                     "offspring count: a create over an existing symlink adds "
                     "nothing");
    TEST_int(utest_offcnt_create_over_symlink_keeps_link(&obj, vid), 0,
             "offspring count: a create over a symlink keeps the link on a "
             "sidecar volume");
    TEST_int(utest_offcnt_hard_create_through_link(&obj, vid), 0,
             "offspring count: a create through a dangling link counts the "
             "entry it adds");
    TEST_int_or_skip(utest_offcnt_access_refreshes_cache(&obj, vid), 0,
                     "offspring count: FPAccess refreshes the cached stat");
    TEST_int_or_skip(utest_access_delete_right_follows_parent(&obj, vid), 0,
                     "FPAccess: a file's delete right follows the parent's ACL");
    TEST_int(utest_resolveid_healed_folder_keeps_ids(&obj, vid), 0,
             "FPResolveID: a healed folder keeps its file IDs");
    TEST_int(utest_offcnt_params_keep_metadata(&obj, vid), 0,
             "offspring count: FPGetFileDirParms keeps the metadata it reads");
    TEST_int(utest_offcnt_fresh_stat_refreshes_cache(&obj, vid), 0,
             "offspring count: a fresh stat refreshes the cached ctime");
    TEST_int_or_skip(utest_byte_locks_scan_in_start_order(&obj, vol), 0,
                     "byte locks: ranges taken out of start order stay held "
                     "through the strict-locking reads that meet them");
    TEST_int_or_skip(utest_write_reads_size_only_when_used(&obj, vol), 0,
                     "FPWrite: fork size read only when a write uses it");
    TEST_int_or_skip(utest_tmplock_covers_uncovered_bytes_only(&obj, vol), 0,
                     "strict locking: a request locks only the bytes no "
                     "recorded lock covers and leaves every lock as it was");
    TEST_int_or_skip(utest_tmplock_read_lock_covers_read(&obj, vol), 0,
                     "strict locking: a read inside a read-only fork's lock "
                     "makes no kernel call");
    TEST_int_or_skip(utest_tmplock_refused_stretch_undoes_the_taken(&obj, vol),
                     0, "strict locking: a refused stretch releases the "
                     "stretches taken before it");
    TEST_int(utest_volume_scan_counts_no_band(&obj, vol), 0,
             "vol size limit: a bundle without bands adds no usage");
    TEST_int(utest_rfork_no_access_opens_share_their_slot(&obj, vol), 0,
             "FPOpenFork: two no-access opens of a resource fork share the "
             "band's last slot, which the last close frees");
    TEST_int(utest_volume_scan_resets_appended(&obj, vol), 0,
             "vol size limit: a usage scan replaces the appended count");
    TEST_int(utest_rfork_cache_hit_sends_cached_bytes(&obj, vol), 0,
             "rfork cache: hits are sent without a copy");
    TEST_int(utest_rfork_cache_stale_length_reads_fork(&obj, vol), 0,
             "rfork cache: a stale length is dropped, not served");
    TEST_int(utest_rfork_cache_finds_name_on_disk(&obj, vol), 0,
             "rfork cache: a fork is found by its name on disk");
    TEST_int(utest_rfork_cache_checks_identity(&obj, vol), 0,
             "rfork cache: an entry serves only the file it describes");
    TEST_int(utest_ipc_sender_from_pipe(), 0,
             "IPC: the parent knows a session by its pipe and its first "
             "login report, and a short header closes the channel");
    TEST_int_or_skip(utest_ipc_channels_pass_down_only(), 0,
                     "IPC: a session's channels carry no descriptor to the "
                     "parent");
    TEST_int(utest_ipc_handoff_same_user_only(), 0,
             "IPC: a reconnect goes over only between one user's sessions, "
             "a refused one hears of it at once, and the parent keeps each "
             "end it passed until its session has it");
    TEST_int(utest_ipc_handoff_past_shadowed_token(), 0,
             "IPC: a reconnect reaches its user's own session though another "
             "user's session holds its token");
#ifdef HAVE_PAM
    TEST_int(utest_ipc_changepw_served(), 0,
             "IPC: a password change goes to the password service, and a "
             "server without one refuses it at once");
    TEST_int(utest_pwsrv_check_request(), 0,
             "password service: only the session's own account, NUL-ended");
    TEST_int(utest_pwsrv_one_change_per_session(), 0,
             "password service: one change at a time per logged-in session");
    TEST_int_or_skip(utest_pwsrv_failed_pass_refused(vol), 0,
                     "password service: a session whose end the master cannot "
                     "pass hears a refusal at once");
    TEST_int(utest_pwsrv_stopped_helper_killed(), 0,
             "password service: a helper that stopped is killed");
    TEST_int(utest_pwsrv_refuses_other_account(), 0,
             "password service: a helper refuses another account's password");
    TEST_int(utest_pwsrv_helper_keeps_log(), 0,
             "password service: a helper writes to the log the master holds "
             "and opens none by its name");
    TEST_int(utest_pwsrv_session_end_stops_wait(), 0,
             "password service: a session told to end stops waiting for "
             "the master's pass or its helper");
    TEST_int(utest_pwsrv_waits_for_helper_close(), 0,
             "password service: a session waits for its helper's close, "
             "however long it takes");
#endif
    TEST_int(utest_hint_relay_drops_repeats(&obj, vol), 0,
             "hint relay: a sender's repeated refresh is buffered once");
    TEST_int(utest_hint_relay_resets_per_sender(&obj, vol), 0,
             "hint relay: a volume reset goes out after another session's "
             "in the same second");
    TEST_int(utest_fork_first_change_hints_siblings(&obj, vol), 0,
             "fork: the first change and the close hint sibling sessions");
    TEST_int(utest_rfork_cache_drops_every_link_name(&obj, vol), 0,
             "rfork cache: a write through one hard link drops the other "
             "name's cached fork");
    TEST_int(utest_rfork_cache_skips_fill_while_written(&obj, vol), 0,
             "rfork cache: no fill while another session writes the fork");
    TEST_int_or_skip(utest_rfork_cache_skips_symlink_fill(&obj, vol), 0,
                     "rfork cache: no fill from a symlink's resource fork");
    TEST_int(utest_rfork_cache_lookup_only_inside_fork(&obj, vol), 0,
             "rfork cache: looked up only for a read inside the fork");
    TEST_int_or_skip(utest_fce_ignore_directories(&obj, vol), 0,
                     "FCE: ignore directories match at a name boundary");
    TEST_int_or_skip(utest_fce_clock_read_only_when_held(&obj, vol), 0,
                     "FCE: clock read only while a close event is held");
    TEST_int(utest_virtual_icon_write_takes_open_lock(&obj, vol), 0,
             "virtual Icon: its first write takes the open lock");
    TEST_int(utest_virtual_icon_refused_write_stays_virtual(&obj, vol), 0,
             "virtual Icon: a refused first write leaves the fork virtual");
    TEST_int(utest_virtual_icon_second_write_keeps_locks(&obj, vol), 0,
             "virtual Icon: a second fork's first write keeps the first's "
             "locks");
    TEST_int(utest_refused_open_keeps_sibling_fork(&obj, vol), 0,
             "FPOpenFork: a refused open leaves the file's open fork whole");
    TEST_int(utest_reader_close_keeps_writer(&obj, vol), 0,
             "FPCloseFork: a reader's close leaves the fork's writer working");
    TEST_int_or_skip(utest_emptied_rfork_close_spares_new_file(&obj, vol), 0,
                     "FPCloseFork: an emptied fork's close spares the file "
                     "that took its name");
    TEST_int_or_skip(utest_emptied_rfork_close_keeps_sidecar(&obj, vol), 0,
                     "FPCloseFork: an emptied fork's ._ file stays on a "
                     "read-only volume and under another open of the fork");
    TEST_int_or_skip(utest_rfork_unchanged_close_skips_metadata(&obj, vol), 0,
                     "FPCloseFork: an unchanged resource fork's close "
                     "re-reads its header and not its metadata");
    TEST_int_or_skip(utest_rfork_readonly_close_sees_growth(&obj, vol), 0,
                     "FPCloseFork: a read-only fork's close reads a ._ file "
                     "another process grew under it");
    TEST_int_or_skip(utest_rfork_close_refreshes_shared(&obj, vol), 0,
                     "FPCloseFork: a shared adouble's close reads the header "
                     "another process changed");
    TEST_int_or_skip(utest_icon_readonly_close_converts_first(&obj, vol), 0,
                     "FPCloseFork: the root Icon file's read-only close "
                     "converts a rewritten ._ file before its removal test");
    TEST_int_or_skip(utest_rfork_open_measures_sidecar_once(&obj, vol), 0,
                     "FPOpenFork: a resource fork's open measures its "
                     "sidecar once, by its descriptor");
    TEST_int_or_skip(utest_rfork_join_measures_held_descriptor(&obj, vol), 0,
                     "FPOpenFork: a second open of a held resource fork "
                     "takes the length of the descriptor it joins");
    TEST_int_or_skip(utest_folder_entry_keeps_metadata_read(&obj, vol), 0,
                     "dircache: a listing's new folder entry keeps the "
                     "metadata its id lookup read");
    TEST_int_or_skip(utest_catsearch_entry_keeps_metadata_read(&obj, vol), 0,
                     "FPCatSearch: a search's new folder entry keeps the "
                     "metadata its id lookup read");
    TEST_int_or_skip(utest_rfork_open_probes_bands_for_deny_only(&obj, vol), 0,
                     "FPOpenFork: an open probes an open band for the deny "
                     "request that consults it alone");
    TEST_int_or_skip(utest_rfork_open_skips_acl_read_mode_grants(&obj, vol), 0,
                     "FPOpenFork: an open reads no ACL when the mode bits "
                     "grant the access");
    TEST_int_or_skip(utest_shared_rfork_length_survives_rsrc_close(&obj, vol),
                     0,
                     "FPCloseFork: a shared adouble keeps the resource fork "
                     "length after the fork's close");
    TEST_int_or_skip(utest_shared_rfork_length_survives_failed_open(&obj, vol),
                     0,
                     "FPOpenFork: a shared adouble keeps the resource fork "
                     "length past a failed resource fork open");
    TEST_int_or_skip(utest_emptied_sidecar_goes_under_bad_metadata(&obj, vol),
                     0,
                     "FPCloseFork: an emptied resource fork's ._ file goes "
                     "although the metadata EA does not parse");
    TEST_int_or_skip(utest_shared_rfork_length_survives_bad_sidecar(&obj, vol),
                     0,
                     "FPOpenFork: a shared adouble keeps the resource fork "
                     "length past an open of a sidecar whose header does not "
                     "parse");
    TEST_int_or_skip(utest_readonly_volume_close_reads_nothing(&obj, vol), 0,
                     "FPCloseFork: a read-only fork's close on a read-only "
                     "volume reads neither the header nor the metadata");
    TEST_int(utest_closed_fork_drops_its_open_bit(&obj, vol), 0,
             "attributes: a fork closed beside an open fork drops its "
             "open-fork bit at once");
    TEST_int(utest_open_forks_report_both(&obj, vol), 0,
             "attributes: a resource fork open alone reports its open-fork bit "
             "and beside a data fork both");
    TEST_int(utest_peer_data_fork_shows_in_attributes(&obj, vol), 0,
             "attributes: a peer's open data fork shows in the word read "
             "from disk");
    TEST_int_or_skip(utest_cached_rfork_open_opens_data_file_only(&obj, vol), 0,
                     "rfork cache: a cached fork's open opens the data file "
                     "alone and replies as the sidecar's open");
    TEST_int_or_skip(utest_cached_rfork_read_stats_sidecar_once(&obj, vol), 0,
                     "rfork cache: a cached fork's read stats the sidecar once "
                     "and serves the buffer");
    TEST_int_or_skip(utest_cached_rfork_close_closes_one_descriptor(&obj, vol),
                     0, "rfork cache: a cached fork's close closes one "
                     "descriptor and reads no header");
    TEST_int_or_skip(utest_cached_rfork_lock_takes_own_reference(&obj, vol), 0,
                     "rfork cache: a cached fork's lock takes its own "
                     "resource fork reference");
    TEST_int_or_skip(utest_cached_rfork_release_without_lock(&obj, vol), 0,
                     "rfork cache: a cached fork's release of no lock and a "
                     "malformed lock open nothing");
    TEST_int_or_skip(utest_cached_rfork_read_sees_rewrite(&obj, vol), 0,
                     "rfork cache: a cached fork reads the sidecar another "
                     "process rewrote");
    TEST_int(utest_cached_rfork_read_after_buffer_drop(&obj, vol), 0,
             "rfork cache: a cached fork reads through its descriptor once "
             "the buffer goes");
    TEST_int(utest_cached_rfork_meets_deny_read(&obj, vol), 0,
             "rfork cache: a cached fork meets the deny-read bands");
    TEST_int(utest_cached_rfork_file_params_keep_metadata(&obj, vol), 0,
             "rfork cache: the file parameters of a cached fork's file come "
             "from its header");
    TEST_int(utest_cached_rfork_close_drops_its_open_bit(&obj, vol), 0,
             "rfork cache: a cached fork closed beside a data fork drops its "
             "open-fork bit");
    TEST_int_or_skip(utest_cached_rfork_second_open_joins(&obj, vol), 0,
                     "rfork cache: a second open joins a cached fork's adouble");
    TEST_int_or_skip(utest_cached_rfork_missing_sidecar_reads_eof(&obj, vol), 0,
                     "rfork cache: a cached fork whose sidecar went reads "
                     "nothing");
    TEST_int_or_skip(utest_cached_rfork_short_sidecar_reads_eof(&obj, vol), 0,
                     "rfork cache: a cached fork whose sidecar was cut to its "
                     "header reads an empty fork");
    TEST_int_or_skip(utest_cached_rfork_bad_sidecar_read_refused(&obj, vol), 0,
                     "rfork cache: a cached fork refuses a sidecar whose "
                     "header does not parse");
    TEST_int_or_skip(utest_cached_rfork_unreadable_sidecar_read_refused(&obj,
            vol), 0,
                     "rfork cache: a cached fork refuses a read the sidecar's "
                     "mode refuses");
    TEST_int_or_skip(utest_cached_rfork_renamed_file_read_refused(&obj, vol),
                     0, "rfork cache: a cached fork whose file was renamed "
                     "refuses a read and keeps its length");
    TEST_int_or_skip(utest_hard_link_takes_base_open(&obj, vol), 0,
                     "rfork cache: a hard link's resource fork opens its "
                     "sidecar");
    TEST_int_or_skip(utest_root_icon_takes_base_open(&obj, vol), 0,
                     "rfork cache: the root Icon file's resource fork opens "
                     "its sidecar");
    TEST_int_or_skip(utest_cached_rfork_strict_locking_takes_base_open(&obj,
            vol), 0,
                     "rfork cache: under strict locking a resource fork opens "
                     "its sidecar");
    TEST_int_or_skip(utest_symlink_rfork_close_keeps_cnids(&obj, vol), 0,
                     "FPCloseFork: a symlink's resource fork keeps the CNIDs");
    TEST_int(utest_emptied_icon_close_deletes_file(&obj, vol), 0,
             "fork close: an emptied Icon file goes with its AppleDouble file, "
             "CNID, entry, count and a hint, not under an open fork");
    TEST_int(utest_emptied_icon_close_keeps_data(&obj, vol), 0,
             "fork close: an emptied Icon file stays on a read-only volume, "
             "under DeleteInhibit and while its data fork holds bytes");
    TEST_int_or_skip(utest_emptied_icon_close_keeps_symlink(&obj, vol), 0,
                     "fork close: an emptied Icon symlink stays, followed or "
                     "not");
    TEST_int(utest_emptied_icon_close_spares_new_file(&obj, vol), 0,
             "fork close: an emptied Icon fork's close spares the Icon file "
             "that took its name");
    TEST_int_or_skip(utest_ea_deletefile_returns_past_stuck_ea(&obj, vol), 0,
                     "ea = ad: a failed write of a new EA leaves no entry "
                     "but for an EA file it cannot remove, and a file's EA "
                     "removal drops an entry with no EA file and returns past "
                     "one it cannot remove");
    TEST_int_or_skip(utest_set_ea_failed_close_replies_misc(&obj, vol), 0,
                     "ea = ad: a set whose header write fails replies "
                     "AFPERR_MISC");
    TEST_int(utest_virtual_icon_write_only_open_refuses_read(&obj, vol), 0,
             "virtual icon: a write-only open refuses a read");
    TEST_int(utest_virtual_icon_params_name_its_fork(&obj, vol), 0,
             "virtual icon: fork parameters name the open fork's length only "
             "and show it open");
    TEST_int_or_skip(utest_icon_create_refused_replies_access(&obj, vol), 0,
                     "virtual icon: a refused create replies AFPERR_ACCESS, "
                     "a length set's on a read-only file system "
                     "AFPERR_VLOCK, another failed one AFPERR_MISC");
    TEST_int_or_skip(utest_emptied_rfork_close_keeps_hard_link(&obj, vol), 0,
                     "fork close: the emptied ._ file's unlink spares a hard "
                     "link's");
    TEST_int(utest_emptied_icon_close_keeps_unwritten(&obj, vol), 0,
             "fork close: a new Icon file stays unless its fork changed "
             "the resource fork");
    TEST_int_or_skip(utest_emptied_icon_close_keeps_link_icon(&obj, vol), 0,
                     "fork close: an Icon file keeps its resource fork when "
                     "its adouble reads a hard link's empty one");
    TEST_int(utest_emptied_icon_close_keeps_claimed(&obj, vol), 0,
             "fork close: an emptied Icon file stays under a byte lock and "
             "DeleteInhibit, and its removal drops a count of 0");
    TEST_int_or_skip(utest_symlink_emptied_rfork_keeps_sidecar(&obj, vol), 0,
                     "fork close: a symlink's emptied ._ file stays");
    TEST_int_or_skip(utest_icon_seed_refused_stays_virtual(&obj, vol), 0,
                     "virtual Icon: a refused seed leaves the fork virtual "
                     "and no file");
    TEST_int_or_skip(utest_icon_lock_error_logged(&obj, vol), 0,
                     "virtual Icon: a failed open-mode lock is logged as an "
                     "error");
    TEST_int_or_skip(utest_icon_cleanup_spares_swapped_file(&obj, vol), 0,
                     "virtual Icon: a failed first write keeps a file another "
                     "process renamed onto the name");
    TEST_int(utest_virtual_icon_write_inhibited_stays_virtual(&obj, vol), 0,
             "virtual Icon: a write onto a write-inhibited file is refused "
             "unless the volume ignores WriteInhibit");
    TEST_int_or_skip(utest_icon_refused_borrow_keeps_length(&obj, vol), 0,
                     "virtual Icon: a refused borrowed open keeps the "
                     "lender's length");
    TEST_int(utest_delete_sweep_sends_no_refresh(&obj, vol), 0,
             "FPDelete: the swept fork's close sends no refresh");
    TEST_int_or_skip(utest_emptied_icon_close_sees_peer_read_only(&obj, vol),
                     0, "fork close: an emptied Icon file stays under another "
                     "process's read, closed through a read-only descriptor");
    TEST_int_or_skip(utest_icon_write_refuses_readonly_lender(&obj, vol), 0,
                     "virtual Icon: a first write over the session's "
                     "read-only open of the file replies AFPERR_ACCESS");
    TEST_int_or_skip(utest_icon_write_refuses_symlink(&obj, vol), 0,
                     "virtual Icon: a first write onto a symlink under the "
                     "name replies AFPERR_ACCESS");
    TEST_int(utest_emptied_icon_close_after_sibling_cut(&obj, vol), 0,
             "fork close: the last fork deletes an Icon file whose resource "
             "fork another fork cut short");
    TEST_int_or_skip(utest_rfork_cache_fills_by_own_link(&obj, vol), 0,
                     "rfork cache: a hard link's name caches its own "
                     "resource fork");
    TEST_int(utest_rfork_without_sidecar_reads_eof(&obj, vol), 0,
             "FPRead: a resource fork opened without its AppleDouble file "
             "reads EOF");
    TEST_int(utest_first_change_hint_spares_new_file(&obj, vol), 0,
             "fork hints: a first change hints no file that took the name");
    TEST_int_or_skip(utest_rfork_close_refreshes_by_own_link(&obj, vol), 0,
                     "rfork cache: a hard link's close caches no length of "
                     "another name's resource fork");
    TEST_int(utest_rename_moves_open_forks(&obj, vol), 0,
             "FPRename: the file's open forks follow it to its new name");
    TEST_int(utest_rename_keeps_link_forks_name(&obj, vol), 0,
             "FPRename: a hard link's other name keeps its forks");
    TEST_int(utest_rename_takes_stale_fork_name(&obj, vol), 0,
             "FPRename: a fork whose name another session changed follows");
    TEST_int(utest_write_counts_bytes_appended(&obj, vol), 0,
             "vol size limit: a write or a length set counts the bytes it "
             "added");
    TEST_int(utest_findnameat_follows_as_volume(&obj, vol), 0,
             "fork lookup by name: follows symlinks as the volume does");
    TEST_int(utest_refused_delete_keeps_open_lock(&obj, vol), 0,
             "FPDelete: a refused delete keeps the open's band lock");
    TEST_int_or_skip(utest_refused_delete_keeps_rfork_length(&obj, vol), 0,
                     "FPDelete: a refused delete keeps the open resource "
                     "fork's length");
    TEST_int_or_skip(utest_rename_symlink_keeps_cnids(&obj, vol), 0,
                     "FPRename: a symlink renames as a name of its own");
    TEST_int_or_skip(utest_emptied_icon_close_spares_swapped_file(&obj, vol),
                     0, "fork close: the emptied Icon file's removal spares a "
                     "file renamed onto the name");
    TEST_int_or_skip(utest_rename_keeps_symlink_fork(&obj, vol), 0,
                     "FPRename: a symlink's open fork keeps reading the link");
    TEST_int(utest_rename_keeps_open_fork_length(&obj, vol), 0,
             "rename: a refused rename leaves the open fork's length");
    TEST_int(utest_rename_onto_virtual_icon_refused(&obj, vol), 0,
             "rename: the virtual Icon file's name is taken");
    TEST_int(utest_virtual_icon_open_checks_root_access(&obj, vol), 0,
             "virtual icon: a write open needs a writable volume root, a "
             "read open no readable one");
    TEST_int_or_skip(utest_rfork_close_survives_bad_metadata(&obj, vol), 0,
                     "fork close: a malformed metadata EA does not crash");
    TEST_int_or_skip(utest_rfork_close_keeps_metadata_past_bad_ea(&obj, vol),
                     0, "fork close: a malformed metadata EA leaves the "
                     "fork's metadata in core");
    TEST_int_or_skip(utest_readonly_open_meets_deny_mode(&obj, vol), 0,
                     "FPOpenFork: a read-only descriptor sees a deny mode");
    TEST_int(utest_refused_delete_keeps_appledouble(&obj, vol), 0,
             "delete: a refused unlink keeps the AppleDouble file");
    TEST_int(utest_delete_uncounted_drops_count(&obj, vol), 0,
             "delete: a file the cached item count never held drops the count");
    TEST_int(utest_hard_create_refused_under_peer_open(&obj, vol), 0,
             "FPCreateFile: a hard create of a file another session holds "
             "open or another process locks is refused");
    TEST_int_or_skip(utest_hard_create_refuses_racing_open(&obj, vol), 0,
                     "FPCreateFile: a hard create that another session's "
                     "open overtakes is refused");
    TEST_int(utest_hard_create_keeps_data_without_metadata(&obj, vol), 0,
             "FPCreateFile: a version 2 hard create whose metadata will not "
             "open keeps the file");
    TEST_int(utest_hard_create_v2_header_starts_over(&obj, vol), 0,
             "FPCreateFile: a version 2 hard create starts the header over "
             "without reading it");
    TEST_int_or_skip(utest_hard_create_empties_late_file(&obj, vol), 0,
                     "FPCreateFile: a hard create empties a file that took "
                     "the name after its lookup");
    TEST_int_or_skip(utest_hard_create_refuses_held_late_file(&obj, vol), 0,
                     "FPCreateFile: a hard create refuses a held file that "
                     "took the name after its lookup");
    TEST_int(utest_create_drops_stale_metadata(&obj, vol), 0,
             "FPCreateFile: a file made under a name whose metadata file "
             "stayed gets fresh metadata");
    TEST_int(utest_hard_create_starts_file_over(&obj, vol), 0,
             "FPCreateFile: a hard create empties both forks and the "
             "FinderInfo, on the ea layout as on version 2");
    TEST_int_or_skip(utest_create_drops_stale_sidecar(&obj, vol), 0,
                     "FPCreateFile: a file made under a name whose ._ file "
                     "stayed takes none");
    TEST_int_or_skip(utest_create_refused_by_sidecar_folder(&obj, vol), 0,
                     "FPCreateFile: a new file whose ._ name holds a folder "
                     "is refused and goes");
    TEST_int_or_skip(utest_create_long_name(&obj, vol), 0,
                     "FPCreateFile: a name too long for its ._ name is "
                     "made and emptied");
    TEST_int_or_skip(utest_hard_create_refused_under_sidecar_lock(&obj, vol),
                     0, "FPCreateFile: a hard create under a lock on the "
                     "file's ._ file is refused");
    TEST_int_or_skip(utest_hard_create_refused_unread_sidecar(&obj, vol), 0,
                     "FPCreateFile: a hard create whose read of the ._ "
                     "file's locks fails is refused");
    TEST_int_or_skip(utest_ea_trunc_open_reads_header(&obj, vol), 0,
                     "ad_open: an ea layout metadata open that truncates "
                     "without creating reads the header");
    TEST_int_or_skip(utest_soft_create_over_symlink_exists(&obj, vol), 0,
                     "FPCreateFile, FPCopyFile: a soft create or a copy over "
                     "a symlink answers AFPERR_EXIST");
    TEST_int(utest_hard_create_refreshes_entry(&obj, vol), 0,
             "FPCreateFile: a hard create leaves the file's dircache entry "
             "its new size");
    TEST_int_or_skip(utest_symlink_refusal_keeps_locks(&obj, vol), 0,
                     "FPSetFileParms: a refused symlink conversion keeps the "
                     "fork's locks");
    TEST_int_or_skip(utest_setfileparms_held_symlink_kept(&obj, vol), 0,
                     "FPSetFileParms: a held symlink's fork keeps its "
                     "descriptor, and a version 2 link takes the FinderInfo");
    TEST_int_or_skip(utest_held_conversion_keeps_metadata(&obj, vol), 0,
                     "FPSetFileParms: a held file's symlink conversion leaves "
                     "the replaced file's metadata");
    TEST_int_or_skip(utest_symlink_conversion_keeps_cnid(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion keeps the file's "
                     "CNID");
    TEST_int_or_skip(utest_symlink_conversion_update_fails(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion whose row cannot "
                     "take the link answers MISC");
    TEST_int_or_skip(utest_symlink_conversion_late_failure(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion that fails late "
                     "leaves no dircache entry for the file");
    TEST_int_or_skip(utest_symlink_conversion_needs_cnid(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion whose CNID the "
                     "backend cannot read answers MISC");
    TEST_int_or_skip(utest_symlink_conversion_replaced_file(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion of a file replaced "
                     "outside afpd leaves the link without its CNID");
    TEST_int_or_skip(utest_symlink_conversion_link_identity(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion gives the row the "
                     "link it made");
    TEST_int_or_skip(utest_symlink_conversion_row_moved(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion leaves the file "
                     "and a row another session moved meanwhile");
    TEST_int_or_skip(utest_symlink_conversion_row_dropped(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion whose row another "
                     "session dropped leaves the link without the CNID");
    TEST_int_or_skip(utest_symlink_conversion_answer_lost(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion whose update's "
                     "answer is lost after the update keeps the CNID");
    TEST_int_or_skip(utest_symlink_conversion_hold_refused(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion whose row the "
                     "backend cannot hold answers MISC and keeps the file");
    TEST_int_or_skip(utest_symlink_conversion_replaced_meanwhile(&obj, vol),
                     0, "FPSetFileParms: a symlink conversion of a file "
                     "replaced while it waits for its row answers NOOBJ");
    TEST_int_or_skip(utest_symlink_conversion_held_file_meanwhile(&obj, vol),
                     0, "FPSetFileParms: a symlink conversion of a file that "
                     "a held file replaces while it waits for its row keeps "
                     "that file's locks");
    TEST_int_or_skip(utest_symlink_conversion_replaced_in_checks(&obj, vol),
                     0, "FPSetFileParms: a symlink conversion of a file "
                     "replaced while its refusal checks run answers NOOBJ");
    TEST_int_or_skip(utest_symlink_conversion_stat_fails_in_checks(&obj, vol),
                     0, "FPSetFileParms: a symlink conversion whose name's "
                     "stat fails with EIO in the rename's checks answers "
                     "MISC");
    TEST_int_or_skip(utest_symlink_conversion_denied_meanwhile(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion of a file whose "
                     "writes another process denies while it waits for its "
                     "row answers BUSY");
    TEST_int_or_skip(utest_symlink_conversion_changed_meanwhile(&obj, vol),
                     0, "FPSetFileParms: a symlink conversion of a file "
                     "changed while it waits for its row answers MISC");
    TEST_int_or_skip(utest_symlink_conversion_rolled_back(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion whose update rolls "
                     "back after the rename keeps the CNID");
    TEST_int(utest_symlink_conversion_stage_unlisted(&obj, vol), 0,
             "FPEnumerateExt2: a listing leaves out a symlink conversion's "
             "staged link");
    TEST_int_or_skip(utest_symlink_conversion_row_case(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion keeps the CNID "
                     "of a row that records the name in another case");
    TEST_int_or_skip(utest_symlink_conversion_window_lookup(&obj, vol), 0,
                     "FPSetFileParms: another session's lookup by the CNID "
                     "at the rename leaves the row to the link");
    TEST_int_or_skip(utest_symlink_conversion_window_listing(&obj, vol), 0,
                     "FPSetFileParms: another session's listing at the "
                     "rename leaves the CNID to the link");
    TEST_int_or_skip(utest_symlink_conversion_validated_entry(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion keeps the CNID "
                     "while the dircache validates every lookup");
    TEST_int_or_skip(utest_symlink_conversion_link_unstatable(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion whose link has no "
                     "stat answers MISC");
    TEST_int_or_skip(utest_symlink_conversion_refused_under_deny(&obj, vol), 0,
                     "FPSetFileParms: a symlink conversion of a file whose "
                     "writes are denied or whose data is locked is refused");
    TEST_int_or_skip(utest_setfileparms_cnid_failure_closes(&obj, vol), 0,
                     "FPSetFileParms: a CNID failure closes the metadata it "
                     "opened");
    TEST_int_or_skip(utest_setfileparms_readonly_fork_refused(&obj, vol), 0,
                     "FPSetFileParms: metadata held on a read-only descriptor "
                     "is refused, not dropped");
    TEST_int_or_skip(utest_copyfile_readonly_source(&obj, vol), 0,
                     "FPCopyFile: a source the user may only read is copied");
#if defined(__linux__) && defined(HAVE_POSIX_ACLS)
    TEST_int_or_skip(utest_copyfile_keeps_posix_acl(&obj, vol), 0,
                     "FPCopyFile: metadata and the native POSIX access ACL "
                     "are copied and the source lock is retained");
#endif
    TEST_int_or_skip(utest_openfork_rsrc_beside_readonly(&obj, vol), 0,
                     "FPOpenFork: a read-only resource fork serves reads and "
                     "refuses a write");
    TEST_int_or_skip(utest_icon_write_inhibited_readonly_lender(&obj, vol), 0,
                     "FPWrite: a write-inhibited Icon beside a read-only "
                     "lender stays virtual");
    TEST_int_or_skip(utest_setfileparms_native_finderinfo_kept(&obj, vol), 0,
                     "FPSetFileParms: on macOS a FinderInfo change to a "
                     "Finder-made file stays");
    TEST_int_or_skip(utest_osx_conversion_keeps_locks(&obj, vol), 0,
                     "FPOpenFork: converting a macOS ._ file keeps the data "
                     "fork's locks");
    TEST_int_or_skip(utest_osx_conversion_by_path(&obj, vol), 0,
                     "ad_open: converting a macOS ._ file by a full path makes "
                     "the data file's metadata");
    TEST_int_or_skip(utest_osx_conversion_readonly_kept(&obj, vol), 0,
                     "FPOpenFork: a macOS ._ file a read-only fork cannot "
                     "convert stays as macOS wrote it");
    TEST_int_or_skip(utest_osx_conversion_readonly_with_metadata(&obj, vol),
                     0, "FPOpenFork: a macOS ._ file of a file with metadata "
                     "converts through a read-only fork");
    TEST_int_or_skip(utest_osx_conversion_of_symlink(&obj, vol), 0,
                     "FPOpenFork: a symlink's macOS ._ file converts at the "
                     "first open");
    TEST_int_or_skip(utest_osx_conversion_failed_write_retried(&obj, vol), 0,
                     "FPOpenFork: a macOS ._ file whose FinderInfo write "
                     "failed converts at the next open");
    TEST_int_or_skip(utest_osx_conversion_repairs_metadata(&obj, vol), 0,
                     "FPOpenFork: a macOS ._ file of a file whose metadata "
                     "will not parse makes it afresh");
    TEST_int_or_skip(utest_osx_conversion_readonly_volume(&obj, vol), 0,
                     "FPOpenFork: a read-only volume keeps a macOS ._ file as "
                     "macOS wrote it");
    TEST_int_or_skip(utest_osx_conversion_header_has_cnid(&obj, vol), 0,
                     "FPOpenFork: the metadata a macOS ._ file's conversion "
                     "makes carries the file's CNID");
    TEST_int_or_skip(utest_readonly_volume_open_adds_no_cnid(&obj, vol), 0,
                     "FPOpenFork: an open on a read-only volume leaves a "
                     "header without its CNID");
    TEST_int(utest_exchange_held_file_keeps_locks(&obj, vol), 0,
             "FPExchangeFiles: a held file keeps its locks and each name "
             "its own metadata and CNID");
    TEST_int_or_skip(utest_exchange_keeps_posix_acls(&obj, vol), 0,
                     "FPExchangeFiles: each name keeps its native POSIX ACL "
                     "and restrictive mask");
    TEST_int_or_skip(utest_exchange_names_keep_group(&obj, vol), 0,
                     "FPExchangeFiles: a name keeps its group and mode where "
                     "the user is in the group, else the data keeps its own");
    TEST_int_or_skip(utest_exchange_refused_step_keeps_data(&obj, vol), 0,
                     "FPExchangeFiles: a refused group change answers AFP_OK, "
                     "and the data keeps its own group and mode");
    TEST_int(utest_exchange_link_mode_kept(&obj, vol), 0,
             "FPExchangeFiles: data saved onto a symlink keeps its own mode");
    TEST_int_or_skip(utest_sessions_group_kept_from_files(&obj, vol), 0,
                     "FPSetFileParms: no owner change gives a file or folder "
                     "the sessions' group, and no file of it is the user's");
    TEST_int_or_skip(utest_sidecar_links_kept(&obj, vol), 0,
                     "FPSetFileParms: a file's mode and group changes leave "
                     "alone a link at its ._ name");
    TEST_int_or_skip(utest_exchange_swapped_name_kept(&obj, vol), 0,
                     "FPExchangeFiles: a document name that turns into a "
                     "symlink leaves the link's file alone and the data "
                     "takes the group");
    TEST_int_or_skip(utest_exchange_refused_swap_keeps_access(&obj, vol), 0,
                     "FPExchangeFiles: a refused header swap leaves each name "
                     "its data, group and mode");
    TEST_int(utest_exchange_bare_held_destination(&obj, vol), 0,
             "FPExchangeFiles: a held destination without metadata gets a "
             "header and keeps its locks");
    TEST_int_or_skip(utest_exchange_held_symlink_kept(&obj, vol), 0,
                     "FPExchangeFiles: a held symlink's fork keeps its "
                     "descriptor through a refused exchange");
    TEST_int_or_skip(utest_exchange_refused_header_has_cnid(&obj, vol), 0,
                     "FPExchangeFiles: a refused exchange leaves the header "
                     "it made the file's CNID");
    TEST_int_or_skip(utest_exchange_osx_sidecar_finderinfo(&obj, vol), 0,
                     "FPExchangeFiles: a file with a macOS ._ file keeps the "
                     "sidecar's FinderInfo");
    TEST_int_or_skip(utest_exchange_hard_link_keeps_rlen(&obj, vol), 0,
                     "FPExchangeFiles: a held hard link's resource fork keeps "
                     "its length");
    TEST_int_or_skip(utest_exchange_refused_sidecar_header(&obj, vol), 0,
                     "FPExchangeFiles: a refused exchange leaves a macOS ._ "
                     "file's conversion its CNID, or its FinderInfo");
    TEST_int_or_skip(utest_exchange_bare_hard_link_keeps_rlen(&obj, vol), 0,
                     "FPExchangeFiles: a held hard link's fork without "
                     "metadata keeps its length");
    TEST_int_or_skip(utest_exchange_failure_restores_cnids(&obj, vol), 0,
                     "FPExchangeFiles: a failure after the CNID rewrite "
                     "restores the CNIDs");
    TEST_int_or_skip(utest_exchange_failed_rename_leaves_no_temp(&obj, vol), 0,
                     "FPExchangeFiles: a failed first rename leaves no "
                     ".AppleTemp file");
    TEST_int(utest_exchange_needs_read_access(&obj, vol), 0,
             "FPExchangeFiles: a file its user may not read is refused");
#if defined(__linux__) && defined(HAVE_POSIX_ACLS)
    TEST_int_or_skip(utest_exchange_keeps_posix_acls_chmod_options(&obj, vol), 0,
                     "FPExchangeFiles: each name keeps its native POSIX "
                     "access ACL under both ACL chmod settings");
#endif
    TEST_int(utest_exchange_v2_names_kept(&obj, vol), 0,
             "FPExchangeFiles: on version 2 each name's header keeps its own "
             "name");
    TEST_int_or_skip(utest_exchange_owner_group_move(&obj, vol), 0,
                     "FPExchangeFiles: each file's owner moves with its data, "
                     "and a colleague's name gives the user's data its group "
                     "and mode");
    TEST_int_or_skip(utest_exchange_foreign_files_move(&obj, vol), 0,
                     "FPExchangeFiles: files neither the user's nor in the "
                     "user's groups swap where the kernel allows it");
    TEST_int_or_skip(utest_sidecar_names_refused(&obj, vol), 0,
                     "FPCreateFile, FPCreateDir, FPRename, FPCopyFile: a ._ "
                     "name no file holds is refused");
    TEST_int_or_skip(utest_listing_keeps_sidecar_locks(&obj, vol), 0,
                     "FPEnumerate: a listing keeps the session's locks on the "
                     "._ files it holds open");
    TEST_int_or_skip(utest_listing_passes_fifo(&obj, vol), 0,
                     "FPEnumerate: a FIFO with a ._ name does not hold up a "
                     "listing");
    TEST_int(utest_v2_bare_rsrc_open_takes_band(&obj, vol), 0,
             "FPOpenFork: a version 2 resource fork without its metadata "
             "file takes its band locks");
    TEST_int(utest_virtual_icon_write_takes_deny_lock(&obj, vol), 0,
             "FPWrite: the virtual Icon's first write takes its fork's deny "
             "modes");
    TEST_int_or_skip(utest_exchange_failed_undo_keeps_files(&obj, vol), 0,
                     "FPExchangeFiles: an undo that fails ends the unwind "
                     "with both files kept");
    TEST_int_or_skip(utest_setfileparms_symlink_dated_itself(&obj, vol), 0,
                     "FPSetFileParms: a symlink's date goes to the link, not "
                     "its target");
    TEST_int_or_skip(utest_volpoll_stamp_nanoseconds(vol), 0,
                     "stat helpers: the root's times keep their nanoseconds");
    TEST_int_or_skip(utest_volpoll_birthtime_member(), 0,
                     "config.h: the stat's creation time member is known");
    TEST_int_or_skip(utest_volpoll_spotlight_no_birthtime(), 0,
                     "spotlight: a creation date comes only with a birth time");
    TEST_int(utest_volpoll_probe_keeps_mtime(&obj, vol), 0,
             "FPGetVolParms: the read-only probe leaves the root's mtime");
    TEST_int_or_skip(utest_volpoll_probe_reports_ro(&obj, vol), 0,
                     "FPGetVolParms: EROFS is read only, EACCES is not");
    TEST_int_or_skip(utest_volpoll_probe_mount_ro(&obj, vol), 0,
                     "FPGetVolParms: the mount flag reports read only");
    TEST_int_or_skip(utest_volpoll_mark_once_a_second(&obj, vol), 0,
                     "setvoltime: the root's mtime is written once a second");
    TEST_int(utest_volpoll_root_date_kept(&obj, vol), 0,
             "FPSetDirParms: a client's date leaves the root's mark");
    TEST_int(utest_volpoll_attention_versions(&obj, vol), 0,
             "setvoltime: the free-space attention goes to AFP 2.2 to 3.1");
    TEST_int(utest_volpoll_foreign_mark_announced(&obj, vol), 0,
             "setvoltime: another session's mark reaches the next poll");
    TEST_int(utest_volpoll_announced_mark_known(&obj, vol), 0,
             "setvoltime: an announced mark is not announced again");
    TEST_int(utest_volpoll_refused_attention_kept(&obj, vol), 0,
             "pollvoltime: a refused attention goes out at the next poll");
    TEST_int_or_skip(utest_volpoll_own_mark_quiet(&obj, vol), 0,
                     "setvoltime: a session's own mark leaves its poll quiet");
    TEST_int(utest_volpoll_foreign_mark_this_second(&obj, vol), 0,
             "setvoltime: a mark earlier in the second reaches the poll");
    TEST_int_or_skip(utest_volpoll_foreign_mark_seen_second(&obj, vol), 0,
                     "pollvoltime: a stamp in the second it took is announced");
    TEST_int_or_skip(utest_volpoll_root_entry_own(&obj, vol), 0,
                     "setvoltime: root creates leave the creator's poll quiet");
    TEST_int(utest_volpoll_hard_create_compares(&obj, vol), 0,
             "setvoltime: a hard create over a root file compares the stamp");
    TEST_int(utest_volpoll_link_create_compares(&obj, vol), 0,
             "setvoltime: a create through a root link compares the stamp");
    TEST_int(utest_volpoll_link_root_create_own(&obj, vol), 0,
             "setvoltime: a root link's create into the root is the creator's");
    TEST_int(utest_volpoll_sublink_root_create_own(&obj, vol), 0,
             "setvoltime: a subfolder link's root create is the creator's");
    TEST_int_or_skip(utest_volpoll_mark_trailing_written(&obj, vol), 0,
                     "setvoltime: a trailing stamp's second gets its write");
    TEST_int_or_skip(utest_volpoll_foreign_mark_same_second(&obj, vol), 0,
                     "setvoltime: a same-second mark reaches the next poll");
    TEST_int_or_skip(utest_volpoll_quota_cached(&obj, vol), 0,
                     "getvolspace: a quota answer is reused for ten seconds");
    TEST_int_or_skip(utest_volpoll_fast_path_no_passwd(&obj), 0,
                     "load_afp_conf_vols: the fast path skips getpwuid_r");
    TEST_int_or_skip(utest_volpoll_srvrparms_mode_first(&obj, vol), 0,
                     "FPGetSrvrParms: granting mode bits skip the ACL read");
    TEST_int(utest_volpoll_name_unencodable(&obj, vol), 0,
             "FPGetVolParms: an unencodable volume name fails cleanly");
    TEST_int(utest_volpoll_srvrparms_cap(&obj), 0,
             "FPGetSrvrParms: the volume list stops at the reply cap");
    TEST_int(utest_volpoll_ea_name_not_utf8(&obj, vol), 0,
             "EA requests: a name that is not UTF-8 fails with kFPParamErr");
    TEST_int(utest_volpoll_volname_not_utf8(&obj), 0,
             "FPOpenVol: a volume name that is not UTF-8 fails");
    TEST_int(utest_volpoll_volname_from_start(&obj), 0,
             "FPOpenVol: the name converts into the start of its buffer");
    TEST_int(utest_volpoll_unwritten_unmarked(&obj, vol), 0,
             "FPOpenFork: an unwritten open and close mark nothing");
    TEST_int(utest_volpoll_mark_setforkparams(&obj, vol), 0,
             "FPSetForkParms: a length change marks the volume");
    TEST_int(utest_volpoll_mark_exchangefiles(&obj, vol), 0,
             "FPExchangeFiles: an exchange marks the volume");
    TEST_int_or_skip(volsys ? utest_volpoll_mark_setextattr(&obj, volsys)
                     : TEST_SKIP, 0,
                     "FPSetExtAttr: setting an EA marks the volume");
    TEST_int_or_skip(volsys ? utest_volpoll_mark_remextattr(&obj, volsys)
                     : TEST_SKIP, 0,
                     "FPRemoveExtAttr: removing an EA marks the volume");
    TEST_int(utest_volpoll_mark_setvolparms(&obj, vol), 0,
             "FPSetVolParms: setting the backup date marks the volume");
    TEST_int_or_skip(utest_volpoll_setvolparms_unwritten(&obj, vol), 0,
                     "FPSetVolParms: a backup date not written fails");
    TEST_int_or_skip(utest_volpoll_mark_setacl(&obj, vol), 0,
                     "FPSetACL: removing an ACL marks the volume");
    TEST_int_or_skip(utest_volpoll_setacl_group_uuid(&obj, vol), 0,
                     "FPSetACL: the ACL follows a lone group or owner UUID");
    TEST_int(utest_volpoll_readonly_refused(&obj, vol), 0,
             "read only: EA and ACL changes fail with kFPVolLocked");
    TEST_int_or_skip(utest_write_fork_marks_volume(&obj, vol), 0,
                     "FPWrite: a payload that lands marks the volume");
    TEST_int_or_skip(utest_closefork_rsrc_marks_volume(&obj, vol), 0,
                     "FPCloseFork: a written rfork's close marks the volume");
    TEST_int_or_skip(utest_flush_rsrc_marks_volume(&obj, vol), 0,
                     "FPFlush: a written rfork's flush marks the volume");
    TEST_int_or_skip(utest_flush_rsrc_failed_kept(&obj, vol), 0,
                     "FPFlush: an rfork whose header write failed stays dirty");
    TEST_int_or_skip(utest_closevol_rsrc_marks_volume(&obj, vol), 0,
                     "closevol: a written rfork's sweep writes quietly");
    TEST_int_or_skip(utest_logout_rsrc_quiet(&obj, vol), 0,
                     "FPLogout: a written rfork's sweep sends no attention");
    TEST_int_or_skip(utest_dsi_due_mark_written(vol), 0,
                     "DSI: a write within a marked second reaches the root");
    /* closes vol, fails an open of it, then hands it back open */
    TEST_int(utest_volpoll_openvol_failed_keeps_curdir(&obj, vol), 0,
             "FPOpenVol: a failed open leaves the current directory");
    TEST_int_or_skip(utest_volpoll_quota_unfetched(&obj, vol), 0,
                     "getvolspace: a volume with no quota answer fetches one");
    TEST_int(utest_volpoll_write_attention_quiet(&obj, vol), 0,
             "setvoltime: a fork's change sends no free-space attention");
    TEST_int_or_skip(utest_volpoll_setvolparms_flush_error(&obj, vol), 0,
                     "FPSetVolParms: a failed flush answers its own error");
    TEST_int(utest_volpoll_exchange_failure_cached(&obj, vol), 0,
             "FPExchangeFiles: an early failure keeps the folder cached");
    TEST_int(utest_volpoll_name_global_charset(&obj, vol), 0,
             "FPGetVolParms: the Mac name converts in the global charset");
    TEST_int_or_skip(volsys ? utest_volpoll_ea_name_field(&obj, volsys)
                     : TEST_SKIP, 0,
                     "EA requests: a long, short or NUL-holding name fails");
    TEST_int_or_skip(volsys ? utest_volpoll_ea_value_bound(&obj, volsys)
                     : TEST_SKIP, 0,
                     "FPSetExtAttr: a value the request lacks fails");
    TEST_int_or_skip(utest_volpoll_ea_none_refused(&obj, vol), 0,
                     "EA requests: a volume without EA support refuses them");
    TEST_int_or_skip(volsys ? utest_volpoll_ea_ad_long_listed(&obj, volsys)
                     : TEST_SKIP, 0,
                     "FPListExtAttrs: a 255-byte name lists from EA files");
    TEST_int_or_skip(volsys ? utest_volpoll_ea_name_listed(&obj, volsys)
                     : TEST_SKIP, 0,
                     "EA requests: a name lists as it was set");
    TEST_int(utest_volpoll_volname_nul(&obj), 0,
             "FPOpenVol: a name that holds a NUL byte fails");
    TEST_int(utest_volpoll_setdirparms_partial_marks(&obj, vol), 0,
             "FPSetDirParms: a partial change marks for the root's date");
    TEST_int_or_skip(utest_volpoll_attention_quota_fresh(&obj, vol), 0,
                     "setvoltime: an attention drops a limited quota answer");
    TEST_int_or_skip(utest_volpoll_attention_sibling_quota(&obj, vol), 0,
                     "setvoltime: an attention drops a sibling's quota answer");
    TEST_int(utest_enumerate_rereads_counted(&obj, vid), 0,
             "enumerate: listing reads and continuation rereads are counted");
    TEST_int_or_skip(utest_enumerate_conversion_attempts(&obj, vol), 0,
                     "enumerate: conversion is attempted only where needed");
    TEST_int_or_skip(utest_enumerate_conversion_keeps_v2_data(vol), 0,
                     "conversion: a failed write keeps the version 2 file "
                     "and its encoded name, and its header replaces a "
                     "metadata EA of defaults or one the conversion made");
    TEST_int_or_skip(utest_enumerate_conversion_fills_defaults(vol), 0,
                     "conversion: a labelled EA of defaults takes the version "
                     "2 comment, type and creator, and keeps its label");
    TEST_int_or_skip(utest_enumerate_conversion_retried_whole(vol), 0,
                     "conversion: one cut short after it made the metadata EA "
                     "is done again in full");
    TEST_int_or_skip(utest_enumerate_conversion_keeps_held_locks(&obj, vol), 0,
                     "conversion: a listing converts no file the session "
                     "holds open, known to the dircache or not, whose locks "
                     "stay");
    TEST_int_or_skip(utest_enumerate_conversion_owner_only(&obj, vol), 0,
                     "conversion: a user converts no file the user does not "
                     "own");
    TEST_int_or_skip(utest_enumerate_dehex_replaces_nothing(&obj, vol), 0,
                     "conversion: a user's dehex rename replaces no file and "
                     "renames only the user's own names");
    TEST_int_or_skip(utest_enumerate_sticky_fork_deletes(&obj, vol), 0,
                     "FPDelete: a fork file or link at a file's ._ name does "
                     "not keep its owner from deleting it");
    TEST_int_or_skip(utest_enumerate_conversion_needs_own_fork(&obj, vol), 0,
                     "conversion: a user converts only a file they may write, "
                     "whose fork and version 2 files are the owner's, of one "
                     "link and no symlink, and a fork keeps "
                     "no group bits for a group the file could not give it");
    TEST_int_or_skip(utest_enumerate_root_conversion_owner_rule(vol), 0,
                     "conversion: root's, as dbd -c runs it, takes no fork file "
                     "or version 2 file not the file owner's");
    TEST_int_or_skip(utest_enumerate_v2_fifo_metadata_lists(&obj, vol), 0,
                     "version 2: a FIFO at a file's metadata name hangs no "
                     "listing");
    TEST_int_or_skip(utest_enumerate_dehex_keeps_cnid(&obj, vol), 0,
                     "enumerate: a dehexed name keeps its CNID");
    TEST_int_or_skip(utest_enumerate_folder_rename_retried(&obj, vol), 0,
                     "enumerate: a folder's failed rename is tried again");
    TEST_int_or_skip(utest_enumerate_unrenamed_keeps_cnid(&obj, vol), 0,
                     "enumerate: a name dehexing cannot take keeps its CNID");
    TEST_int(utest_enumerate_failed_batch_keeps_index(&obj, vid), 0,
             "enumerate: a failed batch leaves the next at its index");
    TEST_int(utest_enumerate_failed_read_rereads(&obj, vol), 0,
             "enumerate: a listing whose read failed is read again");
    TEST_int_or_skip(utest_enumerate_read_error_fails(&obj, vol), 0,
                     "enumerate: a read that fails part-way fails");
    TEST_int(utest_enumerate_interleaved_reads_once(&obj, vol), 0,
             "enumerate: interleaved listings read directories once");
    TEST_int(utest_enumerate_root_kept_nowhere(&obj, vol), 0,
             "enumerate: a listing of the volume root takes no slot");
    TEST_int_or_skip(utest_enumerate_root_failed_stat_once(&obj, vol), 0,
                     "enumerate: the root's listing lists a name once past a "
                     "failed stat, and drops its count");
    TEST_int_or_skip(utest_enumerate_reread_failed_stat_once(&obj, vol), 0,
                     "enumerate: a listing read at every batch lists a name "
                     "once past a failed stat");
    TEST_int(utest_enumerate_changed_folder_rereads(&obj, vid), 0,
             "enumerate: a batch after a folder change reads it again");
    TEST_int(utest_enumerate_ctime_window(), 0,
             "enumerate: a change's window is seconds or ticks, not a stored "
             "date");
    TEST_int_or_skip(utest_enumerate_recent_read_rechecked(&obj, vid), 0,
                     "enumerate: a read in the folder's change tick is read "
                     "again");
    TEST_int_or_skip(utest_enumerate_ticked_read_serves(&obj, vid), 0,
                     "enumerate: a read ticks after the change serves the "
                     "next batch");
    TEST_int_or_skip(utest_enumerate_window_at_read(&obj, vol), 0,
                     "enumerate: a change's window is judged at the read");
    TEST_int(utest_enumerate_one_kind_keeps_index(&obj, vid), 0,
             "enumerate: a one-kind listing read again keeps its index");
    TEST_int(utest_enumerate_kind_change_rewinds(&obj, vid), 0,
             "enumerate: a batch of the other kind rewinds");
    TEST_int_or_skip(utest_enumerate_other_kind_entry_stats(&obj, vid), 0,
                     "enumerate: a file under a cached folder's name is "
                     "listed as the file");
    TEST_int(utest_enumerate_deleted_name_rereads(&obj, vid), 0,
             "enumerate: a deleted name leaves the numbering at a reread");
    TEST_int(utest_enumerate_failed_stat_leaves_index(&obj, vol), 0,
             "enumerate: a name whose stat failed leaves the numbering");
    TEST_int(utest_enumerate_new_pass_restats(&obj, vol), 0,
             "enumerate: a new pass after a failed stat reads again");
    TEST_int(utest_enumerate_listing_serves_passes(&obj, vid), 0,
             "enumerate: a settled listing serves every pass");
    TEST_int_or_skip(utest_enumerate_dehex_vetoed_leaves(&obj, vol), 0,
                     "enumerate: a name decoded to a vetoed one leaves");
    TEST_int_or_skip(utest_enumerate_dehex_gone_leaves(&obj, vol), 0,
                     "enumerate: a decoded name that fails its stat leaves");
    TEST_int_or_skip(utest_enumerate_icon_ends_files(&obj, vol), 0,
                     "enumerate: the virtual Icon ends a files-only listing");
    TEST_int_or_skip(utest_enumerate_real_icon_replaces(&obj, vol), 0,
                     "enumerate: a real Icon replaces the virtual one");
    TEST_int(utest_enumerate_cnid_one_query(&obj, vol), 0,
             "enumerate: one folder query answers a listing's CNID lookups");
    TEST_int(utest_enumerate_cnid_other_inode(&obj, vol), 0,
             "enumerate: a row holding another inode asks the backend");
    TEST_int(utest_enumerate_cnid_changed_file(&obj, vol), 0,
             "enumerate: a file changed since the load asks the backend");
    TEST_int_or_skip(utest_enumerate_cnid_other_metadata(&obj, vol), 0,
                     "enumerate: a differing metadata CNID asks the backend");
    TEST_int(utest_enumerate_cnid_write_unloads(&obj, vol), 0,
             "enumerate: a CNID write turns the folder tables off");
    TEST_int(utest_enumerate_cnid_outside_listing(&obj, vol), 0,
             "enumerate: a lookup outside the listing asks the backend");
    TEST_int(utest_enumerate_cnid_reread_unarmed(&obj, vol), 0,
             "enumerate: a listing read again past its slot loads no table");
    TEST_int(utest_dircache_step_up_keeps_entry(&obj, vol, vid), 0,
             "cname: a path that steps up leaves no stat for the parent");
    TEST_int(utest_dircache_replaced_file_by_name(&obj, vol, vid), 0,
             "dircache: a replaced file named by name answers anew");
    TEST_int(utest_dircache_rekeyed_folder_children(&obj, vol, vid), 0,
             "dircache: a re-keyed folder's old children leave");
    TEST_int(utest_dircache_replaced_curdir_rekeyed(&obj, vol, vid), 0,
             "dircache: validation re-keys a replaced working folder in place");
    TEST_int(utest_dircache_marked_working_folder_moved(&obj, vol, vid), 0,
             "dircache: a marked working folder another session moved "
             "answers where it went");
    TEST_int_or_skip(utest_dircache_lookup_stats_only_marked(&obj, vol, vid),
                     0, "dircache: a folder-ID hit stats its path only when "
                     "marked, and once");
    TEST_int(utest_dircache_replaced_folder_by_name(&obj, vol, vid), 0,
             "dircache: a replaced folder named by name answers anew");
    TEST_int(utest_dircache_folder_became_file(&obj, vol, vid), 0,
             "dircache: a folder a file replaced leaves at a strict lookup");
    TEST_int(utest_dircache_working_folder_became_file(&obj, vol, vid), 0,
             "dircache: a working folder a file replaced leaves with its row");
    TEST_int(utest_dircache_rowed_file_takes_folder_name(&obj, vol, vid), 0,
             "dircache: a folder whose name a file with a row took leaves "
             "with its row, the file keeping its own");
    TEST_int(utest_dircache_renamed_folder_keeps_row(&obj, vol, vid), 0,
             "dircache: a renamed folder keeps its row when a file takes "
             "its name");
    TEST_int(utest_dircache_unanswered_kind_keeps_row(&obj, vol, vid), 0,
             "dircache: a folder a file replaced keeps its row when the "
             "lookup fails");
    TEST_int(utest_dircache_kind_change_drops_ea(&obj, vol, vid), 0,
             "dircache: a folder entry a file's stat at its inode lets go "
             "drops its EA cache and leaves its row");
    TEST_int(utest_dircache_removed_entry_takes_nothing(&obj, vol, vid), 0,
             "dircache: a removed entry takes no stat and sends no hint");
    TEST_int(utest_dircache_curdir_never_file(&obj, vol, vid), 0,
             "dircache: the working folder never becomes a file entry");
    TEST_int(utest_dircache_file_became_folder(&obj, vol, vid), 0,
             "dircache: a file a folder replaced leaves when named");
    TEST_int(utest_dircache_file_takes_folder_name(&obj, vol, vid), 0,
             "dircache: a file under a folder's name drops the folder's tree");
    TEST_int(utest_dircache_replaced_folder_params_fail(&obj, vol, vid), 0,
             "dircache: a replaced working folder's parameters answer NOOBJ");
    TEST_int_or_skip(utest_dircache_replaced_access_fails(&obj, vol, vid), 0,
                     "dircache: FPAccess on a replaced working folder fails");
    TEST_int(utest_dircache_replaced_folder_create_fails(&obj, vol, vid), 0,
             "dircache: FPCreateFile under a replaced folder's DID fails");
    TEST_int(utest_dircache_gone_folder_children(&obj, vol, vid), 0,
             "dircache: a gone folder's children leave with it");
    TEST_int(utest_dircache_hint_gone_folder_children(&obj, vol, vid), 0,
             "dircache: a hint for a gone folder drops its children");
    TEST_int(utest_dircache_hint_eof_parent_gone(&obj), 0,
             "dircache: a worker whose parent ended ends at the hint pipe's "
             "EOF, and serves on while its parent lives, as a session "
             "without a parent does");
    TEST_int(utest_dircache_replaced_folder_listing(&obj, vol, vid), 0,
             "dircache: a replaced folder lists afresh, its old file gone");
    TEST_int(utest_dircache_stale_child_path_kept(&obj, vol, vid), 0,
             "dircache: a stale path two levels down leaves rows and dates "
             "alone");
    TEST_int(utest_dircache_moved_parent_keeps_rows(&obj, vol, vid), 0,
             "dircache: another session's rename leaves the child's row");
    TEST_int(utest_dircache_uncached_parent_keeps_rows(&obj, vol, vid), 0,
             "dircache: an uncached parent leaves a stale child's row");
    TEST_int(utest_dircache_search_skips_moved_child(&obj, vol, vid), 0,
             "dircache: a catalog search leaves out a stale child and answers");
    TEST_int(utest_dircache_resolve_moved_child_fails(&obj, vol, vid), 0,
             "dircache: FPResolveID in a stale child adds no rows under it");
    TEST_int(utest_dircache_healed_path_keeps_rows(&obj, vol, vid), 0,
             "dircache: a stale child path a request heals keeps both rows");
    TEST_int(utest_dircache_stale_name_path_repaired(&obj, vol, vid), 0,
             "dircache: a by-name walk enters a stale child where it went, "
             "and its old descriptor goes");
    TEST_int(utest_dircache_search_keeps_other_row(&obj, vol, vid), 0,
             "dircache: a catalog search keeps another folder's row");
    TEST_int(utest_dircache_search_finds_moved_folder(&obj, vol, vid), 0,
             "dircache: a catalog search finds a folder another session "
             "moved");
    TEST_int(utest_dircache_stale_path_takes_no_metadata(&obj, vol, vid), 0,
             "dircache: a stale path's refused stat takes no metadata");
    TEST_int(utest_dircache_replaced_folder_takes_row(&obj, vol, vid), 0,
             "dircache: a replaced folder takes its replacement's row");
    TEST_int(utest_dircache_rekeyed_folder_recounts(&obj, vol, vid), 0,
             "dircache: a re-keyed folder counts its offspring afresh");
    TEST_int(utest_dircache_inplace_refresh_children(&obj, vol, vid), 0,
             "dircache: a folder refreshed onto another inode drops children");
    TEST_int(utest_dircache_held_add_fails(&obj, vol, vid), 0,
             "dircache: a held folder a busy database gives no row answers "
             "MISC");
    TEST_int(utest_dircache_refresh_hints_siblings(&obj, vol, vid), 0,
             "dircache: a request's re-key hints the sibling sessions");
    TEST_int(utest_dircache_orphan_parent_no_row(&obj, vol, vid), 0,
             "dircache: a parent without a row takes no new child row");
    TEST_int(utest_dircache_orphan_move_fails(&obj, vol, vid), 0,
             "dircache: moving a folder whose parent DID is gone fails");
    TEST_int(utest_dircache_replaced_folder_by_did(&obj, vol, vid), 0,
             "dircache: a folder replaced without an entry answers NOOBJ "
             "by its DID");
    TEST_int(utest_dircache_replaced_file_by_cnid(&obj, vol, vid), 0,
             "dircache: a file replaced outside afpd answers NOOBJ by its "
             "CNID");
    TEST_int_or_skip(utest_dircache_stat_denied_by_did(&obj, vol, vid), 0,
                     "dircache: a denied stat answers ACCESS by the DID");
    TEST_int_or_skip(utest_dircache_ids_under_denied_folder(&obj, vol, vid), 0,
                     "dircache: FPResolveID and FPDeleteID under a denied "
                     "folder answer ACCESS");
    TEST_int_or_skip(utest_dircache_moved_folder_stat_denied(&obj, vol, vid),
                     0, "dircache: a moved folder whose stat is denied "
                     "answers ACCESS by its DID");
    TEST_int(utest_dircache_folder_became_file_by_did(&obj, vol, vid), 0,
             "dircache: a cached folder a file replaced answers NOOBJ by "
             "its DID");
    TEST_int(utest_dircache_moved_folder_file_at_name(&obj, vol, vid), 0,
             "dircache: a moved folder, a file at its old name, answers by "
             "its DID");
    TEST_int_or_skip(utest_dircache_ids_in_moved_denied_folder(&obj, vol, vid),
                     0, "dircache: FPResolveID and FPDeleteID under a moved "
                     "denied folder answer ACCESS");
    TEST_int(utest_dircache_child_of_replaced_folder(&obj, vol, vid), 0,
             "dircache: a cached folder under a replaced folder answers "
             "NOOBJ by its DID");
    TEST_int_or_skip(utest_dircache_row_rewritten_after_resolve(&obj, vol, vid),
                     0, "dircache: a row rewritten for the object after the "
                     "resolve answers and stays");
    TEST_int(utest_dircache_replacement_keeps_its_row(&obj, vol, vid), 0,
             "dircache: a file replaced by one with its own row is "
             "refused, and the replacement keeps its row");
    TEST_int_or_skip(volsys ? utest_dircache_replacement_keeps_its_cnid(&obj,
            volsys, vidsys) : TEST_SKIP, 0,
                     "dircache: on ea=sys a replacement keeps its CNID by "
                     "its name");
    TEST_int(utest_dircache_row_rewritten_at_retirement(&obj, vol, vid), 0,
             "dircache: a row rewritten as the refusal deletes stays");
    TEST_int(utest_dircache_row_moved_at_retirement(&obj, vol, vid), 0,
             "dircache: a row moved as the refusal deletes stays at its new "
             "name");
    TEST_int(utest_dircache_retirement_backend_failure(&obj, vol, vid), 0,
             "dircache: a refusal the backend cannot finish answers MISC "
             "and keeps the row");
    TEST_int(utest_dircache_moved_folder_ids_backend_failure(&obj, vol, vid),
             0, "dircache: FPResolveID and FPDeleteID in a moved folder the "
             "backend cannot look up answer MISC");
    TEST_int(utest_dircache_followed_link_replacement(&obj, vol, vid), 0,
             "dircache: a folder a followed link replaced answers NOOBJ by "
             "its DID");
    TEST_int(utest_dircache_link_row_rewritten_at_retirement(&obj, vol, vid),
             0, "dircache: a row rewritten for a followed link as the "
             "refusal deletes stays");
    TEST_int_or_skip(utest_dircache_rewritten_link_unreadable(&obj, vol, vid),
                     0, "dircache: a row rewritten for a followed link whose "
                     "lstat then fails answers MISC and stays");
    TEST_int_or_skip(utest_dircache_followed_link_unreadable(&obj, vol, vid),
                     0, "dircache: a followed link whose lstat fails answers "
                     "MISC and keeps its row");
    TEST_int_or_skip(utest_dircache_path_crosses_file_by_did(&obj, vol, vid),
                     0, "dircache: a stat that answers ENOTDIR answers NOOBJ "
                     "by the DID");
    TEST_int(utest_dircache_enumerate_vanished_folder(&obj, vol, vid), 0,
             "dircache: FPEnumerate of a cached folder that vanished answers "
             "NODIR");
    TEST_int(utest_dircache_resolveid_folder_a_file_took(&obj, vol, vid), 0,
             "dircache: FPResolveID in a folder a file took answers "
             "NOID");
    TEST_int(utest_dircache_deleteid_folder_a_file_took(&obj, vol, vid), 0,
             "dircache: FPDeleteID in a folder a file took deletes the "
             "ID");
    TEST_int_or_skip(utest_dircache_resolveid_getcwd_denied(&obj, vol, vid),
                     0, "dircache: FPResolveID with getcwd() denied answers "
                     "ACCESS");
    TEST_int(utest_dircache_search_after_self_heal(&obj, vol, vid), 0,
             "dircache: a catalog search after a self-heal finds the file");
    TEST_int(utest_dircache_walk_after_self_heal(&obj, vol, vid), 0,
             "dircache: a walking catalog search after a self-heal finds "
             "the file under its folder");
    TEST_int_or_skip(utest_dircache_walk_skips_denied_folder(&obj, vol, vid),
                     0, "dircache: a walking catalog search skips a denied "
                     "folder");
    TEST_int(utest_dircache_walk_backend_failure(&obj, vol, vid), 0,
             "dircache: a walking catalog search whose self-heal the "
             "backend cannot answer ends with MISC");
    TEST_int_or_skip(utest_dircache_walk_paused_folder_denied(&obj, vol, vid),
                     0, "dircache: a walking catalog search skips the denied "
                     "folder it paused in and lists the next one");
    TEST_int(utest_dircache_walk_gone_folder(&obj, vol, vid), 0,
             "dircache: a walking catalog search whose next folder is gone "
             "ends with NFILE");
    TEST_int_or_skip(utest_dircache_walk_unentered_folder(&obj, vol, vid), 0,
                     "dircache: a walking catalog search lists the folder "
                     "after one it cannot enter from its own listing");
    TEST_int_or_skip(utest_dircache_forkparms_after_self_heal(&obj, vol, vid),
                     0, "dircache: FPGetForkParms after a self-heal names "
                     "the folder");
    TEST_int(utest_dircache_followed_link_row(&obj, vol, vid), 0,
             "dircache: a followed link whose row records the link "
             "answers by its DID");
    TEST_int(utest_dircache_file_entry_not_entered(&obj, vol, vid), 0,
             "dircache: movecwd refuses a file entry");
    TEST_int(utest_dircache_file_of_replaced_folder(&obj, vol, vid), 0,
             "dircache: a file whose folder another replaced is refused "
             "by its CNID");
    TEST_int_or_skip(utest_dircache_folder_link_by_cnid(&obj, vol, vid), 0,
                     "dircache: a symlink to a folder named by its CNID "
                     "answers as by name");
    TEST_int_or_skip(utest_dircache_other_device_by_did(&obj, vol, vid), 0,
                     "dircache: a folder on another device than its row "
                     "answers NOOBJ by its DID");
    TEST_int(utest_dircache_exchange_by_cnid(&obj, vol, vid), 0,
             "dircache: FPExchangeFiles of a file named by its CNID keeps "
             "its row");
    TEST_int_or_skip(utest_dircache_setfileparms_link_by_cnid(&obj, vol, vid),
                     0, "dircache: FPSetFileParms of a symlink named by its "
                     "CNID takes it for the link");
    TEST_int_or_skip(utest_dircache_openfork_by_cnid_other_user(&obj, vol, vid),
                     0, "dircache: FPOpenFork of a file named by its CNID "
                     "checks its mode");
    TEST_int_or_skip(utest_dircache_file_stat_fails_by_cnid(&obj, vol, vid),
                     0, "dircache: a file whose stat fails answers ACCESS or "
                     "MISC by its CNID");
    TEST_int_or_skip(utest_dircache_createid_unenterable_folder(&obj, vol, vid),
                     0, "dircache: FPCreateID of a folder it cannot enter "
                     "keeps the folder's row");
    TEST_int(utest_dircache_fifo_by_cnid(&obj, vol, vid), 0,
             "dircache: a FIFO named by its CNID is refused as by name");
    TEST_int(utest_dircache_file_replaced_after_lookup(&obj, vol, vid), 0,
             "dircache: a file replaced after its lookup by CNID is refused");
    TEST_int(utest_dircache_file_deleted_after_lookup(&obj, vol, vid), 0,
             "dircache: a file deleted after its lookup by CNID is refused");
    TEST_int_or_skip(utest_movecwd_skips_getcwd(&obj, vol), 0,
                     "movecwd: a walking volume skips getcwd()");
    TEST_int_or_skip(utest_movecwd_at_descriptor_limit(&obj, vol), 0,
                     "movecwd: the walk falls back at the descriptor limit");
    TEST_int_or_skip(utest_movecwd_volume_walks(vol), 0,
                     "movecwd: macOS, illumos and Solaris hold the root");
    TEST_int_or_skip(utest_movecwd_rechecks_root(&obj, vol), 0,
                     "movecwd: an unsearchable volume root refuses below it");
    TEST_int_or_skip(utest_movecwd_walk_ignores_case(&obj, vol), 0,
                     "movecwd: the walk enters a folder whose case changed");
    TEST_int_or_skip(utest_movecwd_stale_root(&obj, vol), 0,
                     "movecwd: a stale held root is entered by its path");
    TEST_int_or_skip(utest_cname_steps_down_a_path(&obj, vol), 0,
                     "cname: a path of folder names steps from name to name");
    TEST_int_or_skip(utest_cname_step_takes_one_name(&obj, vol), 0,
                     "cname: a step enters a single name");
    TEST_int_or_skip(utest_cname_step_refuses_another_device(&obj, vol), 0,
                     "cname: a folder on another device takes the walk");
    TEST_int_or_skip(utest_cname_step_refuses_long_path(&obj, vol), 0,
                     "cname: a path of MAXPATHLEN or more takes the walk");
    TEST_int_or_skip(utest_cname_step_refuses_swapped_symlink(&obj, vol), 0,
                     "cname: a name made a symlink after its stat is refused");
    TEST_int_or_skip(utest_cname_step_keeps_the_device(&obj, vol), 0,
                     "cname: a step stays on the volume's device");
    TEST_int_or_skip(utest_cname_step_rechecks_the_device(&obj, vol), 0,
                     "cname: a step rechecks the device after its chdir()");
    TEST_int_or_skip(utest_enumerate_long_name_skipped(&obj, vid), 0,
                     "enumerate: names over 255 bytes are left out");
    TEST_int_or_skip(volsys ? utest_ea_param_reports_size(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a value over maxreply is refused with its size");
    TEST_int_or_skip(volsys ? utest_ea_protected_name_refused(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a protected name's size probe is refused");
    TEST_int_or_skip(volsys ? utest_ea_samba_size_matches(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: ea = samba probes the size the fetch delivers");
    TEST_int_or_skip(volsys ? utest_ea_missing_name_absent(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a missing name is absent on both paths");
    TEST_int_or_skip(volsys ? utest_ea_bad_name_refused(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: an empty or non-UTF-8 name is refused");
    TEST_int_or_skip(volsys ? utest_ea_missing_object_noobj(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a missing object is not found on both paths");
    TEST_int_or_skip(volsys ? utest_ea_names_cached(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: two lists of a file read its EAs once");
    TEST_int_or_skip(volsys ? utest_ea_names_follow_writes(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: cached names follow EA writes");
    TEST_int_or_skip(volsys ? utest_ea_names_subsecond_write(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a same-second outside write drops cached names");
    TEST_int_or_skip(volsys ? utest_ea_names_tier_lifecycle(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: cached names follow the entry's AD tier");
    TEST_int_or_skip(volsys ? utest_ea_names_follow_access(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: FPAccess does not hide a folder's EA change");
    TEST_int_or_skip(volsys ? utest_ea_refused_write_quiet(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a refused EA write hints no sibling");
    TEST_int_or_skip(volsys ? utest_ea_write_closed_dir(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: an EA write on a closed folder hits its entry");
    TEST_int_or_skip(volsys ? utest_ea_values_cached(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: one read serves the probe and later fetches");
    TEST_int_or_skip(volsys ? utest_ea_values_follow_writes(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: cached values follow EA writes");
    TEST_int_or_skip(volsys ? utest_ea_cache_counted(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: the statistics count stores, hits and drops");
    TEST_int_or_skip(volsys ? utest_ea_values_cap(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a value over the cap is read every time");
    TEST_int_or_skip(volsys ? utest_ea_hidden_name_uncached(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a name the list hides is read every time");
    TEST_int_or_skip(volsys ? utest_ea_oversize_value_refused(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a value over MAX_EA_SIZE is served as the cap");
    TEST_int_or_skip(volsys ? utest_ea_dir_lost_search_bit(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a closed folder is addressed from its parent");
    TEST_int_or_skip(volsys ? utest_ea_absent_name_from_list(&obj, volsys)
                     : TEST_SKIP, 0,
                     "extattr: a name the list lacks is absent without a read");
    TEST_int_or_skip(volsys ? utest_ea_copy_bare_lists_once(volsys)
                     : TEST_SKIP, 0,
                     "extattr: a copy of a file without attributes lists once");
    TEST_int_or_skip(volsys ? utest_ea_copy_empty_value_read_once(volsys)
                     : TEST_SKIP, 0,
                     "extattr: a copy reads an empty value once");
    TEST_int_or_skip(volsys ? utest_ea_copy_copies_values(volsys)
                     : TEST_SKIP, 0,
                     "extattr: a copy holds the values, not the metadata");
    TEST_int_or_skip(volsys ? utest_ea_copy_with_source_dirfd(volsys)
                     : TEST_SKIP, 0,
                     "extattr: a copy from a source dirfd restores cwd and holds its EA");
    TEST_int_or_skip(volsys ? utest_ea_copy_request_uses_sys_ea(&obj, volsys)
                     : TEST_SKIP, 0,
                     "FPCopyFile: the ea=sys VFS hook copies a user EA");
    TEST_int(utest_ea_copy_keeps_cwd(vol), 0,
             "extattr: a failed copy leaves the process in its folder");
    TEST_int(utest_enumerate_lname_is_the_files_own(&obj, vol, vid), 0,
             "enumerate: a mangled-looking name is listed as its own");
    TEST_int(utest_root_lname_is_the_volume_name(&obj, vol, vid), 0,
             "names: the volume root's long name is the volume's Mac name");
    TEST_int(utest_root_lname_beyond_the_mac_charset(&obj, vol, vid), 0,
             "names: a Mac name its charset lacks fails FPGetVolParms only");
    TEST_int(utest_enumerate_afp2_lists_the_mac_forms(&obj, vol, vid), 0,
             "enumerate: an AFP 2.1 listing holds the Mac charset forms");
    TEST_int(utest_enumerate_decomposed_name_is_mangled(&obj, vol, vid), 0,
             "enumerate: a decomposed unix name lists mangled, and opens");
    TEST_int(utest_mac_roman_currency_names(&obj, vol, vid), 0,
             "enumerate: Mac Roman currency and euro names resolve distinctly");
    TEST_int(utest_demangle_unknown_id_resolves_once(&obj, vol, vid), 0,
             "demangle: an unresolvable mangled-looking name costs one lookup");
    TEST_int(utest_demangle_cached_file_checks_its_entry(&obj, vol, vid), 0,
             "demangle: a cached file answers until its entry goes stale");
    TEST_int(utest_demangle_cached_folder_ignores_ctime(&obj, vol, vid), 0,
             "demangle: a cached folder answers whatever its entry's ctime");
    TEST_int(utest_demangle_hash_in_prefix(&obj, vol, vid), 0,
             "demangle: a '#' in a mangled name's prefix keeps it demanglable");
    TEST_int(utest_demangle_hash_in_extension(&obj, vol, vid), 0,
             "demangle: a mangled name whose extension holds an id demangles");
    TEST_int(utest_demangle_uncached_id_keeps_its_folder(&obj, vol, vid), 0,
             "demangle: an uncached object's mangled name stays in its folder");
    TEST_int(utest_demangle_literal_takes_no_sibling(&obj, vol, vid), 0,
             "demangle: a literal name takes no unconvertible sibling's place");
    TEST_int(utest_demangle_variant_needs_afp3(&obj, vol, vid), 0,
             "demangle: a variant demangles on the Mac OS X pass alone");
    TEST_int(utest_catsearch_converts_matches_only(&obj, vol, vid), 0,
             "catsearch: a search by date converts only its matches' names");
    TEST_int(utest_catsearch_lname_matches_accents(&obj, vol, vid), 0,
             "catsearch: a long-name search matches an accented name");
    TEST_int(utest_catsearch_match_takes_its_entrys_id(&obj, vol, vid), 0,
             "catsearch: a match takes its CNID from its dircache entry");
    TEST_int(utest_catsearch_db_exact_name(&obj, vol, vid), 0,
             "catsearch: an exact name past 100 containing names is found");
    TEST_int(utest_catsearch_db_exact_backslash(&obj, vol, vid), 0,
             "catsearch: an exact name reads a backslash as itself");
    TEST_int(utest_catsearch_db_exact_wildcards(&obj, vol, vid), 0,
             "catsearch: an exact name reads '%' and '_' as themselves");
    TEST_int(utest_catsearch_db_exact_dotted(&obj, vol, vid), 0,
             "catsearch: an exact name finds the names that lower alike, "
             "I with dot above included");
#ifdef WITH_SPOTLIGHT
    TEST_int_or_skip(utest_spotlight_long_query(vol), 0,
                     "Spotlight converts a query longer than MAXPATHLEN "
                     "whole");
    TEST_int_or_skip(utest_spotlight_query_pieces(vol), 0,
                     "Spotlight converts a long run of decomposed letters "
                     "whole, and a casefold volume keeps the comparisons");
    TEST_int(utest_spotlight_store_date_respects_readonly(vol), 0,
             "Spotlight date writes honor read-only volumes and report failures");
#endif
    TEST_int(utest_catsearch_db_exact_many(&obj, vol, vid), 0,
             "catsearch: more than 100 files of one name are all found once "
             "in the database");
    TEST_int(utest_catsearch_db_one_at_a_time(&obj, vol, vid), 0,
             "catsearch: one match a reply reaches the end of the search");
    TEST_int(utest_catsearch_db_new_search(&obj, vol, vid), 0,
             "catsearch: a paused search's position continues no other search");
    TEST_int(utest_catsearch_db_interleaved(&obj, vol, vid), 0,
             "catsearch: two paused searches continue each its own");
    TEST_int(utest_catsearch_db_fifth(&obj, vol, vid), 0,
             "catsearch: a new search that ends at once leaves four paused "
             "ones their slots");
    TEST_int(utest_catsearch_db_file_gone(&obj, vol, vid), 0,
             "catsearch: a file removed outside AFP drops out of the search");
    TEST_int(utest_catsearch_db_walks_past_cap(&obj, vol, vid), 0,
             "catsearch: a name of more files than a search holds walks the "
             "volume");
    TEST_int(utest_createfile_registers_in_its_folder(&obj, vol, vid), 0,
             "create: a file made through a path registers in its folder");
    TEST_int(utest_openfork_registers_in_its_folder(&obj, vol, vid), 0,
             "openfork: a file opened through a path registers in its folder");
    TEST_int(utest_createid_registers_in_its_folder(&obj, vol, vid), 0,
             "createid: an ID made through a path registers in its folder");
    TEST_int(utest_file_by_cnid_resolves_once(&obj, vol, vid), 0,
             "getfiledirparms: a file named by its CNID resolves once and "
             "adds nothing");
    /* drives a full close/reopen cycle on vol and hands it back open */
    TEST_int(test_pfd_vol_close_purges_slots(&obj, vol), 0,
             "closevol: pfd slots keyed on the volume are retired");
    /* cleanup — vol may be closed if the cycle's reopen failed (closevol
     * is not idempotent: dir_free(v_root) has no NULL guard) */
    curdir = NULL;

    if (vol->v_flags & AFPVOL_OPEN) {
        closevol(&obj, vol);
    }

    if (volsys) {
        closevol(&obj, volsys);
    }

    unload_volumes(&obj);
    test_plan(test_case_num);
}
