/*
 * Copyright (C) 2010 Frank Lahm <franklahm@gmail.com>
 * Copyright (C) 2026 Daniel Markstedt <daniel@mindani.net>
 * Copyright (C) 2026 Andy Lemin (andylemin)
 *
 * dsi_test_header(), dsi_test_cleanup(), the session set-up in
 * dsi_test_open() and the AppleDouble header packing of pack_appledouble()
 * come from test.c; write_disk_file() comes from subtests_cnid.c, and
 * drop_entry() from subtests.c.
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
 * @brief The component tests' helpers: AFP commands called on a session
 *        object and their replies, files written to disk, and DSI sessions
 *        served in a child
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atalk/adouble.h>
#include <atalk/cnid.h>
#include <atalk/compat.h>
#include <atalk/directory.h>
#include <atalk/dsi.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/netatalk_conf.h>
#include <atalk/queue.h>
#include <atalk/server_ipc.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#include "acls.h"
#include "afp_config.h"
#include "afpfunc_helpers.h"
#include "desktop.h"
#include "dircache.h"
#include "directory.h"
#include "extattrs.h"
#include "file.h"
#include "filedir.h"
#include "fork.h"
#include "hash.h"
#include "subtests.h"
#include "switch.h"
#include "test.h"
#include "virtual_icon.h"
#include "volume.h"


#define rbufsize 128000
static char rbuf[rbufsize];
static size_t rbuflen;

#define ADD(a, b, c) (a) += (c); \
                         (b) += (c)

#define PUSHBUF(p, val, size, len) \
    memcpy((p), (val), (size));    \
    (p) += (size);                 \
    (len) += (size)

#define PUSHVAL(p, t, val, len)         \
    { \
        t type = val;                          \
        memcpy(p, &type, sizeof(t));           \
        (p) += sizeof(t);                      \
        (len) += sizeof(t);                    \
    }

static int push_path(char **bufp, const char *name)
{
    int len = 0;
    int slen = strlen(name);
    char *p = *bufp;
    PUSHVAL(p, uint8_t, 3, len); /* path type */
    PUSHVAL(p, uint32_t, htonl(kTextEncodingUTF8), len); /* text encoding hint */
    PUSHVAL(p, uint16_t, htons(slen), len);

    if (slen) {
        for (int i = 0; i < slen; i++) {
            if (name[i] == '/') {
                p[i] = 0;
            } else {
                p[i] = name[i];
            }
        }

        len += slen;
    }

    *bufp += len;
    return len;
}

/*! @brief Step a request pointer to an even address, where afpd reads words */
static void pad_even(char **bufp, int *len)
{
    char *p = *bufp;

    if ((uintptr_t)p & 1) {
        *bufp = p + 1;
        (*len)++;
    }
}

/*!
 * @brief Push an EA name: a pad byte when its length word would start at
 *        an odd address, the length, the bytes
 */
static int push_eaname(char **bufp, const char *attr)
{
    uint16_t attrlen = (uint16_t)strlen(attr);
    char *p = *bufp;
    int len = 0;
    pad_even(&p, &len);
    PUSHVAL(p, uint16_t, htons(attrlen), len);
    PUSHBUF(p, attr, attrlen, len);
    *bufp = p;
    return len;
}

/***********************************************************************************
 * Interface
 ***********************************************************************************/

char **cnamewrap(const char *name)
{
    static char buf[256] = { 0 };
    static char *p;
    int len = 0;
    /* cname() moved p past the path the last call handed out */
    p = buf;
    PUSHVAL(p, uint8_t, 3, len); /* path type */
    PUSHVAL(p, uint32_t, htonl(kTextEncodingUTF8), len); /* text encoding hint */
    size_t avail = sizeof(buf) - len - sizeof(uint16_t);
    size_t namelen = strnlen(name, avail);
    PUSHVAL(p, uint16_t, htons(namelen), len);
    memcpy(p, name, namelen);
    p = buf;
    return &p;
}

/*!
 * @brief FPGetFileDirParms for name under did with the given bitmaps
 *
 * An AFP 2 session gets the name as one element of a long name path, the only
 * path type it takes.
 *
 * @param[in] obj      the test session
 * @param[in] vid      the open volume
 * @param[in] did      the parent folder
 * @param[in] name     the object, "" for the folder itself
 * @param[in] fbitmap  the file bitmap
 * @param[in] dbitmap  the directory bitmap
 * @returns the AFP result
 */
int getfiledirparms_bitmap(AFPObj *obj, uint16_t vid, cnid_t did,
                           const char *name, uint16_t fbitmap,
                           uint16_t dbitmap)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    PUSHVAL(p, uint16_t, htons(fbitmap), len);
    PUSHVAL(p, uint16_t, htons(dbitmap), len);

    if (obj->afp_version >= 30) {
        len += push_path(&p, name);
    } else {
        uint8_t slen = (uint8_t)strlen(name);
        PUSHVAL(p, uint8_t, 2, len); /* path type */
        PUSHVAL(p, uint8_t, slen, len);
        PUSHBUF(p, name, slen, len);
    }

    return afp_getfildirparams(obj, buf, len, rbuf, &rbuflen);
}

/*!
 * @brief FPGetFileDirParms for name under did, asking for the CNID and name
 *
 * @param[in] obj   the test session
 * @param[in] vid   the open volume
 * @param[in] did   the parent folder
 * @param[in] name  the object
 * @returns the AFP result
 */
int getfiledirparms(AFPObj *obj, uint16_t vid, cnid_t did, const char *name)
{
    return getfiledirparms_bitmap(obj, vid, did, name,
                                  (1 << FILPBIT_FNUM) | (1 << FILPBIT_PDINFO),
                                  (1 << DIRPBIT_DID) | (1 << DIRPBIT_PDINFO));
}

int createdir(AFPObj *obj, uint16_t vid, cnid_t did, const char *name)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    len += push_path(&p, name);
    return afp_createdir(obj, buf, len, rbuf, &rbuflen);
}

int createfile(AFPObj *obj, uint16_t vid, cnid_t did, const char *name)
{
    static char buf[512] = { 0 };
    char *p = buf;
    int len = 0;
    PUSHVAL(p, uint16_t, htons(128), len); /* hard create */
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    len += push_path(&p, name);
    return afp_createfile(obj, buf, len, rbuf, &rbuflen);
}

/*! @brief FPCreateFile of name in did without the hard create flag */
int createfile_soft(AFPObj *obj, uint16_t vid, cnid_t did, const char *name)
{
    static char buf[512] = { 0 };
    char *p = buf;
    int len = 0;
    PUSHVAL(p, uint16_t, 0, len);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    len += push_path(&p, name);
    return afp_createfile(obj, buf, len, rbuf, &rbuflen);
}

int delete (AFPObj *obj, uint16_t vid, cnid_t did, const char *name)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    PUSHVAL(p, uint16_t, htons(128), len); /* hard create */
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    len += push_path(&p, name);
    return afp_delete(obj, buf, len, rbuf, &rbuflen);
}

/*! @brief FPGetComment of name in did */
int getcomment(AFPObj *obj, uint16_t vid, cnid_t did, const char *name)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    len += push_path(&p, name);
    return afp_getcomment(obj, buf, len, rbuf, &rbuflen);
}

/*! @brief FPAddComment of a one-byte comment to name in did */
int addcomment(AFPObj *obj, uint16_t vid, cnid_t did, const char *name)
{
    return addcomment_text(obj, vid, did, name, "c");
}

/*! @brief FPAddComment of a short text to name in did */
int addcomment_text(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
                    const char *text)
{
    static char buf[256] = { 0 };
    const uint8_t textlen = (uint8_t)strlen(text);
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    len += push_path(&p, name);
    pad_even(&p, &len);
    *p++ = (char)textlen;
    memcpy(p, text, textlen);
    len += 1 + textlen;
    return afp_addcomment(obj, buf, len, rbuf, &rbuflen);
}

/*! @brief FPRemoveComment of name in did */
int rmvcomment(AFPObj *obj, uint16_t vid, cnid_t did, const char *name)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    len += push_path(&p, name);
    return afp_rmvcomment(obj, buf, len, rbuf, &rbuflen);
}

