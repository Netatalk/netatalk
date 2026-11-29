/*
 * Copyright (C) 1997, 1998 Adrian Sun (asun@cobalt.com)
 *
 * Permission to use, copy, modify, and distribute this software and
 * its documentation for any purpose and without fee is hereby granted,
 * provided that the above copyright notice appears in all copies and
 * that both that copyright notice and this permission notice appear
 * in supporting documentation. This software is supplied as is
 * without expressed or implied warranties of any kind.
 *
 * this provides both proto_open() and proto_close() to account for
 * protocol specific initialization and shutdown procedures. all the
 * read/write stuff is done in dsi_stream.c.
 */

/*!
 * @file
 * @brief DSI over TCP: listening, accepting, and session sockets
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <atalk/logger.h>

#ifdef __svr4__
#include <sys/sockio.h>
#endif /* __svr4__ */

#ifdef TCPWRAP
#include <tcpd.h>
int allow_severity = log_info;
int deny_severity = log_warning;
#endif /* TCPWRAP */

#include <atalk/dsi.h>
#include <atalk/compat.h>
#include <atalk/netatalk_conf.h>
#include <atalk/util.h>
#include <atalk/errchk.h>

#define min(a,b)  ((a) < (b) ? (a) : (b))

#ifndef DSI_TCPMAXPEND
#define DSI_TCPMAXPEND      128      /*!< max # of pending connections */
#endif /* DSI_TCPMAXPEND */

#ifndef DSI_TCPTIMEOUT
#define DSI_TCPTIMEOUT      120     /*!< timeout in seconds for connections */
#endif /* ! DSI_TCPTIMEOUT */


/* FIXME/SOCKLEN_T: socklen_t is a unix98 feature. */
#ifndef SOCKLEN_T
#define SOCKLEN_T unsigned int
#endif /* ! SOCKLEN_T */

/*!
 * @brief Close the session socket, the TCP proto_close hook
 *
 * @param[in,out] dsi  DSI session, its socket becomes -1
 */
static void dsi_tcp_close(DSI *dsi)
{
    if (dsi->socket == -1) {
        return;
    }

    close(dsi->socket);
    dsi->socket = -1;
}

/*!
 * @brief End a new session process that missed the deadline for its first DSI
 * request
 *
 * The SIGALRM timer of dsi_tcp_open runs it after 120 seconds, the
 * DSI_TCPTIMEOUT limit.
 *
 * @param[in] sig  unused
 */
static void timeout_handler(int sig _U_)
{
    LOG(log_error, logtype_dsi, "dsi_tcp_open: connection timed out");
    exit(EXITERR_CLNT);
}

/*!
 * @brief Allocate the command buffer and the read-ahead buffer of a session
 *
 * The command buffer holds one server quantum, and the read-ahead buffer
 * holds dsireadbuf quanta. When malloc fails, the process aborts.
 *
 * @param[in,out] dsi  DSI session with its quantum and dsireadbuf settled
 */
static void dsi_init_buffer(DSI *dsi)
{
    if ((dsi->commands = malloc(dsi->server_quantum)) == NULL) {
        LOG(log_error, logtype_dsi, "dsi_init_buffer: OOM");
        AFP_PANIC("OOM in dsi_init_buffer");
    }

    /* dsi_peek() read ahead buffer, default is 12 * 300k = 3,6 MB (Apr 2011) */
    if ((dsi->buffer = malloc(dsi->dsireadbuf * dsi->server_quantum)) == NULL) {
        LOG(log_error, logtype_dsi, "dsi_init_buffer: OOM");
        AFP_PANIC("OOM in dsi_init_buffer");
    }

    dsi->start = dsi->buffer;
    dsi->eof = dsi->buffer;
    dsi->end = dsi->buffer + (dsi->dsireadbuf * dsi->server_quantum);
}

/*!
 * @brief Effective TCP segment payload of the session socket
 *
 * Live values from TCP_INFO or TCP_CONNECTION_INFO already account for the
 * active TCP options. TCP_MAXSEG, the negotiated value, is the fallback.
 *
 * @param[in] dsi  DSI session with a connected socket
 * @returns the segment payload in bytes, or 0 when it is unavailable or outside
 *          512 to 65536
 */
