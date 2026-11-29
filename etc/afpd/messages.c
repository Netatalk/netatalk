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
 * @brief FPGetSrvrMsg: the login message, and the server messages from the
 * message file
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atalk/afp.h>
#include <atalk/dsi.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/unix.h>
#include <atalk/util.h>

#include "misc.h"

#define MAXMESGSIZE 199

/* this is only used by afpd children, so it's okay. */
static char servermesg[MAXPATHLEN] = "";
static char localized_message[MAXPATHLEN] = "";

/*!
 * @brief Copy AFP message to message buffer
 * @param[in] message  message to send
 * @returns 0 if this message is being set the first time, return 1 if the preceeding
 *          message was the same
 */
int setmessage(const char *message)
{
    if (strncmp(message, servermesg, MAXMESGSIZE) == 0) {
        return 1;
    }

    strlcpy(servermesg, message, MAXMESGSIZE);
    return 0;
}

/*!
 * @brief Load the server message for a session from its message file
 *
 * The file SERVERTEXT/message.pid of the session comes first, then the shared
 * SERVERTEXT/message. The call turns line breaks into spaces, stops at the
 * message size limit of the transport, and deletes the file as root. A build
 * without SERVERTEXT does nothing.
 *
 * @param[in] obj  session object
 */
void readmessage(AFPObj *obj)
{
    /* Read server message from file defined as SERVERTEXT */
#ifdef SERVERTEXT
    FILE *message;
    char filename[MAXPATHLEN + 1];
    unsigned int i;
    int rc;
    static int c;
    uint32_t maxmsgsize;
    maxmsgsize = (obj->proto == AFPPROTO_DSI) ? MIN(MAX(obj->dsi->attn_quantum,
                                                        MAXMESGSIZE), MAXPATHLEN) : MAXMESGSIZE;
    i = 0;
    /* Construct file name SERVERTEXT/message.[pid] */
    snprintf(filename, sizeof(filename), "%s/message.%" PRIiMAX,
             SERVERTEXT, (intmax_t)obj->pid);
    LOG(log_debug9, logtype_afpd, "Reading file %s ", filename);
    message = fopen(filename, "r");

    if (message == NULL) {
        /* try without the process id */
        LOG(log_info, logtype_afpd, "Unable to open file %s; trying without the pid",
            filename);
        snprintf(filename, sizeof(filename), "%s/message", SERVERTEXT);
        message = fopen(filename, "r");
    }

    /* if either message.pid or message exists */
    if (message != NULL) {
        /* added while loop to get characters and put in servermesg */
        while (((c = fgetc(message)) != EOF) && (i < (maxmsgsize - 1))) {
            if (c == '\n') {
                c = ' ';
            }

            servermesg[i++] = c;
        }

        servermesg[i] = 0;
        /* cleanup */
        fclose(message);
        become_root();

        if ((rc = unlink(filename)) != 0) {
            LOG(log_error, logtype_afpd, "File '%s' could not be deleted",
                strerror(errno));
        }

        unbecome_root();

        if (rc < 0) {
            LOG(log_error, logtype_afpd, "Error deleting %s: %s", filename, strerror(rc));
        } else {
            LOG(log_debug9, logtype_afpd, "Deleted %s", filename);
        }

        LOG(log_debug9, logtype_afpd, "Set server message to \"%s\"", servermesg);
    }

#endif /* SERVERTEXT */
}

/*!
 * @brief FPGetSrvrMsg: return the login or the server message
 *
 * A login message request also appends the login message option to the
 * server message. Mac OS X 10.4 drops a server message attention that comes
 * before it asks for the login message, and the merged text covers that. The
 * bitmap selects a UTF-8 reply with a 2-byte length or a Mac charset reply
 * with a 1-byte length.
 *
 * @param[in]  obj      session object
 * @param[in]  ibuf     request block
 * @param[in]  ibuflen  request block length, unused
 * @param[out] rbuf     reply block
 * @param[out] rbuflen  reply length on return
 * @returns AFP_OK, or AFPERR_BITMAP for an unknown message type
 */
int afp_getsrvrmesg(AFPObj *obj, char *ibuf, size_t ibuflen _U_, char *rbuf,
                    size_t *rbuflen)
{
    char *message;
    uint16_t type, bitmap;
    uint16_t msgsize;
    size_t outlen = 0;
    size_t msglen = 0;
    int utf8 = 0;
    *rbuflen = 0;
    msgsize = (obj->proto == AFPPROTO_DSI) ? MAX(obj->dsi->attn_quantum,
                                                 MAXMESGSIZE) : MAXMESGSIZE;
    memcpy(&type, ibuf + 2, sizeof(type));
    memcpy(&bitmap, ibuf + 4, sizeof(bitmap));
    message = servermesg;

    switch (ntohs(type)) {
    case AFPMESG_LOGIN: /* login */

        /* at least TIGER loses server messages
         * if it receives a server msg attention before
         * it has asked the login msg...
         * Workaround: concatenate the two if any, ugly.
         */
        if (obj->options.loginmesg) {
            if (*message) {
                strlcat(message, " - ", MAXMESGSIZE);
            }

            strlcat(message, obj->options.loginmesg, MAXMESGSIZE);
        }

        break;

    case AFPMESG_SERVER: /* server */
        break;

    default:
        return AFPERR_BITMAP;
    }

    /* output format:
     * message type:   2 bytes
     * bitmap:         2 bytes
     * message length: 1 byte ( 2 bytes for utf8)
     * message:        up to 199 bytes (dsi attn_quantum for utf8)
     */
    memcpy(rbuf, &type, sizeof(type));
    rbuf += sizeof(type);
    *rbuflen += sizeof(type);
    memcpy(rbuf, &bitmap, sizeof(bitmap));
    rbuf += sizeof(bitmap);
    *rbuflen += sizeof(bitmap);
    utf8 = ntohs(bitmap) & 2;
    msglen = strlen(message);

    if (msglen > msgsize) {
        msglen = msgsize;
    }

    if (msglen) {
        if ((size_t) -1 == (outlen = convert_string(obj->options.unixcharset,
                                                    utf8 ? CH_UTF8_MAC : obj->options.maccharset,
                                                    message, msglen, localized_message, msgsize))) {
            memcpy(rbuf + (utf8 ? 2 : 1), message, msglen); /*FIXME*/
            outlen = msglen;
        } else {
            memcpy(rbuf + (utf8 ? 2 : 1), localized_message, outlen);
        }
    }

    if (utf8) {
        /* UTF8 message, 2 byte length */
        msgsize = htons(outlen);
        memcpy(rbuf, &msgsize, sizeof(msgsize));
        *rbuflen += sizeof(msgsize);
    } else {
        *rbuf = outlen;
        *rbuflen += 1;
    }

    *rbuflen += outlen;
    return AFP_OK;
}