/*! @brief FPRename of name in did to newname */
int renameobj(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
              const char *newname)
{
    static char buf[512] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    len += push_path(&p, name);
    len += push_path(&p, newname);
    return afp_rename(obj, buf, len, rbuf, &rbuflen);
}

/*! @brief FPMoveAndRename of name in sdid into dname in ddid as newname */
int moveobj(AFPObj *obj, uint16_t vid, cnid_t sdid, const char *name,
            cnid_t ddid, const char *dname, const char *newname)
{
    static char buf[768] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, sdid, len);
    PUSHVAL(p, cnid_t, ddid, len);
    len += push_path(&p, name);
    len += push_path(&p, dname);
    len += push_path(&p, newname);
    return afp_moveandrename(obj, buf, len, rbuf, &rbuflen);
}

/*! @brief FPCopyFile of name in sdid to newname in ddid of the same volume */
int copyfileobj(AFPObj *obj, uint16_t vid, cnid_t sdid, const char *name,
                cnid_t ddid, const char *newname)
{
    static char buf[768] = { 0 };
    char *p = buf;
    int len = 0;

    /* the fixed fields and the three path headers take 35 bytes */
    if (strlen(name) + strlen(newname) > sizeof(buf) - 35) {
        return -1;
    }

    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, sdid, len);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, ddid, len);
    len += push_path(&p, name);
    len += push_path(&p, "");
    len += push_path(&p, newname);
    return afp_copyfile(obj, buf, len, rbuf, &rbuflen);
}

/*!
 * @brief FPEnumerateExt2 of did with the given bitmaps and range
 *
 * @param[in] obj      the test session
 * @param[in] vid      the open volume
 * @param[in] did      the folder to list
 * @param[in] fbitmap  the file bitmap
 * @param[in] dbitmap  the directory bitmap
 * @param[in] sindex   the first entry, 1-based
 * @param[in] reqcnt   the number of entries asked for
 * @returns the AFP result
 */
int enumerate_range(AFPObj *obj, uint16_t vid, cnid_t did, uint16_t fbitmap,
                    uint16_t dbitmap, uint32_t sindex, uint16_t reqcnt)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    PUSHVAL(p, uint16_t, htons(fbitmap), len);
    PUSHVAL(p, uint16_t, htons(dbitmap), len);
    PUSHVAL(p, uint16_t, htons(reqcnt), len);
    PUSHVAL(p, uint32_t, htonl(sindex), len);
    PUSHVAL(p, uint32_t, htonl(rbufsize), len);
    len += push_path(&p, "");
    /* enumerate() reads *rbuflen as the reply buffer's capacity */
    rbuflen = rbufsize;
    return afp_enumerate_ext2(obj, buf, len, rbuf, &rbuflen);
}

/*!
 * @brief FPEnumerateExt2 of the first twenty entries of did, asking for the
 *        parent, CNID and name of each
 *
 * @param[in] obj  the test session
 * @param[in] vid  the open volume
 * @param[in] did  the folder to list
 * @returns 0 when the listing answered, with or without entries, else -1
 */
int enumerate(AFPObj *obj, uint16_t vid, cnid_t did)
{
    int ret = enumerate_range(obj, vid, did,
                              (1 << FILPBIT_PDID) | (1 << FILPBIT_FNUM) |
                              (1 << FILPBIT_PDINFO),
                              (1 << DIRPBIT_PDID) | (1 << DIRPBIT_DID) |
                              (1 << DIRPBIT_PDINFO),
                              1, 20);

    if (ret != AFPERR_NOOBJ && ret != AFP_OK) {
        return -1;
    }

    return 0;
}

uint16_t afpd_test_openvol(AFPObj *obj, const char *name)
{
    int ret;
    uint16_t bitmap;
    uint16_t vid;
    static char buf[32] = { 0 };
    char *p = buf;
    char len = strlen(name);
    p += 2;
    /* bitmap */
    bitmap = htons(1 << VOLPBIT_VID);
    memcpy(p, &bitmap, 2);
    p += 2;
    /* name */
    *p = len;
    p++;
    memcpy(p, name, len);
    p += len;
    len += 2 + 2 + 1; /* (command+pad) + bitmap + len */

    if (len & 1) {
        len++;
    }

    rbuflen = 0;

    if ((ret = afp_openvol(obj, buf, len, rbuf, &rbuflen)) != AFP_OK) {
        return 0;
    }

    p = rbuf;
    memcpy(&bitmap, p, 2);
    p += 2;
    bitmap = ntohs(bitmap);

    if (!(bitmap & 1 << VOLPBIT_VID)) {
        return 0;
    }

    memcpy(&vid, p, 2);
    return vid;
}

/*! @brief Pack a DSI request header in wire format */
void dsi_test_header(uint8_t *block, uint8_t command, uint16_t request_id,
                     uint32_t code_or_doff, uint32_t len)
{
    uint16_t request_id_be;
    uint32_t code_or_doff_be;
    uint32_t len_be;
    uint32_t reserved_be;
    memset(block, 0, DSI_BLOCKSIZ);
    block[0] = DSIFL_REQUEST;
    block[1] = command;
    request_id_be = htons(request_id);
    code_or_doff_be = htonl(code_or_doff);
    len_be = htonl(len);
    reserved_be = 0;
    memcpy(block + 2, &request_id_be, sizeof(request_id_be));
    memcpy(block + 4, &code_or_doff_be, sizeof(code_or_doff_be));
    memcpy(block + 8, &len_be, sizeof(len_be));
    memcpy(block + 12, &reserved_be, sizeof(reserved_be));
}

/*!
 * @brief Pack a request frame at p: a header of command for request_id with
 *        data offset doff and length len, then len bytes of zeros, the first
 *        afp_command
 *
 * @returns the frame's length
 */
size_t dsi_test_frame(uint8_t *p, uint8_t command, uint16_t request_id,
                      uint32_t doff, uint32_t len, uint8_t afp_command)
{
    dsi_test_header(p, command, request_id, doff, len);
    memset(p + DSI_BLOCKSIZ, 0, len);

    if (len > 0) {
        p[DSI_BLOCKSIZ] = afp_command;
    }

    return DSI_BLOCKSIZ + len;
}

/*!
 * @brief A DSI session on one end of an AF_UNIX socketpair, its command
 *        buffer one quantum as afpd sizes it, its read-ahead buffer one
 *        quantum and its attention quantum the default; peer gets the other
 *        end
 *
 * @returns 0, or -1 with nothing left open
 */
int dsi_test_open(DSI *dsi, uint32_t quantum, int *peer)
{
    int fds[2];
    memset(dsi, 0, sizeof(*dsi));
    dsi->socket = -1;
    dsi->attn_quantum = DSI_DEFQUANT;
    dsi->splice_pipe[0] = dsi->splice_pipe[1] = -1;
    dsi->splice_size = DEFAULT_SPLICE_SIZE;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        return -1;
    }

    dsi->server_quantum = quantum;
    dsi->commands = calloc(1, quantum);
    dsi->buffer = calloc(1, quantum);

    if (dsi->commands == NULL || dsi->buffer == NULL) {
        free(dsi->commands);
        free(dsi->buffer);
        dsi->commands = NULL;
        dsi->buffer = NULL;
        close(fds[0]);
        close(fds[1]);
        return -1;
    }

    dsi->socket = fds[1];
    dsi->start = dsi->eof = dsi->buffer;
    dsi->end = dsi->buffer + quantum;
    *peer = fds[0];
    return 0;
}

/*! @brief Close the session's socket and pipe and free its buffers */
void dsi_test_cleanup(DSI *dsi)
{
    if (dsi->socket != -1) {
        close(dsi->socket);
    }

    dsi_close_pipe(dsi);
    free(dsi->commands);
    free(dsi->buffer);
}

/*!
 * @brief Replace the session's socketpair with a loopback TCP connection,
 *        the transport of a real session; peer gets the client end
 *
 * @returns 0, or -1 with the socketpair left in place
 */