uint32_t dsi_effective_mss(const DSI *dsi)
{
    uint32_t mss = 0;
#if defined(HAVE_TCP_INFO_SND_MSS)
    {
        struct tcp_info info;
        socklen_t len = sizeof(info);

        if (getsockopt(dsi->socket, IPPROTO_TCP, TCP_INFO, &info, &len) == 0
                && len >= sizeof(info)) {
            mss = info.tcpi_snd_mss;
        }
    }
#elif defined(HAVE_TCP_CONNECTION_INFO)
    {
        struct tcp_connection_info info;
        socklen_t len = sizeof(info);

        if (getsockopt(dsi->socket, IPPROTO_TCP, TCP_CONNECTION_INFO,
                       &info, &len) == 0 && len >= sizeof(info)) {
            mss = info.tcpi_maxseg;
        }
    }
#endif
#ifdef TCP_MAXSEG

    if (mss == 0) {
        int maxseg = 0;
        socklen_t len = sizeof(maxseg);

        if (getsockopt(dsi->socket, IPPROTO_TCP, TCP_MAXSEG, &maxseg,
                       &len) == 0 && maxseg > 0) {
            mss = (uint32_t)maxseg;
        }
    }

#endif

    if (mss < 512 || mss > 65536) {
        return 0;
    }

    return mss;
}

/*!
 * @brief Round the configured server quantum up so FPWriteExt frames fill their
 * last TCP segment
 *
 * The result is the smallest 4 KiB multiple at or above configured that fills
 * the last TCP segment well. An FPWriteExt frame is the data plus 36 bytes. A
 * last segment at least 7/8 full counts as filled. Growth stops at
 * DSI_QUANTUM_GROWTH_MAX above configured and at DSI_SERVQUANT_MAX, and the
 * call returns the best fill when no candidate reaches the threshold. Without
 * a usable mss, or when the quantum fits in four segments, the result only
 * rounds up to a page.
 *
 * @param[in] configured  quantum from the configuration, capped at
 *                        DSI_SERVQUANT_MAX
 * @param[in] mss         TCP segment payload from dsi_effective_mss, or 0
 * @returns the rounded quantum, never below the capped configured value
 */
uint32_t dsi_align_quantum(uint32_t configured, uint32_t mss)
{
    uint32_t d;
    uint32_t limit;
    uint32_t best;
    uint32_t best_fill = 0;

    if (configured > DSI_SERVQUANT_MAX) {
        configured = DSI_SERVQUANT_MAX;
    }

    d = (configured + 4095) & ~(uint32_t)4095;

    if (mss == 0 || (uint64_t)mss * 4 >= d) {
        /* No usable MSS or shaping won't pay off: page-align up only. */
        return d;
    }

    best = d;
    limit = (configured < DSI_SERVQUANT_MAX - DSI_QUANTUM_GROWTH_MAX)
            ? configured + DSI_QUANTUM_GROWTH_MAX : DSI_SERVQUANT_MAX;

    for (; d <= limit; d += 4096) {
        uint32_t r = (d + DSI_FRAME_OVERHEAD_EXT) % mss;
        uint32_t fill = r ? r : mss;

        if (fill >= mss - mss / 8) {
            return d;
        }

        if (fill > best_fill) {
            best_fill = fill;
            best = d;
        }
    }

    return best;
}

/*!
 * @brief Release the listener resources of the master afpd and close the server
 * socket
 *
 * @param[in,out] dsi  DSI listener, its socket and buffers become invalid
 */
void dsi_free(DSI *dsi)
{
    close(dsi->serversock);
    dsi->serversock = -1;
    free(dsi->commands);
    dsi->commands = NULL;
    free(dsi->buffer);
    dsi->buffer = NULL;
#ifdef USE_ZEROCONF
    free(dsi->zeroconfname);
    dsi->zeroconfname = NULL;
#endif
}

static struct itimerval itimer;
/*!
 * @brief Accept a client connection and fork its session process, the TCP
 * proto_open hook
 *
 * TCP wrappers can refuse the peer with ECONNREFUSED. The child resets the
 * signal handlers and gives the client 120 seconds, the DSI_TCPTIMEOUT limit,
 * for its first request. It derives the session quantum from the TCP segment
 * size, sizes the read-ahead buffer, and reads the first DSI header and
 * payload. A malformed header or a payload beyond the server quantum ends the
 * child.
 *
 * @param[in,out] dsi  DSI listener, which the child keeps as its session
 * @returns the child pid in the parent, 0 in the child, or -1 when accept or
 *          fork failed
 */
