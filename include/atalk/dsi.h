/*
 * Copyright (C) 1997 Adrian Sun (asun@cobalt.com)
 *
 * Permission to use, copy, modify, and distribute this software and
 * its documentation for any purpose and without fee is hereby granted,
 * provided that the above copyright notice appears in all copies and
 * that both that copyright notice and this permission notice appear
 * in supporting documentation. This software is supplied as is
 * without expressed or implied warranties of any kind.
 */

/*!
 * @file
 * @brief Data Stream Interface packet types, session state and I/O operations
 */

#ifndef _ATALK_DSI_H
#define _ATALK_DSI_H

#include <sys/types.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>

#include <atalk/afp.h>
#include <atalk/globals.h>
#include <atalk/server_child.h>

#define DSI_BLOCKSIZ 16
struct dsi_block {
    uint8_t dsi_flags;       /*!< packet type: request or reply */
    uint8_t dsi_command;     /*!< command */
    uint16_t dsi_requestID;  /*!< request ID */
    union {
        uint32_t dsi_code;   /*!< error code */
        uint32_t dsi_doff;   /*!< write data offset within the payload */
    } dsi_data;
    uint32_t dsi_len;        /*!< payload length, excluding the DSI header */
    uint32_t dsi_reserved;   /*!< reserved field */
};

#define DSI_DATASIZ       65536

/* child and parent processes might interpret a couple of these
 * differently. */
typedef struct DSI {
    struct DSI *next;             /*!< multiple listening addresses */
    AFPObj   *AFPobj;
    int      statuslen;
    char     status[1400];
    char     *signature;
    struct dsi_block        header;
    struct sockaddr_storage server, client;
    struct itimerval        timer;
    int      tickle;            /*!< tickle count */
    int      in_write;          /*!< a reply under way or left unfinished */
    int      msg_request;       /*!< pending message to the client */
    int      down_request;      /*!< pending SIGUSR1 down in 5 mn */

    uint32_t attn_quantum, datasize, server_quantum;
    uint16_t serverID, clientID;
    uint8_t  *commands; /*!< DSI recieve buffer */
    uint8_t  data[DSI_DATASIZ];    /*!< DSI reply buffer */
    size_t   datalen, cmdlen;
    off_t    read_count, write_count;
    uint32_t flags;             /*!< DSI flags like DSI_SLEEPING, DSI_DISCONNECTED */
    int      socket;            /*!< AFP session socket */
    int      serversock;        /*!< listening socket */
    int      splice_pipe[2];    /*!< recvfile pipe, opened on first use */
    int      splice_size;       /*!< recvfile round size, 0 once declined */
    /*! points at the flag that ends a wait on the client once set, or NULL */
    volatile sig_atomic_t *stop_wait;
    /*! points at the flag set once the session is to end, or NULL */
    volatile sig_atomic_t *ending;

    /* DSI readahead buffer used for buffered reads in dsi_peek */
    size_t   dsireadbuf;        /*!< size of the DSI readahead buffer used in dsi_peek() */
    char     *buffer;           /*!< buffer start */
    char     *start;            /*!< current buffer head */
    char     *eof;              /*!< end of currently used buffer */
    char     *end;

#ifdef USE_ZEROCONF
    char *zeroconfname;      /*!< server name as UTF8 maxlen MAXINSTANCENAMELEN */
    int zeroconf_registered;
#endif

    /* protocol specific open/close */
    pid_t (*proto_open)(struct DSI *);
    void (*proto_close)(struct DSI *);
} DSI;

/* DSI flags */
#define DSIFL_REQUEST    0x00
#define DSIFL_REPLY      0x01
#define DSIFL_MAX        0x01

/* DSI session options */
#define DSIOPT_SERVQUANT 0x00   /*!< server request quantum */
#define DSIOPT_ATTNQUANT 0x01   /*!< attention quantum */
#define DSIOPT_REPLCSIZE 0x02   /*!< AFP replaycache size supported by the server (that's us) */

/* DSI Commands */
#define DSIFUNC_CLOSE   1       /*!< DSICloseSession */
#define DSIFUNC_CMD     2       /*!< DSICommand */
#define DSIFUNC_STAT    3       /*!< DSIGetStatus */
#define DSIFUNC_OPEN    4       /*!< DSIOpenSession */
#define DSIFUNC_TICKLE  5       /*!< DSITickle */
#define DSIFUNC_WRITE   6       /*!< DSIWrite */
#define DSIFUNC_ATTN    8       /*!< DSIAttention */
#define DSIFUNC_MAX     8       /*!< largest command */

/* DSI Error codes: most of these aren't used. */
#define DSIERR_OK   0x0000
#define DSIERR_BADVERS  0xfbd6
#define DSIERR_BUFSMALL 0xfbd5
#define DSIERR_NOSESS   0xfbd4
#define DSIERR_NOSERV   0xfbd3
#define DSIERR_PARM 0xfbd2
#define DSIERR_SERVBUSY 0xfbd1
#define DSIERR_SESSCLOS 0xfbd0
#define DSIERR_SIZERR   0xfbcf
#define DSIERR_TOOMANY  0xfbce
#define DSIERR_NOACK    0xfbcd

