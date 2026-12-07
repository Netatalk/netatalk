/*
 * Copyright (C) 1990,1994 Regents of The University of Michigan.
 * All Rights Reserved.  See COPYRIGHT.
 */

/*!
 * @file
 * @brief One PAP connection of papd: reading jobs and sending replies
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>

#include <atalk/atp.h>
#include <atalk/logger.h>
#include <atalk/pap.h>
#include <netatalk/at.h>

#include "file.h"
#include "lp.h"
#include "session.h"

int ps(struct papfile *infile, struct papfile *outfile,
       struct sockaddr_at *sat);

extern unsigned char	connid, quantum, oquantum;

static char		buf[PAP_MAXQUANTUM][4 + PAP_MAXDATA];
static struct iovec	niov[PAP_MAXQUANTUM] = {
    { buf[0],	0 },
    { buf[1],	0 },
    { buf[2],	0 },
    { buf[3],	0 },
    { buf[4],	0 },
    { buf[5],	0 },
    { buf[6],	0 },
    { buf[7],	0 },
};

/*!
 * @brief Serve one PAP connection: read the print or query jobs and send the
 * replies
 *
 * The call asks the client for data with PAP_READ requests and feeds each
 * response to ps, the job loop. Replies go out while the client has a read
 * pending, in up to quantum packets of PAP_MAXDATA bytes. A font list reply
 * goes out a line per packet. Each silent minute brings a tickle, and the
 * fourth cancels the job.
 *
 * PAP_CLOSE prints the job when its data ended, or cancels it otherwise, and
 * answers with PAP_CLOSEREPLY.
 *
 * @param[in] atp  ATP socket of the connection
 * @param[in] sat  address of the client
 * @returns 0 after a close, or -1 after a timeout, a parse error, or a
 *          transport error
 */