static pid_t dsi_tcp_open(DSI *dsi)
{
    pid_t pid;
    SOCKLEN_T len;
    len = sizeof(dsi->client);
    dsi->socket = accept(dsi->serversock, (struct sockaddr *) &dsi->client, &len);
#ifdef TCPWRAP
    {
        struct request_info req;
        request_init(&req, RQ_DAEMON, "afpd", RQ_FILE, dsi->socket, NULL);
        fromhost(&req);

        if (!hosts_access(&req)) {
            LOG(deny_severity, logtype_dsi, "refused connect from %s", eval_client(&req));
            close(dsi->socket);
            errno = ECONNREFUSED;
            dsi->socket = -1;
        }
    }
#endif /* TCPWRAP */

    if (dsi->socket < 0) {
        return -1;
    }

    getitimer(ITIMER_PROF, &itimer);

    /* Child inherits the parent's RLIMIT_NOFILE; no re-raise needed (and none
     * possible after the per-session seteuid()). */
    if (0 == (pid = fork())) {  /* child */
        static struct itimerval timer = {{0, 0}, {DSI_TCPTIMEOUT, 0}};
        struct sigaction newact, oldact;
        uint8_t block[DSI_BLOCKSIZ];
        size_t stored;
        uint32_t dsi_len;
        /* reset signals */
        server_reset_signal();
#ifndef DEBUGGING
        /* install an alarm to deal with non-responsive connections */
        newact.sa_handler = timeout_handler;
        sigemptyset(&newact.sa_mask);
        newact.sa_flags = 0;
        sigemptyset(&oldact.sa_mask);
        oldact.sa_flags = 0;
        setitimer(ITIMER_PROF, &itimer, NULL);

        if ((sigaction(SIGALRM, &newact, &oldact) < 0) ||
                (setitimer(ITIMER_REAL, &timer, NULL) < 0)) {
            LOG(log_error, logtype_dsi, "dsi_tcp_open: %s", strerror(errno));
            exit(EXITERR_SYS);
        }

#endif
        /* Resolve the session quantum before any buffer exists: growth
         * must be reflected in every buffer sized from it. */
        uint32_t mss = dsi_effective_mss(dsi);
        dsi->server_quantum = dsi_align_quantum(
                                  (dsi->server_quantum < DSI_SERVQUANT_MIN ||
                                   dsi->server_quantum > DSI_SERVQUANT_MAX) ?
                                  DSI_SERVQUANT_DEF : dsi->server_quantum,
                                  mss);
        dsi->dsireadbuf = netatalk_readbuf_clamp((int)dsi->dsireadbuf,
                                                 dsi->server_quantum,
                                                 NETATALK_READBUF_LIMIT);

        if (mss == 0) {
            LOG(log_warning, logtype_dsi,
                "dsi_tcp_open: no usable TCP segment size, "
                "quantum %u page-aligned without MSS shaping",
                dsi->server_quantum);
        }

        LOG(log_info, logtype_dsi,
            "dsi_tcp_open: MSS %u, session quantum %u",
            mss, dsi->server_quantum);
        dsi_init_buffer(dsi);
        /* read in commands. this is similar to dsi_receive except
         * for the fact that we do some sanity checking to prevent
         * delinquent connections from causing mischief. */
        /* read in the first two bytes */
        len = dsi_stream_read(dsi, block, 2);

        if (!len) {
            /* connection already closed, don't log it (normal OSX 10.3 behaviour) */
            exit(EXITERR_CLOSED);
        }

        if (len < 2 || (block[0] > DSIFL_MAX) || (block[1] > DSIFUNC_MAX)) {
            LOG(log_error, logtype_dsi, "dsi_tcp_open: invalid header");
            exit(EXITERR_CLNT);
        }

        /* read in the rest of the header */
        stored = 2;

        while (stored < DSI_BLOCKSIZ) {
            len = dsi_stream_read(dsi, block + stored, sizeof(block) - stored);

            if (len > 0) {
                stored += len;
            } else {
                LOG(log_error, logtype_dsi, "dsi_tcp_open: stream_read: %s", strerror(errno));
                exit(EXITERR_CLNT);
            }
        }

        dsi->header.dsi_flags = block[0];
        dsi->header.dsi_command = block[1];
        memcpy(&dsi->header.dsi_requestID, block + 2,
               sizeof(dsi->header.dsi_requestID));
        memcpy(&dsi->header.dsi_data.dsi_code, block + 4,
               sizeof(dsi->header.dsi_data.dsi_code));
        memcpy(&dsi->header.dsi_len, block + 8, sizeof(dsi->header.dsi_len));
        memcpy(&dsi->header.dsi_reserved, block + 12,
               sizeof(dsi->header.dsi_reserved));
        dsi->clientID = ntohs(dsi->header.dsi_requestID);
        dsi_len = ntohl(dsi->header.dsi_len);

        if (dsi_len > dsi->server_quantum) {
            LOG(log_error, logtype_dsi,
                "dsi_tcp_open: request payload too large: %u > %u",
                (unsigned int)dsi_len, (unsigned int)dsi->server_quantum);
            exit(EXITERR_CLNT);
        }

        dsi->cmdlen = dsi_len;
        stored = 0;

        while (stored < dsi->cmdlen) {
            len = dsi_stream_read(dsi, dsi->commands + stored, dsi->cmdlen - stored);

            if (len > 0) {
                stored += len;
            } else {
                LOG(log_error, logtype_dsi, "dsi_tcp_open: stream_read: %s", strerror(errno));
                exit(EXITERR_CLNT);
            }
        }

        /* stop timer and restore signal handler */
#ifndef DEBUGGING
        memset(&timer, 0, sizeof(timer));
        setitimer(ITIMER_REAL, &timer, NULL);
        sigaction(SIGALRM, &oldact, NULL);
#endif
        LOG(log_info, logtype_dsi, "AFP/TCP session from %s:%u",
            getip_string((struct sockaddr *)&dsi->client),
            getip_port((struct sockaddr *)&dsi->client));
    }

    /* send back our pid */
    return pid;
}