int dsi_test_connect_tcp(DSI *dsi, int *peer)
{
    struct sockaddr_in addr = { .sin_family = AF_INET };
    socklen_t alen = sizeof(addr);
    int lsock;
    int client = -1;
    int server = -1;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if ((lsock = socket(AF_INET, SOCK_STREAM, 0)) == -1) {
        return -1;
    }

    if (bind(lsock, (struct sockaddr *)&addr, sizeof(addr)) == 0
            && listen(lsock, 1) == 0
            && getsockname(lsock, (struct sockaddr *)&addr, &alen) == 0
            && (client = socket(AF_INET, SOCK_STREAM, 0)) != -1
            && connect(client, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        server = accept(lsock, NULL, NULL);
    }

    close(lsock);

    if (server == -1 || setnonblock(server, 1) != 0) {
        if (client != -1) {
            close(client);
        }

        if (server != -1) {
            close(server);
        }

        return -1;
    }

    close(dsi->socket);
    close(*peer);
    dsi->socket = server;
    *peer = client;
    return 0;
}

/*!
 * @brief Tell whether errnum, a loopback connection's failure, means there is
 *        no loopback, as in a sandbox without a network of its own or one
 *        that filters it
 */
int dsi_test_no_loopback(int errnum)
{
    return errnum == EADDRNOTAVAIL || errnum == ENETUNREACH
           || errnum == EAFNOSUPPORT || errnum == EACCES || errnum == EPERM
           || errnum == ECONNREFUSED || errnum == ETIMEDOUT;
}

/*! @brief proto_close of a test session: close its socket */
void dsi_test_close_socket(DSI *dsi)
{
    close(dsi->socket);
    dsi->socket = -1;
}

/*!
 * @brief cnid_get() of a session process's CNID backend, which knows no file
 *
 * @returns CNID_INVALID
 */
static cnid_t dsi_test_cnid_get(struct _cnid_db *cdb _U_, cnid_t did _U_,
                                const char *name _U_, size_t len _U_)
{
    return CNID_INVALID;
}

/*!
 * @brief cnid_resolve() of a session process's CNID backend, which knows no
 *        file, so a directory the session's dircache misses is not found
 *
 * @returns NULL
 */
static char *dsi_test_cnid_resolve(struct _cnid_db *cdb _U_, cnid_t *id _U_,
                                   void *buffer _U_, size_t len _U_,
                                   uint64_t *dev _U_, uint64_t *ino _U_)
{
    return NULL;
}

uid_t dsi_test_closed_euid = (uid_t) -1;
uint8_t dsi_test_closed_in_root;

/*!
 * @brief cnid_close() of a session process's CNID backend, which holds
 *        nothing: it notes the close's euid and whether it ran in the root
 *        directory
 */
static void dsi_test_cnid_close(struct _cnid_db *cdb _U_)
{
    /* no other directory's name fits */
    char cwd[2];
    dsi_test_closed_euid = geteuid();
    dsi_test_closed_in_root = getcwd(cwd, sizeof(cwd)) != NULL;
}

/* the CNID backend of a session process: the calls a fork's and a volume's
 * close make, answered without a database */
static struct _cnid_db dsi_test_cnid = {
    .cnid_get = dsi_test_cnid_get,
    .cnid_resolve = dsi_test_cnid_resolve,
    .cnid_close = dsi_test_cnid_close,
};

/*!
 * @brief Serve a copy of obj in a session process: afp_over_dsi() on the
 *        server end of a loopback TCP connection, with flags added to the
 *        session's DSI flags; peer gets the client end
 *
 * The session process gives each volume with a CNID database a backend that
 * knows no file, so it closes its forks and volumes as a session does: an
 * SQLite connection is unusable across fork(), and a new one in the child
 * meets the SQLite state fork() copied from the harness, which fails on
 * macOS. With uid 0 it ends as afp_over_dsi() ends a session that never
 * logged in, at the end of its stream; with another uid it is logged in, and
 * enters the disconnected state there until a termination. ipc_fd, a socket,
 * serves as its IPC and descriptor channels to the main process, -1 for none.
 *
 * @returns the session process's pid, or -1 with errno and nothing started
 */
pid_t dsi_test_serve_as(const AFPObj *obj, uid_t uid, int ipc_fd,
                        uint32_t flags, int *peer)
{
    DSI *dsi = calloc(1, sizeof(*dsi));
    pid_t pid = -1;
    int err;

    if (dsi == NULL || dsi_test_open(dsi, DSI_DATASIZ, peer) != 0) {
        free(dsi);
        return -1;
    }

    if (dsi_test_connect_tcp(dsi, peer) == 0) {
        /* nothing buffered is written twice */
        fflush(NULL);
        pid = fork();
    }

    if (pid == 0) {
        AFPObj session = *obj;
        close(*peer);

        for (struct vol *vol = getvolumes(); vol != NULL; vol = vol->v_next) {
            if (vol->v_cdb != NULL) {
                vol->v_cdb = &dsi_test_cnid;
            }
        }

        session.dsi = dsi;
        session.proto = AFPPROTO_DSI;
        session.ipc_fd = ipc_fd;
        session.pass_fd = ipc_fd >= 0 ? dup(ipc_fd) : -1;
        session.hint_fd = -1;
        session.uid = uid;
        /* the process keeps the harness's euid, root's under root */
        session.euid = geteuid();
        /* programs the session starts run without the preloaded interposer,
         * which not every build's shell can load */
        unsetenv("LD_PRELOAD");
        dsi->AFPobj = &session;
        dsi->proto_close = dsi_test_close_socket;
        dsi->flags |= flags;
        /* the table login sets up for an AFP 3 client */
        afp_switch = postauth_switch;
        postauth_switch[AFP_READ_EXT] = afp_read_ext;
        postauth_switch[AFP_WRITE_EXT] = afp_write_ext;
        afp_over_dsi(&session);
        _exit(0);
    }

    err = errno;

    if (pid == -1) {
        close(*peer);
    }

    dsi_test_cleanup(dsi);
    free(dsi);
    errno = err;
    return pid;
}

/*!
 * @brief dsi_test_serve_as() for a session that never logged in and has no
 *        master afpd
 *
 * @returns the session process's pid, or -1 with errno and nothing started
 */
pid_t dsi_test_serve(const AFPObj *obj, int *peer)
{
    return dsi_test_serve_as(obj, 0, -1, 0, peer);
}

/* ThreadSanitizer's status after a report; no session exits 66 otherwise */
#define DSI_TEST_TSAN_STATUS 66

/*!
 * @brief End a session process dsi_test_serve() or dsi_test_serve_as()
 *        started: close the client end, unless peer is -1 for an end the
 *        caller keeps, so the session meets the end of its stream and exits,
 *        then reap it, killing it only after thirty seconds, since a kill
 *        during its exit cuts short what exit() writes; a logged-in session
 *        needs a termination first
 *
 * @returns 0 when the session exited with any status but ThreadSanitizer's
 *          report status, valgrind's for inherited memory included; else -1
 */
int dsi_test_reap(pid_t pid, int peer)
{
    struct timespec tick = { .tv_nsec = 10 * 1000 * 1000 };
    int status = -1;

    if (peer != -1) {
        close(peer);
    }

    for (int i = 0; i < 3000; i++) {
        if (waitpid(pid, &status, WNOHANG) != 0) {
            return (WIFEXITED(status)
                    && WEXITSTATUS(status) != DSI_TEST_TSAN_STATUS) ? 0 : -1;
        }

        nanosleep(&tick, NULL);
    }

    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    return -1;
}

/*!
 * @brief Limit the process's file size to limit bytes, SIGXFSZ ignored so
 *        that a write past it fails with EFBIG, as on a volume filling up
 *
 * @returns 0, or -1 with the limit and the signal's disposition unchanged
 */
int fsize_cap(struct fsize_cap *cap, rlim_t limit)
{
    struct rlimit capped;

    if (getrlimit(RLIMIT_FSIZE, &cap->saved) != 0) {
        return -1;
    }

    capped = cap->saved;
    capped.rlim_cur = limit;
    cap->xfsz = signal(SIGXFSZ, SIG_IGN);

    if (setrlimit(RLIMIT_FSIZE, &capped) != 0) {
        signal(SIGXFSZ, cap->xfsz);
        return -1;
    }

    return 0;
}

/*!
 * @brief Give back the file size limit and the SIGXFSZ disposition that
 *        fsize_cap() changed
 *
 * @returns 0, or -1 when the limit stays capped
 */
int fsize_uncap(const struct fsize_cap *cap)
{
    int rc = setrlimit(RLIMIT_FSIZE, &cap->saved);
    signal(SIGXFSZ, cap->xfsz);
    return rc;
}

/*!
 * @brief Serve a built-in icon as the virtual icon file at the volume root
 *
 * @returns 0, or -1 when the volume builds no icon
 */
int vi_lend(struct vol *vol, struct vi_lent *lent)
{
    lent->legacy = vol->v_legacyicon;
    lent->icon = vol->v_icon_rfork;
    lent->icon_len = vol->v_icon_rfork_len;
    vol->v_icon_rfork = NULL;
    vol->v_legacyicon = "globe";
    virtual_icon_init(vol);
    return vol->v_icon_rfork != NULL ? 0 : -1;
}

/*! @brief Free the lent icon and give the volume its own settings back */
void vi_return(struct vol *vol, const struct vi_lent *lent)
{
    free(vol->v_icon_rfork);
    vol->v_icon_rfork = lent->icon;
    vol->v_icon_rfork_len = lent->icon_len;
    vol->v_legacyicon = lent->legacy;
}

/*!
 * @brief FPOpenFork asking for the file parameters in bitmap; on AFP_OK
 *        refnum holds the fork reference as afp_openfork() writes it and
 *        of_find() reads it
 */
int openfork_bitmap(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
                    uint8_t fork, uint16_t access, uint16_t bitmap,
                    uint16_t *refnum)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    int ret;
    /* command byte, then the fork selector */
    ADD(p, len, 1);
    PUSHVAL(p, uint8_t, fork, len);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    PUSHVAL(p, uint16_t, htons(bitmap), len);
    PUSHVAL(p, uint16_t, htons(access), len);
    len += push_path(&p, name);
    rbuflen = sizeof(rbuf);
    ret = afp_openfork(obj, buf, len, rbuf, &rbuflen);

    if (ret == AFP_OK) {
        memcpy(refnum, rbuf + 2, sizeof(*refnum));
    }

    return ret;
}