/* server and client quanta; the server quantum counts write data only */
#define DSI_DEFQUANT        2           /*!< default attention quantum size */
#define DSI_SERVQUANT_MAX   0x10000000  /*!< maximum server quantum (256 MiB) */
#define DSI_SERVQUANT_MIN   32000       /*!< minimum server quantum */
#define DSI_SERVQUANT_DEF   0x100000L   /*!< default server quantum (1 MB) */

/* Write request blocks: FPWrite is 12 bytes, FPWriteExt 20 bytes. */
#define DSI_WROFF_FPWRITE     12
#define DSI_WROFF_FPWRITEEXT  20

/* On-wire overhead of an FPWriteExt frame: DSI header + request block. */
#define DSI_FRAME_OVERHEAD_EXT (DSI_BLOCKSIZ + DSI_WROFF_FPWRITEEXT)

/*! max growth of the session quantum during MSS alignment (256 KiB) */
#define DSI_QUANTUM_GROWTH_MAX (256 * 1024)

/*! default port number */
#define DSI_AFPOVERTCP_PORT 548

/* DSI session State flags */
#define DSI_DATA             (1 << 0) /*!< we have received a DSI command */
#define DSI_RUNNING          (1 << 1) /*!< we have received a AFP command */
#define DSI_SLEEPING         (1 << 2) /*!< we're sleeping after FPZzzzz */
#define DSI_EXTSLEEP         (1 << 3) /*!< we're sleeping after FPZzzzz */
#define DSI_DISCONNECTED     (1 << 4) /*!< we're in diconnected state after a socket error */
#define DSI_DIE              (1 << 5) /*!< SIGUSR1, going down in 5 minutes */
#define DSI_NOREPLY          (1 << 6) /*!< in dsi_write we generate our own replies */
#define DSI_RECONSOCKET      (1 << 7) /*!< we have a new socket from primary reconnect */
#define DSI_RECONINPROG      (1 << 8) /*!< used in the new session in reconnect */
#define DSI_AFP_LOGGED_OUT   (1 << 9) /*!< client called afp_logout, quit on next EOF from socket */

/* basic initialization: dsi_init.c */
extern DSI *dsi_init(AFPObj *obj, const char *hostname, const char *address,
                     const char *port);
extern void dsi_setstatus(DSI *, char *, const size_t);
extern int dsi_tcp_init(DSI *dsi, const char *hostname, const char *address,
                        const char *port);
extern uint32_t dsi_effective_mss(const DSI *);
extern uint32_t dsi_align_quantum(uint32_t configured, uint32_t mss);
extern void dsi_free(DSI *dsi);

/* in dsi_getsess.c */
extern int dsi_getsession(DSI *, server_child_t *, const int, afp_child_t **);
extern void dsi_reserve_spare_fd(void);
extern void dsi_close_spare_fd(void);
extern void dsi_kill(int);


/* DSI Commands: individual files */
extern void dsi_opensession(DSI *);
extern int  dsi_attention(DSI *, AFPUserBytes);
extern int  dsi_cmdreply(DSI *, const int);
extern int dsi_tickle(DSI *);
extern void dsi_getstatus(DSI *);
extern void dsi_close(DSI *);

#define DSI_NOWAIT 1

/* low-level stream commands -- in dsi_stream.c */
extern ssize_t dsi_stream_write(DSI *, void *, const size_t, const int mode);
extern size_t dsi_stream_read(DSI *, void *, const size_t);
extern int dsi_stream_send(DSI *, void *, size_t);
extern int dsi_stream_receive(DSI *);
extern int dsi_disconnect(DSI *dsi);
extern int dsi_wait_input(DSI *dsi);

#ifdef WITH_SENDFILE
extern int dsi_stream_read_file(DSI *, int, off_t off, const size_t len,
                                const int err);
#endif

/* client writes -- dsi_write.c */
extern size_t dsi_writeinit(DSI *, char **);
extern size_t dsi_write(DSI *, void *, const size_t);
extern void   dsi_writeflush(DSI *);
extern void   dsi_writedrain(DSI *);
extern void   dsi_close_pipe(DSI *);
#ifdef WITH_RECVFILE
extern int dsi_write_file(DSI *, int tofd, off_t *offset, bool *nosplice);
#endif
#define dsi_wrtreply(a,b)  dsi_cmdreply(a,b)

/* client reads -- dsi_read.c */
extern ssize_t dsi_readinit(DSI *, void *, const size_t, const size_t,
                            const int);
extern ssize_t dsi_read(DSI *, void *, const size_t);
extern void dsi_readdone(DSI *);

/* some useful macros */
#define dsi_serverID(x)   ((x)->serverID++)
#define dsi_send(x)       do {                              \
        (x)->header.dsi_len = htonl((x)->cmdlen);           \
        dsi_stream_send((x), (x)->commands, (x)->cmdlen);   \
    } while (0)

/*! @brief Fill block with a DSITickle request under the session's next ID */
static inline void dsi_tickle_frame(DSI *dsi, char *block)
{
    uint16_t id = htons(dsi_serverID(dsi));
    memset(block, 0, DSI_BLOCKSIZ);
    block[0] = DSIFL_REQUEST;
    block[1] = DSIFUNC_TICKLE;
    memcpy(block + 2, &id, sizeof(id));
}

#endif /* atalk/dsi.h */