/* get it from the interface list */
#ifndef IFF_SLAVE
#define IFF_SLAVE 0
#endif

/*!
 * @brief Advertise the address of the first usable network interface
 *
 * The call runs when hostname resolves to nothing or only to a loopback
 * address. It walks the interface list, skips loopback, point-to-point,
 * bonding slave, and down interfaces, and takes the first remaining one.
 * dsi->server receives that IPv4 address with port. Without a match it logs a
 * message naming hostname.
 *
 * @param[in,out] dsi       DSI listener whose server address to set
 * @param[in]     hostname  server host name, for the log message
 * @param[in]     port      TCP port as a decimal string
 */
static void guess_interface(DSI *dsi, const char *hostname, const char *port)
{
    int fd;
    char **start, **list;
    struct ifreq ifr;
    struct sockaddr_in *sa = (struct sockaddr_in *)&dsi->server;
    start = list = getifacelist();

    if (!start) {
        return;
    }

    fd = socket(PF_INET, SOCK_STREAM, 0);

    while (list && *list) {
        strlcpy(ifr.ifr_name, *list, sizeof(ifr.ifr_name));
        list++;

        if (ioctl(fd, SIOCGIFFLAGS, &ifr) < 0) {
            continue;
        }

        if (ifr.ifr_flags & (IFF_LOOPBACK | IFF_POINTOPOINT | IFF_SLAVE)) {
            continue;
        }

        if (!(ifr.ifr_flags & (IFF_UP | IFF_RUNNING))) {
            continue;
        }

        if (ioctl(fd, SIOCGIFADDR, &ifr) < 0) {
            continue;
        }

        memset(&dsi->server, 0, sizeof(struct sockaddr_storage));
        sa->sin_family = AF_INET;
        sa->sin_port = htons(atoi(port));
        sa->sin_addr = ((struct sockaddr_in *) &ifr.ifr_addr)->sin_addr;
        LOG(log_info, logtype_dsi,
            "dsi_tcp: '%s:%s' on interface '%s' will be used instead.",
            getip_string((struct sockaddr *)&dsi->server), port, ifr.ifr_name);
        goto iflist_done;
    }

    LOG(log_note, logtype_dsi,
        "dsi_tcp: couldn't find network interface with IP address to advertise, "
        "check to make sure \"%s\" is in /etc/hosts or can be resolved with DNS, or "
        "add a netinterface that is not a loopback or point-2-point type", hostname);
iflist_done:
    close(fd);
    freeifacelist(start);
}

/*!
 * @brief Create the listening socket for address and port
 *
 * getaddrinfo supplies the candidates, and the call keeps the first one that
 * binds and listens. Each socket gets SO_REUSEADDR and TCP_NODELAY, and an IPv6
 * socket also accepts IPv4 except on OpenBSD. The listen backlog is
 * DSI_TCPMAXPEND. When every AF_INET6 socket call fails with EAFNOSUPPORT,
 * the caller learns that the host has no IPv6 and retries with AF_UNSPEC.
 *
 * @param[in]     address               address to bind, or NULL for the
 *                                      wildcard address
 * @param[in]     port                  TCP port as a decimal string
 * @param[in]     hints                 getaddrinfo hints
 * @param[in,out] dsi                   DSI listener receiving the socket and
 *                                      the bound address
 * @param[out]    psocket_err_afnotsup  receives true when IPv6 is unavailable
 * @returns 0, or -1 when no candidate accepted a bind and listen
 */