/*!
 * @brief FPOpenFork with no parameters in the reply
 */
int openfork(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
             uint8_t fork, uint16_t access, uint16_t *refnum)
{
    return openfork_bitmap(obj, vid, did, name, fork, access, 0, refnum);
}

/*! @brief FPCloseFork of refnum */
int closefork(AFPObj *obj, uint16_t refnum)
{
    static char buf[4] = { 0 };
    memcpy(buf + 2, &refnum, sizeof(refnum));
    return afp_closefork(obj, buf, sizeof(buf), rbuf, &rbuflen);
}

/*!
 * @brief FPByteRangeLockExt on an open fork
 *
 * @param[in]  obj     the test session
 * @param[in]  refnum  the fork
 * @param[in]  end     nonzero to count offset from the fork's end
 * @param[in]  clear   nonzero to release the range, zero to take it
 * @param[in]  offset  first byte of the range
 * @param[in]  length  length of the range
 * @param[out] start   the range start the reply carries, or NULL
 * @returns the AFP result
 */
int bytelock_ext(AFPObj *obj, uint16_t refnum, int end, int clear,
                 uint64_t offset, uint64_t length, uint64_t *start)
{
    static uint8_t buf[20] = { AFP_BYTELOCK_EXT, 0 };
    uint64_t offset_be = hton64(offset);
    uint64_t length_be = hton64(length);
    uint64_t start_be;
    int rc;
    buf[1] = (end ? 0x80 : 0) | (clear ? 0x01 : 0);
    memcpy(buf + 2, &refnum, sizeof(refnum));
    memcpy(buf + 4, &offset_be, sizeof(offset_be));
    memcpy(buf + 12, &length_be, sizeof(length_be));
    rbuflen = sizeof(rbuf);
    rc = afp_bytelock_ext(obj, (char *)buf, sizeof(buf), rbuf, &rbuflen);

    /* the reply carries the range's start; the same swap converts it back */
    if (start != NULL && rc == AFP_OK && rbuflen == sizeof(start_be)) {
        memcpy(&start_be, rbuf, sizeof(start_be));
        *start = hton64(start_be);
    }

    return rc;
}

/*!
 * @brief FPAccess: does the session's user hold rights on name under did?
 *
 * The UUID field stays zero: check_acl_access() never reads it, so both ACL
 * paths take the user from obj.
 *
 * @param[in] obj     the test session
 * @param[in] vid     the open volume
 * @param[in] did     the parent folder
 * @param[in] name    the object, "" for the folder itself
 * @param[in] rights  the Darwin rights asked for
 * @returns the AFP result; -1 where no ACL can be read, which a build
 *          without ACL support answers for every request
 */
int checkaccess(AFPObj *obj _U_, uint16_t vid _U_, cnid_t did _U_,
                const char *name _U_, uint32_t rights _U_)
{
#ifdef HAVE_ACLS
    static char buf[1024] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    /* bitmap, UUID */
    PUSHVAL(p, uint16_t, 0, len);
    ADD(p, len, UUID_BINSIZE);
    PUSHVAL(p, uint32_t, htonl(rights), len);
    len += push_path(&p, name);
    return afp_access(obj, buf, len, rbuf, &rbuflen);
#else
    return -1;
#endif
}

/*!
 * @brief FPResolveID: the parameters of the file a CNID names
 *
 * @param[in] obj   the test session
 * @param[in] vid   the open volume
 * @param[in] cnid  the file's ID
 * @returns the AFP result
 */
int resolveid(AFPObj *obj, uint16_t vid, cnid_t cnid)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, cnid, len);
    PUSHVAL(p, uint16_t, htons(1 << FILPBIT_FNUM), len);
    return afp_resolveid(obj, buf, len, rbuf, &rbuflen);
}

/*!
 * @brief FPDeleteID of a CNID
 *
 * @param[in] obj   the test session
 * @param[in] vid   the open volume
 * @param[in] cnid  the file's ID
 * @returns the AFP result
 */
int deleteid(AFPObj *obj, uint16_t vid, cnid_t cnid)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, cnid, len);
    return afp_deleteid(obj, buf, len, rbuf, &rbuflen);
}

/*!
 * @brief FPCreateID of the file a path from did names
 *
 * @param[in]  obj   the test session
 * @param[in]  vid   the open volume
 * @param[in]  did   the folder the path starts from
 * @param[in]  name  the file's path
 * @param[out] id    on AFP_OK or AFPERR_EXISTID, the file's CNID
 * @returns the AFP result
 */
int createid(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
             cnid_t *id)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    int ret;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    len += push_path(&p, name);
    ret = afp_createid(obj, buf, len, rbuf, &rbuflen);

    if (ret == AFP_OK || ret == AFPERR_EXISTID) {
        memcpy(id, rbuf, sizeof(*id));
    }

    return ret;
}

/*!
 * @brief Touch a file until its modification time reaches a new second,
 *        then wait a tick
 *
 * A file's stamp may trail or lead time() by a tick of the kernel's coarse
 * clock; the wait after the stamp moves lets every clock reach its second.
 *
 * @param[in] path  file to touch
 *
 * @returns 0, or -1 if the file cannot be touched or its modification time
 *          does not move within five seconds
 */
int next_second(const char *path)
{
    const struct timespec tick = { .tv_sec = 0, .tv_nsec = 20 * 1000 * 1000 };
    const time_t deadline = time(NULL) + 5;
    struct stat st;
    time_t start = -1;

    while (time(NULL) < deadline && utimensat(AT_FDCWD, path, NULL, 0) == 0
            && stat(path, &st) == 0) {
        if (start == -1) {
            start = st.st_mtime;
        } else if (st.st_mtime != start) {
            nanosleep(&tick, NULL);
            return 0;
        }

        nanosleep(&tick, NULL);
    }

    return -1;
}

/*!
 * @brief Wait until a change to a file can no longer leave its ctime as it
 *        is, as afpd's listings judge it
 *
 * @param[in] path  the file
 *
 * @returns 0, or -1 if the stat fails or five seconds pass
 */