int session(ATP atp, struct sockaddr_at *sat)
{
    struct timeval	tv;
    struct atp_block	atpb;
    struct sockaddr_at	ssat;
    struct papfile	infile, outfile;
    fd_set		fds;
    char		cbuf[578];
    int			i, cc, timeout = 0, readpending = 0;
    uint16_t		seq = 0, rseq = 1, netseq;
    unsigned char		readport = 0;
    char		*start;
    int			linelength, lflength;
    int result = -1;
    bool fatal = false;
    infile.pf_state = PF_BOT;
    infile.pf_bufsize = 0;
    infile.pf_datalen = 0;
    infile.pf_buf = NULL;
    infile.pf_data = NULL;
    outfile.pf_state = PF_BOT;
    outfile.pf_bufsize = 0;
    outfile.pf_datalen = 0;
    outfile.pf_buf = NULL;
    outfile.pf_data = NULL;
    /*
     * Ask for data.
     */
    cbuf[0] = connid;
    cbuf[1] = PAP_READ;

    if (++seq == 0) {
        seq = 1;
    }

    netseq = htons(seq);
    memcpy(&cbuf[2], &netseq, sizeof(netseq));
    atpb.atp_saddr = sat;
    atpb.atp_sreqdata = cbuf;
    atpb.atp_sreqdlen = 4;		/* bytes in SendData request */
    atpb.atp_sreqto = 5;		/* retry timer */
    atpb.atp_sreqtries = -1;		/* infinite retries */

    if (atp_sreq(atp, &atpb, oquantum, ATP_XO)) {
        LOG(log_error, logtype_papd, "atp_sreq: %s", strerror(errno));
        goto cleanup;
    }

    for (;;) {
        /*
         * Time between tickles.
         */
        tv.tv_sec = 60;
        tv.tv_usec = 0;
        /*
         * If we don't get anything for a while, time out.
         */
        FD_ZERO(&fds);
        FD_SET(atp_fileno(atp), &fds);

        /* do list until success or an unrecoverable error occurs */
        do {
            if ((cc = select(FD_SETSIZE, &fds, NULL, NULL, &tv)) < 0) {
                /* log all errors */
                LOG(log_error, logtype_papd, "select: %s", strerror(errno));
            }
        } while ((cc < 0) && (errno == 4));

        if (cc < 0) {
            LOG(log_error, logtype_papd, "select: Error is unrecoverable");
            goto cleanup;
        }

        if (cc == 0) {
            if (timeout++ > 2) {
                LOG(log_error, logtype_papd, "connection timed out");
                lp_cancel();
                goto cleanup;
            }

            /*
             * Send a tickle.
             */
            cbuf[0] = connid;
            cbuf[1] = PAP_TICKLE;
            cbuf[2] = cbuf[3] = 0;
            atpb.atp_saddr = sat;
            atpb.atp_sreqdata = cbuf;
            /* bytes in Tickle request */
            atpb.atp_sreqdlen = 4;
            /* best effort */
            atpb.atp_sreqto = 0;
            /* try once */
            atpb.atp_sreqtries = 1;

            if (atp_sreq(atp, &atpb, 0, 0)) {
                LOG(log_error, logtype_papd, "atp_sreq: %s", strerror(errno));
                goto cleanup;
            }

            continue;
        } else {
            timeout = 0;
        }

        memset(&ssat, 0, sizeof(struct sockaddr_at));

        switch (atp_rsel(atp, &ssat, ATP_TRESP | ATP_TREQ)) {
        case ATP_TREQ :
            atpb.atp_saddr = &ssat;
            atpb.atp_rreqdata = cbuf;
            atpb.atp_rreqdlen = sizeof(cbuf);

            if (atp_rreq(atp, &atpb) < 0) {
                LOG(log_error, logtype_papd, "atp_rreq: %s", strerror(errno));
                goto cleanup;
            }

            /* sanity */
            if ((unsigned char)cbuf[0] != connid) {
                LOG(log_error, logtype_papd, "Bad ATP request!");
                continue;
            }

            switch (cbuf[1]) {
            case PAP_READ :
                /*
                 * Other side is ready for some data.
                 */
                memcpy(&netseq, &cbuf[2], sizeof(netseq));

                if (netseq != 0) {
                    if (rseq != ntohs(netseq)) {
                        break;
                    }

                    if (rseq++ == 0xffff) {
                        rseq = 1;
                    }
                }

                readpending = 1;
                readport = ssat.sat_port;
                break;

            case PAP_CLOSE :

                /*
                 * Respond to the close request.
                 * If we're in the middle of a file, clean up.
                 */
                if ((infile.pf_state & PF_BOT) ||
                        (infile.pf_datalen == 0 &&
                         (infile.pf_state & PF_EOF))) {
                    lp_print();
                } else {
                    lp_cancel();
                }

                niov[0].iov_len = 4;
                ((char *)niov[0].iov_base)[0] = connid;
                ((char *)niov[0].iov_base)[1] = PAP_CLOSEREPLY;
                ((char *)niov[0].iov_base)[2] =
                    ((char *)niov[0].iov_base)[3] = 0;
                atpb.atp_sresiov = niov;
                atpb.atp_sresiovcnt = 1;

                if (atp_sresp(atp, &atpb) < 0) {
                    LOG(log_error, logtype_papd, "atp_sresp: %s", strerror(errno));
                    fatal = true;
                    goto cleanup;
                }

                result = 0;
                goto cleanup;

            case PAP_TICKLE :
                break;

            default :
                LOG(log_error, logtype_papd, "Bad PAP request!");
            }

            break;

        case ATP_TRESP :
            atpb.atp_saddr = &ssat;

            for (i = 0; i < oquantum; i++) {
                niov[i].iov_len = PAP_MAXDATA + 4;
            }

            atpb.atp_rresiov = niov;
            atpb.atp_rresiovcnt = oquantum;

            if (atp_rresp(atp, &atpb) < 0) {
                LOG(log_error, logtype_papd, "atp_rresp: %s", strerror(errno));
                goto cleanup;
            }

            /* Every fragment must carry the 4 byte PAP header.  A short one
             * cannot be truncated, so reject the whole response and end the
             * session rather than subtracting a length below zero. */
            for (i = 0; i < atpb.atp_rresiovcnt; i++) {
                if (niov[i].iov_len < 4) {
                    LOG(log_error, logtype_papd,
                        "Short PAP response, ending session");
                    goto cleanup;
                }
            }

            /* sanity */
            if (((unsigned char *)niov[0].iov_base)[0] != connid ||
                    ((char *)niov[0].iov_base)[1] != PAP_DATA) {
                LOG(log_error, logtype_papd, "Bad data response!");
                continue;
            }

            for (i = 0; i < atpb.atp_rresiovcnt; i++) {
                append(&infile,
                       (char *)niov[i].iov_base + 4, niov[i].iov_len - 4);

                if ((infile.pf_state & PF_EOF) == 0 &&
                        ((char *)niov[0].iov_base)[2]) {
                    infile.pf_state |= PF_EOF;
                }
            }

            /* move data */
            if (ps(&infile, &outfile, sat) < 0) {
                LOG(log_error, logtype_papd, "parse: bad return");
                /* really?  close? */
                goto cleanup;
            }

            /*
             * Ask for more data.
             */
            cbuf[0] = connid;
            cbuf[1] = PAP_READ;

            if (++seq == 0) {
                seq = 1;
            }

            netseq = htons(seq);
            memcpy(&cbuf[2], &netseq, sizeof(netseq));
            atpb.atp_saddr = sat;
            atpb.atp_sreqdata = cbuf;
            /* bytes in SendData request */
            atpb.atp_sreqdlen = 4;
            /* retry timer */
            atpb.atp_sreqto = 5;
            /* infinite retries */
            atpb.atp_sreqtries = -1;

            if (atp_sreq(atp, &atpb, oquantum, ATP_XO)) {
                LOG(log_error, logtype_papd, "atp_sreq: %s", strerror(errno));
                goto cleanup;
            }

            break;

        case 0:
            break;

        default :
            LOG(log_error, logtype_papd, "atp_rsel: %s", strerror(errno));
            goto cleanup;
        }

        /* send any data that we have */
        if (readpending &&
                (outfile.pf_datalen || (outfile.pf_state & PF_EOF))) {
            /*
             * Send back font list queries in seperate PAP packets.
             * This is needed to keep Pre-LaserWriter 8.0 and Apple IIgs
             * LaserWriter drivers from locking up when printing.
             */
            if (outfile.pf_state & PF_FONT_QUERY) {
                /* quantum is 1 */
                for (i = 0; i < 1; i++) {
                    markline(&outfile, &start, &linelength, &lflength);
                    ((char *)niov[i].iov_base)[0] = connid;
                    ((char *)niov[i].iov_base)[1] = PAP_DATA;
                    ((char *)niov[i].iov_base)[2] =
                        ((char *)niov[i].iov_base)[3] = 0;
                    cc = linelength + lflength;

                    /* A reply line may come from client-supplied query data.
                     * Send an overlong line across multiple PAP packets. */
                    if (cc > PAP_MAXDATA) {
                        cc = PAP_MAXDATA;
                    }

                    if (cc - outfile.pf_datalen == 0) {
                        /* eof */
                        ((char *)niov[0].iov_base)[2] = 1;
                        outfile.pf_state = PF_BOT;
                        infile.pf_state = PF_BOT;
                    }

                    niov[i].iov_len = 4 + cc;
                    memcpy((char *)niov[i].iov_base + 4, outfile.pf_data, cc);
                    CONSUME(&outfile, cc);

                    if (outfile.pf_datalen == 0) {
                        i++;
                        break;
                    }
                }

                ssat.sat_port = readport;
                atpb.atp_saddr = &ssat;
                atpb.atp_sresiov = niov;
                /* reported by stevebn@pc1.eos.co.uk */
                atpb.atp_sresiovcnt = i;

                if (atp_sresp(atp, &atpb) < 0) {
                    LOG(log_error, logtype_papd, "atp_sresp: %s", strerror(errno));
                    goto cleanup;
                }

                readpending = 0;
            } else {
                for (i = 0; i < quantum; i++) {
                    ((char *)niov[i].iov_base)[0] = connid;
                    ((char *)niov[i].iov_base)[1] = PAP_DATA;
                    ((char *)niov[i].iov_base)[2] =
                        ((char *)niov[i].iov_base)[3] = 0;

                    if (outfile.pf_datalen > PAP_MAXDATA) {
                        cc = PAP_MAXDATA;
                    } else {
                        cc = outfile.pf_datalen;

                        if (outfile.pf_state & PF_EOF) {
                            /* eof */
                            ((char *)niov[0].iov_base)[2] = 1;
                            outfile.pf_state = PF_BOT;
                            infile.pf_state = PF_BOT;
                        }
                    }

                    niov[i].iov_len = 4 + cc;
                    memcpy((char *)niov[i].iov_base + 4, outfile.pf_data, cc);
                    CONSUME(&outfile, cc);

                    if (outfile.pf_datalen == 0) {
                        i++;
                        break;
                    }
                }

                ssat.sat_port = readport;
                atpb.atp_saddr = &ssat;
                atpb.atp_sresiov = niov;
                /* reported by stevebn@pc1.eos.co.uk */
                atpb.atp_sresiovcnt = i;

                if (atp_sresp(atp, &atpb) < 0) {
                    LOG(log_error, logtype_papd, "atp_sresp: %s", strerror(errno));
                    goto cleanup;
                }

                readpending = 0;
            }
        }
    }

cleanup:
    free(infile.pf_buf);
    free(outfile.pf_buf);

    if (fatal) {
        exit(1);
    }

    return result;
}