static int dsi_tcp_listen(const char *address,
                          const char *port,
                          struct addrinfo *hints,
                          DSI *dsi,
                          bool *psocket_err_afnotsup)
{
    EC_INIT;
    int                flag;
    struct addrinfo   *servinfo = NULL;
    struct addrinfo   *p;
    bool               socket_err_afnotsup = false;
    bool               socket_err_other = false;
    *psocket_err_afnotsup = false;
    ret = getaddrinfo(address, port, hints, &servinfo);

    if (ret != 0) {
        LOG(log_error, logtype_dsi, "dsi_tcp_init(%s): getaddrinfo: %s\n",
            address ? address : "*", gai_strerror(ret));
        EC_FAIL;
    }

    /* loop through all the results and bind to the first we can */
    for (p = servinfo; p != NULL; p = p->ai_next) {
        dsi->serversock = socket(p->ai_family, p->ai_socktype, p->ai_protocol);

        if (dsi->serversock == -1) {
            /*
             * If all calls to socket() return EAFNOSUPPORT, IPv6 may
             * be disabled on all interfaces and we may be trying to
             * bind to the IPv6 wildcard address (the default). Return
             * this condition to the caller so he can call us again
             * with different hints.
             */
            if (hints->ai_family == AF_INET6) {
                if (errno == EAFNOSUPPORT) {
                    socket_err_afnotsup = true;
                } else {
                    socket_err_other = true;
                }
            }

            LOG(log_debug, logtype_dsi, "dsi_tcp_init: socket: %s", strerror(errno));
            continue;
        }

        /*
         * Set some socket options:
         * SO_REUSEADDR deals w/ quick close/opens
         * TCP_NODELAY diables Nagle
         */
#ifdef SO_REUSEADDR
        flag = 1;
        setsockopt(dsi->serversock, SOL_SOCKET, SO_REUSEADDR, &flag, sizeof(flag));
#endif
#if !defined(__OpenBSD__) && defined(IPV6_V6ONLY)

        if (p->ai_family == AF_INET6) {
            int on = 0;
            setsockopt(dsi->serversock, IPPROTO_IPV6, IPV6_V6ONLY, &on,
                       sizeof(on));
        }

#endif
#ifndef SOL_TCP
#define SOL_TCP IPPROTO_TCP
#endif
        flag = 1;
        setsockopt(dsi->serversock, SOL_TCP, TCP_NODELAY, &flag, sizeof(flag));
        ret = bind(dsi->serversock, p->ai_addr, p->ai_addrlen);

        if (ret == -1) {
            close(dsi->serversock);
            dsi->serversock = -1;
            LOG(log_info, logtype_dsi, "dsi_tcp_init: bind: %s\n", strerror(errno));
            continue;
        }

        ret = listen(dsi->serversock, DSI_TCPMAXPEND);

        if (ret == -1) {
            close(dsi->serversock);
            dsi->serversock = -1;
            LOG(log_info, logtype_dsi, "dsi_tcp_init: listen: %s\n", strerror(errno));
            continue;
        }

        /* Copy struct sockaddr to struct sockaddr_storage */
        memcpy(&dsi->server, p->ai_addr, p->ai_addrlen);
        break;
    }

    if (p == NULL) {
        /* Didn't find a suitable address */
        if (socket_err_afnotsup && !socket_err_other) {
            *psocket_err_afnotsup = true;
        }

        EC_FAIL;
    }

EC_CLEANUP:

    if (servinfo) {
        freeaddrinfo(servinfo);
    }

    EC_EXIT;
}

#ifndef AI_NUMERICSERV
#define AI_NUMERICSERV 0
#endif