int settle(const char *path)
{
    const struct timespec tick = { .tv_sec = 0, .tv_nsec = 10 * 1000 * 1000 };
    const time_t deadline = time(NULL) + 5;
    struct timespec now;
    struct stat st;

    while (time(NULL) < deadline && stat(path, &st) == 0
            && clock_gettime(CLOCK_REALTIME, &now) == 0) {
        const struct timespec ctime = atalk_stat_ctime_timespec(&st);

        if (!enumerate_ctime_recent(&ctime, &now)) {
            return 0;
        }

        nanosleep(&tick, NULL);
    }

    return -1;
}

/*!
 * @brief Have the session's cache hints written to a fresh pipe
 *
 * @param[in,out] obj  the test session
 * @param[out]    fds  the pipe, for hint_came() and hints_end()
 * @returns 0, or -1 when no pipe can be made
 */
int hints_begin(AFPObj *obj, int fds[2])
{
    if (pipe(fds) != 0) {
        return -1;
    }

    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    obj->ipc_fd = fds[1];
    return 0;
}

/*!
 * @brief Whether the hints written to a pipe since its last read hold one
 *        of an event under a CNID
 *
 * @param[in] fd     the pipe's read end, non-blocking
 * @param[in] event  the CACHE_HINT_* event
 * @param[in] cnid   the CNID, CNID_INVALID for any
 * @returns 1 when such a hint came, else 0
 */
int hint_came(int fd, uint8_t event, cnid_t cnid)
{
    struct ipc_cache_hint_payload hint;
    char msg[IPC_HEADERLEN + sizeof(hint)];
    int found = 0;

    while (read(fd, msg, sizeof(msg)) == (ssize_t)sizeof(msg)) {
        memcpy(&hint, msg + IPC_HEADERLEN, sizeof(hint));

        if (hint.event == event
                && (cnid == CNID_INVALID || hint.cnid == cnid)) {
            found = 1;
        }
    }

    return found;
}

/*!
 * @brief Stop writing the session's hints to the pipe and close it
 *
 * @param[in,out] obj  the test session
 * @param[in]     fds  the pipe from hints_begin()
 */
void hints_end(AFPObj *obj, const int fds[2])
{
    obj->ipc_fd = -1;
    close(fds[0]);
    close(fds[1]);
}

/*!
 * @brief Build the request FPSetDirParms, FPSetFileParms and FPSetACL
 *        share: pad, volume, directory, bitmap, path, then len bytes of
 *        parameters from an even address
 *
 * @returns the request's length
 */
static int params_request(char *buf, uint16_t vid, cnid_t did,
                          const char *name, uint16_t bitmap,
                          const void *params, size_t len)
{
    char *p = buf;
    int reqlen = 0;
    ADD(p, reqlen, 2);
    PUSHVAL(p, uint16_t, vid, reqlen);
    PUSHVAL(p, cnid_t, did, reqlen);
    PUSHVAL(p, uint16_t, htons(bitmap), reqlen);
    reqlen += push_path(&p, name);
    pad_even(&p, &reqlen);

    if (len > 0) {
        PUSHBUF(p, params, len, reqlen);
    }

    return reqlen;
}

/*!
 * @brief FPSetDirParms of name under did: bitmap, then len bytes of
 *        parameters
 */
int setdirparms(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
                uint16_t bitmap, const void *params, size_t len)
{
    static char buf[256] = { 0 };
    int reqlen = params_request(buf, vid, did, name, bitmap, params, len);
    return afp_setdirparams(obj, buf, reqlen, rbuf, &rbuflen);
}

/*!
 * @brief FPSetFileParms of name under did: bitmap, then len bytes of
 *        parameters
 *
 * @returns the call's AFP result
 */
int setfileparms(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
                 uint16_t bitmap, const void *params, size_t len)
{
    static char buf[512] = { 0 };
    int reqlen = params_request(buf, vid, did, name, bitmap, params, len);
    return afp_setfilparams(obj, buf, reqlen, rbuf, &rbuflen);
}

/*!
 * @brief The header of a ._ file as macOS writes it, into buf of at least
 *        ADEDOFF_FINDERI_OSX bytes: a resource fork entry of rlen bytes at
 *        roff and a FinderInfo entry of filen bytes at its canonical offset,
 *        the rest of buf zero
 *
 * @returns the length of a file that holds the fork, roff + rlen
 */
size_t osx_sidecar(uint8_t *buf, size_t size, uint32_t roff, uint32_t rlen,
                   uint32_t filen)
{
    const uint32_t entry[] = {
        ADEID_RFORK, roff, rlen,
        ADEID_FINDERI, ADEDOFF_FINDERI_OSX, filen,
    };
    memset(buf, 0, size);
    pack_appledouble(buf, entry, 2);
    return (size_t)roff + rlen;
}

/*!
 * @brief FPGetExtAttr of attr on name under did, the reply into reply
 */
int getextattr(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
               const char *attr, uint32_t maxreply, char *reply,
               size_t *replylen)
{
    static char buf[1024] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    /* bitmap, offset (always 0), reqcount (always -1), maxreply */
    PUSHVAL(p, uint16_t, 0, len);
    PUSHVAL(p, int64_t, 0, len);
    PUSHVAL(p, int64_t, -1, len);
    PUSHVAL(p, uint32_t, htonl(maxreply), len);
    len += push_path(&p, name);
    len += push_eaname(&p, attr);
    return afp_getextattr(obj, buf, len, reply, replylen);
}

/*!
 * @brief FPSetExtAttr of attr on name under did to len bytes of value,
 *        up to MAX_EA_SIZE
 */
int setextattr(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
               const char *attr, const char *value, uint32_t len)
{
    static char buf[8192] = { 0 };
    char *p = buf;
    int reqlen = 0;
    ADD(p, reqlen, 2);
    PUSHVAL(p, uint16_t, vid, reqlen);
    PUSHVAL(p, cnid_t, did, reqlen);
    /* bitmap, offset (always 0) */
    PUSHVAL(p, uint16_t, 0, reqlen);
    PUSHVAL(p, int64_t, 0, reqlen);
    reqlen += push_path(&p, name);
    reqlen += push_eaname(&p, attr);
    PUSHVAL(p, uint32_t, htonl(len), reqlen);

    if (len > sizeof(buf) - (size_t)reqlen) {
        return AFPERR_PARAM;
    }

    PUSHBUF(p, value, len, reqlen);
    return afp_setextattr(obj, buf, reqlen, rbuf, &rbuflen);
}

/*!
 * @brief FPRemoveExtAttr of attr on name under did
 */
int remextattr(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
               const char *attr)
{
    static char buf[1024] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    /* bitmap */
    PUSHVAL(p, uint16_t, 0, len);
    len += push_path(&p, name);
    len += push_eaname(&p, attr);
    return afp_remextattr(obj, buf, len, rbuf, &rbuflen);
}

/*!
 * @brief FPExchangeFiles of name1 under sid with name2 under did
 */
int exchangefiles(AFPObj *obj, uint16_t vid, cnid_t sid, cnid_t did,
                  const char *name1, const char *name2)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    /* command byte, then a pad byte */
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, sid, len);
    PUSHVAL(p, cnid_t, did, len);
    len += push_path(&p, name1);
    len += push_path(&p, name2);
    return afp_exchangefiles(obj, buf, len, rbuf, &rbuflen);
}

/*!
 * @brief FPSetACL on name under did: bitmap, then len bytes of UUIDs and
 *        ACL
 *
 * @returns the AFP result, or -1 in a build without ACLs
 */
int setacl(AFPObj *obj _U_, uint16_t vid _U_, cnid_t did _U_,
           const char *name _U_, uint16_t bitmap _U_, const void *body _U_,
           size_t len _U_)
{
#ifdef HAVE_ACLS
    static char buf[256] = { 0 };
    int reqlen = params_request(buf, vid, did, name, bitmap, body, len);
    return afp_setacl(obj, buf, reqlen, rbuf, &rbuflen);
#else
    return -1;
#endif
}

/*!
 * @brief FPAddAPPL, or FPRmvAPPL with remove, of name in did, creator "test"
 *
 * @returns the AFP result
 */
int applcall(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
             bool remove)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    PUSHBUF(p, "test", 4, len);

    if (!remove) {
        /* the application tag */
        PUSHVAL(p, uint32_t, 0, len);
    }

    len += push_path(&p, name);
    return remove ? afp_rmvappl(obj, buf, len, rbuf, &rbuflen)
           : afp_addappl(obj, buf, len, rbuf, &rbuflen);
}

/*!
 * @brief FPGetACL on name under did, for the parts bitmap selects
 *
 * @returns the AFP result, or -1 in a build without ACLs
 */
int getacl(AFPObj *obj _U_, uint16_t vid _U_, cnid_t did _U_,
           const char *name _U_, uint16_t bitmap _U_)
{
#ifdef HAVE_ACLS
    static char buf[256] = { 0 };
    char *p = buf;
    int reqlen = 0;
    ADD(p, reqlen, 2);
    PUSHVAL(p, uint16_t, vid, reqlen);
    PUSHVAL(p, cnid_t, did, reqlen);
    PUSHVAL(p, uint16_t, htons(bitmap), reqlen);
    /* MaxReplySize */
    ADD(p, reqlen, 4);
    reqlen += push_path(&p, name);
    return afp_getacl(obj, buf, reqlen, rbuf, &rbuflen);
#else
    return -1;
#endif
}

/*!
 * @brief FPFlush of the forks open on volume vid
 */
int flushvol(AFPObj *obj, uint16_t vid)
{
    static char buf[4] = { 0 };
    memcpy(buf + 2, &vid, sizeof(vid));
    return afp_flush(obj, buf, sizeof(buf), rbuf, &rbuflen);
}

/*!
 * @brief FPSetForkParms setting the length of refnum's fork, its data or
 *        resource fork as opened
 */
int setforkparams(AFPObj *obj, uint16_t refnum, uint32_t len)
{
    static char buf[10] = { 0 };
    const struct ofork *of = of_find(refnum);
    uint16_t bitmap = (of && (of->of_flags & AFPFORK_RSRC))
                      ? htons(1 << FILPBIT_RFLEN) : htons(1 << FILPBIT_DFLEN);
    uint32_t len_be = htonl(len);
    memcpy(buf + 2, &refnum, sizeof(refnum));
    memcpy(buf + 4, &bitmap, sizeof(bitmap));
    memcpy(buf + 6, &len_be, sizeof(len_be));
    return afp_setforkparams(obj, buf, sizeof(buf), rbuf, &rbuflen);
}

/*! @brief FPGetForkParms of refnum for the bitmap, the reply in rbuf */
int getforkparams(AFPObj *obj, uint16_t refnum, uint16_t bitmap)
{
    static char buf[6] = { 0 };
    uint16_t bitmap_be = htons(bitmap);
    memcpy(buf + 2, &refnum, sizeof(refnum));
    memcpy(buf + 4, &bitmap_be, sizeof(bitmap_be));
    rbuflen = sizeof(rbuf);
    return afp_getforkparams(obj, buf, sizeof(buf), rbuf, &rbuflen);
}

/*! @brief FPGetVolParms of vid for the bitmap, the reply in rbuf */
int getvolparams(AFPObj *obj, uint16_t vid, uint16_t bitmap)
{
    static char buf[6] = { 0 };
    uint16_t bitmap_be = htons(bitmap);
    memcpy(buf + 2, &vid, sizeof(vid));
    memcpy(buf + 4, &bitmap_be, sizeof(bitmap_be));
    rbuflen = sizeof(rbuf);
    return afp_getvolparams(obj, buf, sizeof(buf), rbuf, &rbuflen);
}

/*!
 * @brief FPListExtAttrs of name under did, the reply into reply
 */
int listextattr(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
                uint32_t maxreply, char *reply, size_t *replylen)
{
    return listextattr_bitmap(obj, vid, did, name, 0, maxreply, reply,
                              replylen);
}

/*!
 * @brief listextattr() with a request bitmap, kXAttrNoFollow for a symbolic
 *        link's own EAs
 */
int listextattr_bitmap(AFPObj *obj, uint16_t vid, cnid_t did, const char *name,
                       uint16_t bitmap, uint32_t maxreply, char *reply,
                       size_t *replylen)
{
    static char buf[1024] = { 0 };
    char *p = buf;
    int len = 0;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    /* bitmap, reqcount, startindex, maxreply */
    PUSHVAL(p, uint16_t, htons(bitmap), len);
    PUSHVAL(p, uint16_t, 0, len);
    PUSHVAL(p, uint32_t, 0, len);
    PUSHVAL(p, uint32_t, htonl(maxreply), len);
    len += push_path(&p, name);
    return afp_listextattr(obj, buf, len, reply, replylen);
}

/*!
 * @brief Copy a reply's Pascal long name into a C string
 *
 * @param[out] dst   MACFILELEN + 1 bytes
 * @param[in]  pstr  the long name, its length byte first
 * @returns 0, -1 for a name longer than a long name
 */
static int copy_lname(char *dst, const unsigned char *pstr)
{
    if (pstr[0] > MACFILELEN) {
        return -1;
    }

    memcpy(dst, pstr + 1, pstr[0]);
    dst[pstr[0]] = '\0';
    return 0;
}

/*!
 * @brief A folder listing's long and UTF-8 names from an index, from
 *        FPEnumerateExt2
 *
 * @param[in]  obj     session
 * @param[in]  vid     volume
 * @param[in]  did     directory to list
 * @param[in]  sindex  the start index, from 1
 * @param[out] lnames  the long names, in reply order
 * @param[out] unames  the UTF-8 names, in reply order
 * @param[in]  max     capacity of both, and the count requested
 * @returns the number of entries, -1 when the request fails or a name does
 *          not fit
 */
int enumerate_names_from(AFPObj *obj, uint16_t vid, cnid_t did,
                         uint32_t sindex, char lnames[][MACFILELEN + 1],
                         char unames[][UTF8FILELEN_EARLY + 1], uint16_t max)
{
    const char *rec = rbuf + 6;
    uint16_t count;
    uint16_t reclen;
    uint16_t off;
    uint16_t len;
    int n;

    /* both bitmaps ask for the same bits, so file and folder records hold
     * the same fields */
    if (enumerate_range(obj, vid, did,
                        (1 << FILPBIT_LNAME) | (1 << FILPBIT_PDINFO),
                        (1 << DIRPBIT_LNAME) | (1 << DIRPBIT_PDINFO), sindex,
                        max) != AFP_OK) {
        return -1;
    }

    /* both bitmaps and the count, then records: a length, the kind byte, a
     * pad, and the parameters, which lead with the offsets of the long
     * name's Pascal string and of the UTF-8 name, an encoding hint and a
     * two-byte length before its bytes */
    memcpy(&count, rbuf + 4, sizeof(count));
    count = ntohs(count);

    for (n = 0; n < count && n < max; n++) {
        const unsigned char *params = (const unsigned char *)rec + 4;
        const unsigned char *utf8;
        memcpy(&reclen, rec, sizeof(reclen));
        memcpy(&off, params, sizeof(off));

        if (copy_lname(lnames[n], params + ntohs(off)) != 0) {
            return -1;
        }

        memcpy(&off, params + 2, sizeof(off));
        utf8 = params + ntohs(off) + 4;
        memcpy(&len, utf8, sizeof(len));
        len = ntohs(len);

        if (len > UTF8FILELEN_EARLY) {
            return -1;
        }

        memcpy(unames[n], utf8 + 2, len);
        unames[n][len] = '\0';
        rec += ntohs(reclen);
    }

    return n;
}

/*!
 * @brief A folder listing's long and UTF-8 names, from FPEnumerateExt2
 *
 * @param[in]  obj     session
 * @param[in]  vid     volume
 * @param[in]  did     directory to list
 * @param[out] lnames  the long names, in reply order
 * @param[out] unames  the UTF-8 names, in reply order
 * @param[in]  max     capacity of both, and the count requested
 * @returns the number of entries, -1 when the request fails or a name does
 *          not fit
 */
int enumerate_names(AFPObj *obj, uint16_t vid, cnid_t did,
                    char lnames[][MACFILELEN + 1],
                    char unames[][UTF8FILELEN_EARLY + 1], uint16_t max)
{
    return enumerate_names_from(obj, vid, did, 1, lnames, unames, max);
}