/*!
 * @brief Initialize DSI over TCP
 *
 * @param[in,out] dsi      DSI handle
 * @param[in] hostname     pointer to hostname string
 * @param[in] inaddress    Optional IPv4 or IPv6 address with an optional port, may be NULL
 * @param[in] inport       pointer to port string
 *
 * Creates listening AFP/DSI socket. If the parameter inaddress is NULL, then we listen
 * on the wildcard address, i,e, on all interfaces. That should mean listening on the IPv6
 * address "::" on IPv4/IPv6 dual stack kernels, accepting both v4 and v6 requests.
 *
 * If the parameter inaddress is not NULL, then we only listen on the given address.
 * The parameter may contain a port number using the URL format for address and port:
 *
 *   IPv4, IPv4:port, IPv6, [IPv6], [IPv6]:port
 *
 * Parameter inport must be a valid pointer to a port string and is used if the inaddress
 * parameter doesn't contain a port.
 *
 * @returns 0 on success, -1 on failure
 */
int dsi_tcp_init(DSI *dsi, const char *hostname, const char *inaddress,
                 const char *inport)
{
    EC_INIT;
    int                err;
    char              *address = NULL, *port = NULL;
    struct addrinfo    hints, *servinfo, *p;
    bool               socket_err_afnotsup;
    /* inaddress may be NULL */
    AFP_ASSERT(dsi && hostname && inport);

    if (inaddress)
        /* Check whether address is of the from IP:PORT and split */
    {
        EC_ZERO(tokenize_ip_port(inaddress, &address, &port));
    }

    if (port == NULL)
        /* inport is supposed to always contain a valid port string */
    {
        EC_NULL(port = strdup(inport));
    }

    /* Prepare hint for getaddrinfo */
    memset(&hints, 0, sizeof(hints));
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;

    if (!address) {
        hints.ai_flags |= AI_PASSIVE;
#if defined(__OpenBSD__) /* no IPv4/v6 dual stack on OpenBSD */
        hints.ai_family = AF_UNSPEC;
#else
        hints.ai_family = AF_INET6;
#endif
    } else {
        hints.ai_flags |= AI_NUMERICHOST;
        hints.ai_family = AF_UNSPEC;
    }

    ret = dsi_tcp_listen(address, port, &hints, dsi, &socket_err_afnotsup);

    if (ret != 0) {
        if ((hints.ai_flags & AI_PASSIVE) &&
                (hints.ai_family == AF_INET6) &&
                (socket_err_afnotsup == true)) {
            /*
             * IPv6 is disabled, try again with AF_UNSPEC.
             */
            LOG(log_note, logtype_dsi, "IPv6 is disabled, try again with AF_UNSPEC");
            hints.ai_family = AF_UNSPEC;
            ret = dsi_tcp_listen(address, port, &hints, dsi, &socket_err_afnotsup);
        }

        if (ret != 0) {
            LOG(log_error, logtype_dsi, "No suitable network config for TCP socket");
            EC_FAIL;
        }
    }

    /* Point protocol specific functions to tcp versions */
    dsi->proto_open = dsi_tcp_open;
    dsi->proto_close = dsi_tcp_close;

    /* get real address for GetStatus. */

    if (address) {
        /* address is a parameter, use it 'as is' */
        goto EC_CLEANUP;
    }

    /* Prepare hint for getaddrinfo */
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    if ((err = getaddrinfo(hostname, port, &hints, &servinfo)) != 0) {
        LOG(log_info, logtype_dsi, "dsi_tcp_init: getaddrinfo '%s': %s\n", hostname,
            gai_strerror(err));
        goto interfaces;
    }

    for (p = servinfo; p != NULL; p = p->ai_next) {
        if (p->ai_family == AF_INET) {
            /* IPv4 */
            struct sockaddr_in *ipv4 = (struct sockaddr_in *)p->ai_addr;

            if ((ipv4->sin_addr.s_addr & htonl(0x7f000000)) != htonl(0x7f000000)) {
                break;
            }
        } else {
            /* IPv6 */
            struct sockaddr_in6 *ipv6 = (struct sockaddr_in6 *)p->ai_addr;
            unsigned char ipv6loopb[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};

            if ((memcmp(ipv6->sin6_addr.s6_addr, ipv6loopb, 16)) != 0) {
                break;
            }
        }
    }

    if (p) {
        /* Store found address in dsi->server */
        memcpy(&dsi->server, p->ai_addr, p->ai_addrlen);
        freeaddrinfo(servinfo);
        goto EC_CLEANUP;
    }

    LOG(log_info, logtype_dsi,
        "dsi_tcp: hostname '%s' resolves to loopback address", hostname);
    freeaddrinfo(servinfo);
interfaces:
    guess_interface(dsi, hostname, port ? port : "548");
EC_CLEANUP:

    if (address) {
        free(address);
    }

    if (port) {
        free(port);
    }

    EC_EXIT;
}