/*!
 * @brief A folder listing's long names, from FPEnumerate as AFP 2 sends it
 *
 * @param[in]  obj     session
 * @param[in]  vid     volume
 * @param[in]  did     directory to list
 * @param[out] lnames  the long names, in reply order
 * @param[in]  max     capacity of lnames, and the count requested
 * @returns the number of entries, -1 when the request fails or a name does
 *          not fit
 */
int enumerate_lnames(AFPObj *obj, uint16_t vid, cnid_t did,
                     char lnames[][MACFILELEN + 1], uint16_t max)
{
    static char buf[256] = { 0 };
    const unsigned char *rec = (const unsigned char *)rbuf + 6;
    char *p = buf;
    int len = 0;
    uint16_t count;
    int n;
    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    PUSHVAL(p, cnid_t, did, len);
    PUSHVAL(p, uint16_t, htons(1 << FILPBIT_LNAME), len);
    PUSHVAL(p, uint16_t, htons(1 << DIRPBIT_LNAME), len);
    PUSHVAL(p, uint16_t, htons(max), len);
    PUSHVAL(p, uint16_t, htons(1), len);
    PUSHVAL(p, uint16_t, htons(UINT16_MAX), len);
    PUSHVAL(p, uint8_t, 2, len); /* path type */
    PUSHVAL(p, uint8_t, 0, len);
    rbuflen = rbufsize;

    if (afp_enumerate(obj, buf, len, rbuf, &rbuflen) != AFP_OK) {
        return -1;
    }

    /* both bitmaps and the count, then records: a length byte, the kind
     * byte, and the parameters, which lead with the offset of the long
     * name's Pascal string */
    memcpy(&count, rbuf + 4, sizeof(count));
    count = ntohs(count);

    for (n = 0; n < count && n < max; n++) {
        const unsigned char *params = rec + 2;
        uint16_t off;
        memcpy(&off, params, sizeof(off));

        if (copy_lname(lnames[n], params + ntohs(off)) != 0) {
            return -1;
        }

        rec += rec[0];
    }

    return n;
}

/*!
 * @brief The long name FPGetFileDirParms gives a file or folder
 *
 * @param[in]  obj    session
 * @param[in]  vid    volume
 * @param[in]  did    the parent folder
 * @param[in]  name   the object, "" for the folder did itself
 * @param[out] lname  the long name
 * @returns AFP_OK, the request's error, or AFPERR_PARAM for a name longer
 *          than a long name
 */
int getfiledirparms_lname(AFPObj *obj, uint16_t vid, cnid_t did,
                          const char *name, char lname[MACFILELEN + 1])
{
    uint16_t off;
    int ret = getfiledirparms_bitmap(obj, vid, did, name, 1 << FILPBIT_LNAME,
                                     1 << DIRPBIT_LNAME);

    if (ret != AFP_OK) {
        return ret;
    }

    /* both bitmaps, the kind byte and a pad, then the offset of the long
     * name's Pascal string */
    memcpy(&off, rbuf + 6, sizeof(off));

    if (copy_lname(lname, (const unsigned char *)rbuf + 6 + ntohs(off)) != 0) {
        return AFPERR_PARAM;
    }

    return AFP_OK;
}

/*!
 * @brief Create an empty file behind the server's back
 *
 * @param[in] path  the file
 * @returns 0, or -1 when the file exists or cannot be made, or when its stat
 *          or close fails, which leaves the file
 */
int create_disk_file(const char *path)
{
    struct stat st;
    return create_disk_file_stat(path, &st);
}

/*!
 * @brief Create an empty file behind the server's back and fstat() it
 *
 * @param[in]  path  the file
 * @param[out] st    the file's stat
 * @returns 0, or -1 when the file exists or cannot be made, or when its stat
 *          or close fails, which leaves the file
 */
int create_disk_file_stat(const char *path, struct stat *st)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
    int ret;

    if (fd == -1) {
        return -1;
    }

    ret = fstat(fd, st);

    if (close(fd) != 0) {
        ret = -1;
    }

    return ret;
}

/*!
 * @brief One FPCatSearchExt request over the volume at a catalog position
 *
 * @param[in]     obj         session
 * @param[in]     vid         volume
 * @param[in]     reqmatches  matches the reply holds at most
 * @param[in]     fbitmap     the files' bitmap
 * @param[in]     dbitmap     the folders' bitmap, 0 for files only
 * @param[in]     rbitmap     criteria, FILPBIT_* bits
 * @param[in]     spec1       first specification record
 * @param[in]     spec2       second specification record
 * @param[in]     speclen     length of each record, at most 64 bytes
 * @param[in,out] pos         catalog position, all zero for a new search
 * @param[out]    nrecs       matches in the reply, 0 for a rejected request
 * @returns the AFP result, or AFPERR_PARAM for a longer record
 */
int catsearch_ext_at(AFPObj *obj, uint16_t vid, uint32_t reqmatches,
                     uint16_t fbitmap, uint16_t dbitmap, uint32_t rbitmap,
                     const void *spec1, const void *spec2, uint16_t speclen,
                     unsigned char pos[16], uint32_t *nrecs)
{
    static char buf[256] = { 0 };
    char *p = buf;
    int len = 0;
    int ret;
    *nrecs = 0;

    if (speclen > 64) {
        return AFPERR_PARAM;
    }

    ADD(p, len, 2);
    PUSHVAL(p, uint16_t, vid, len);
    /* the match limit and no reserved bits */
    PUSHVAL(p, uint32_t, htonl(reqmatches), len);
    PUSHVAL(p, uint32_t, 0, len);
    PUSHBUF(p, pos, 16, len);
    PUSHVAL(p, uint16_t, htons(fbitmap), len);
    PUSHVAL(p, uint16_t, htons(dbitmap), len);
    PUSHVAL(p, uint32_t, htonl(rbitmap), len);
    PUSHVAL(p, uint16_t, htons(speclen), len);
    PUSHBUF(p, spec1, speclen, len);
    PUSHVAL(p, uint16_t, htons(speclen), len);
    PUSHBUF(p, spec2, speclen, len);
    rbuflen = 0;
    ret = afp_catsearch_ext(obj, buf, len, rbuf, &rbuflen);

    if (ret != AFP_OK && ret != AFPERR_EOF) {
        return ret;
    }

    /* the position, the two bitmaps and the count, then the records */
    memcpy(pos, rbuf, 16);
    memcpy(nrecs, rbuf + 20, sizeof(*nrecs));
    *nrecs = ntohl(*nrecs);
    return ret;
}

/*!
 * @brief FPCatSearchExt over the volume for files, and for folders by their
 *        bitmap, long names requested
 *
 * @param[in]  obj      session
 * @param[in]  vid      volume
 * @param[in]  dbitmap  the folders' bitmap, 0 for files only
 * @param[in]  rbitmap  criteria, FILPBIT_* bits
 * @param[in]  spec1    first specification record
 * @param[in]  spec2    second specification record
 * @param[in]  speclen  length of each record, at most 64 bytes
 * @param[out] nrecs    matches in the reply, 0 for a rejected request
 * @param[out] lname    long name of the first match, empty without one
 * @returns the AFP result, or AFPERR_PARAM for a longer record or a reply
 *          name longer than a long name
 */
int catsearch_ext(AFPObj *obj, uint16_t vid, uint16_t dbitmap,
                  uint32_t rbitmap, const void *spec1, const void *spec2,
                  uint16_t speclen, uint32_t *nrecs,
                  char lname[MACFILELEN + 1])
{
    unsigned char pos[16] = { 0 };
    uint16_t off;
    int ret = catsearch_ext_at(obj, vid, 10, 1 << FILPBIT_LNAME, dbitmap,
                               rbitmap, spec1, spec2, speclen, pos, nrecs);
    *lname = '\0';

    /* a record is a length, the kind byte, a pad, and the parameters, which
     * lead with the offset of the name's Pascal string */
    if (*nrecs > 0) {
        const unsigned char *params = (const unsigned char *)rbuf + 28;
        memcpy(&off, params, sizeof(off));

        if (copy_lname(lname, params + ntohs(off)) != 0) {
            return AFPERR_PARAM;
        }
    }

    return ret;
}

/*!
 * @brief Collect the distinct file IDs of an FPCatSearchExt search to its end
 *
 * @param[in]  obj         session
 * @param[in]  vid         volume
 * @param[in]  reqmatches  matches a reply holds at most
 * @param[in]  rbitmap     criteria, FILPBIT_* bits
 * @param[in]  spec1       first specification record
 * @param[in]  spec2       second specification record
 * @param[in]  speclen     length of each record, at most 64 bytes
 * @param[out] ids         receives the file IDs
 * @param[in]  max         room in ids
 * @param[out] nids        distinct file IDs, max at most
 * @param[out] nrecs       records of all the replies
 * @param[out] walked      paused replies of a volume walk: 0 in the
 *                         position's second word, where a database search
 *                         puts its number
 * @returns AFPERR_EOF at the end of the search, AFPERR_MISC for one not done
 *          in 4 * max + 17 replies, or the result that stopped it
 */
int catsearch_ext_ids(AFPObj *obj, uint16_t vid, uint32_t reqmatches,
                      uint32_t rbitmap, const void *spec1, const void *spec2,
                      uint16_t speclen, cnid_t *ids, uint32_t max,
                      uint32_t *nids, uint32_t *nrecs, uint32_t *walked)
{
    unsigned char pos[16] = { 0 };
    uint32_t replies = 0;
    uint32_t search;
    uint32_t got;
    int ret;
    *nids = 0;
    *nrecs = 0;
    *walked = 0;

    do {
        /* a record is its size, the kind byte, a pad, and the file ID */
        const unsigned char *rec = (const unsigned char *)rbuf + 24;

        if (replies++ > 4 * max + 16) {
            return AFPERR_MISC;
        }

        ret = catsearch_ext_at(obj, vid, reqmatches, 1 << FILPBIT_FNUM, 0,
                               rbitmap, spec1, spec2, speclen, pos, &got);
        *nrecs += got;
        memcpy(&search, pos + 4, sizeof(search));

        if (ret == AFP_OK && search == 0) {
            (*walked)++;
        }

        for (uint32_t k = 0; k < got; k++) {
            uint16_t size;
            cnid_t id;
            uint32_t j = 0;
            memcpy(&size, rec, sizeof(size));
            memcpy(&id, rec + 4, sizeof(id));
            rec += 4 + ntohs(size);

            while (j < *nids && ids[j] != id) {
                j++;
            }

            if (j == *nids && *nids < max) {
                ids[(*nids)++] = id;
            }
        }
    } while (ret == AFP_OK);

    return ret;
}

/*!
 * @brief FPCatSearchExt over the volume for a name, from a catalog position
 *
 * @param[in]     obj         session
 * @param[in]     vid         volume
 * @param[in]     reqmatches  matches the reply may carry, 1 to 8
 * @param[in,out] pos         the catalog position, all zero for a new
 *                            search; the reply's on return
 * @param[in]     name        the files' name, at most 32 bytes
 * @param[out]    nrecs       matches in the reply, 0 for a rejected request
 * @param[out]    pdid        the matches' parent DIDs, room for reqmatches
 * @returns the AFP result, or AFPERR_PARAM for a longer name or a match
 *          count outside 1 to 8
 */
int catsearch_from(AFPObj *obj, uint16_t vid, uint32_t reqmatches,
                   unsigned char pos[16], const char *name, uint32_t *nrecs,
                   cnid_t *pdid)
{
    /* the UTF-8 name's offset past the record's fixed part, then an
     * encoding hint, the name's length and its bytes */
    unsigned char spec[12 + 32] = { 0, 6 };
    const size_t namelen = strnlen(name, 33);
    const unsigned char *rec = (const unsigned char *)rbuf + 24;
    uint16_t size;
    int ret;
    *nrecs = 0;

    if (namelen > 32 || reqmatches == 0 || reqmatches > 8) {
        return AFPERR_PARAM;
    }

    spec[11] = (unsigned char)namelen;
    memcpy(spec + 12, name, namelen);
    ret = catsearch_ext_at(obj, vid, reqmatches, 1 << FILPBIT_PDID, 0,
                           1U << FILPBIT_PDINFO, spec, spec,
                           (uint16_t)(12 + namelen), pos, nrecs);

    if (ret != AFP_OK && ret != AFPERR_EOF) {
        return ret;
    }

    /* a record is a length, the kind byte, a pad, and the parent's DID */
    for (uint32_t i = 0; i < *nrecs && i < reqmatches; i++) {
        memcpy(&size, rec, sizeof(size));
        memcpy(&pdid[i], rec + 4, sizeof(pdid[i]));
        rec += 4 + ntohs(size);
    }

    return ret;
}

/*!
 * @brief Pack an AppleDouble header into buf: the magic, version 2, a zero
 *        filler and n entries of an id, an offset and a length each
 *
 * @param[out] buf    a zeroed buffer of AD_HEADER_LEN + 12 * n bytes or more
 * @param[in]  entry  the n entries, three words each
 * @param[in]  n      the entry count
 */
void pack_appledouble(uint8_t *buf, const uint32_t *entry, uint16_t n)
{
    const uint16_t count = htons(n);
    uint32_t be = htonl(AD_MAGIC);
    memcpy(buf, &be, sizeof(be));
    be = htonl(AD_VERSION2);
    memcpy(buf + ADEDLEN_MAGIC, &be, sizeof(be));
    memcpy(buf + AD_HEADER_LEN - ADEDLEN_NENTRIES, &count, sizeof(count));

    for (size_t i = 0; i < 3 * (size_t)n; i++) {
        be = htonl(entry[i]);
        memcpy(buf + AD_HEADER_LEN + 4 * i, &be, sizeof(be));
    }
}

/*!
 * @brief Write a file's whole content behind the server's back, creating or
 *        truncating it
 *
 * @param[in] path  the file
 * @param[in] data  the content
 * @param[in] len   its length
 * @returns 0, -1 when the open or the write failed
 */
int write_disk_file(const char *path, const void *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    ssize_t written;

    if (fd < 0) {
        return -1;
    }

    written = write(fd, data, len);
    close(fd);
    return written == (ssize_t)len ? 0 : -1;
}

/*!
 * @brief Whether a file's content starts with the len bytes of want, read
 *        behind the server's back
 *
 * @param[in] path  the file
 * @param[in] want  the bytes
 * @param[in] len   their count, at most 64
 * @returns 1 when it does, 0 otherwise
 */
int disk_file_is(const char *path, const void *want, size_t len)
{
    char buf[64];
    ssize_t n;
    int fd;

    if (len > sizeof(buf) || (fd = open(path, O_RDONLY)) < 0) {
        return 0;
    }

    n = read(fd, buf, len);
    close(fd);
    return n == (ssize_t)len && memcmp(buf, want, len) == 0;
}

/*!
 * @brief A SIGALRM handler that does nothing: the signal alone ends a wait
 *
 * @param[in] sig  the signal, unused
 */
void alarm_wakes(int sig _U_)
{
    /* the signal's arrival alone ends the wait */
}

/*!
 * @brief Retire a name's dircache entry, as another session's cache hint would
 *
 * @param[in] vol   volume
 * @param[in] did   the entry's folder
 * @param[in] name  the entry's unix name
 */
void drop_entry(const struct vol *vol, cnid_t did, char *name)
{
    const struct dir *parent = dirlookup(vol, did);
    struct dir *entry;

    if (parent != NULL
            && (entry = dircache_search_by_name(vol, parent, name,
                                                strlen(name))) != NULL) {
        dir_remove(vol, entry, 0);
    }

    dir_free_invalid_q();
}

/*!
 * @brief Act as uid in the process and the session, as a login sets both
 *
 * @param[in,out] obj  the test session
 * @param[in]     uid  the effective uid, 0 to act as root again
 * @returns 0, or -1 when seteuid() fails
 */
int act_as(AFPObj *obj, uid_t uid)
{
    if (seteuid(uid) != 0) {
        return -1;
    }

    obj->euid = uid;
    return 0;
}

/*!
 * @brief The parameter block of the last reply a helper kept: the bytes
 *        past the reply's head, which the REPLY_* constants give
 *
 * @param[in]  head  the head's length
 * @param[out] len   the block's length, 0 for a reply no longer than the
 *                   head
 * @returns the block
 */
const char *reply_params(size_t head, size_t *len)
{
    *len = rbuflen > head ? rbuflen - head : 0;
    return rbuf + head;
}
