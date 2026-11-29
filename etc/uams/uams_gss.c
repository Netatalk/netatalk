/*
 * Copyright (C) 1999 Adrian Sun (asun@cobalt.com)
 *
 * Permission to use, copy, modify, and distribute this software and
 * its documentation for any purpose and without fee is hereby granted,
 * provided that the above copyright notice appears in all copies and
 * that both that copyright notice and this permission notice appear
 * in supporting documentation. This software is supplied as is
 * without expressed or implied warranties of any kind.
 *
 * Copyright (C) 1990,1993 Regents of The University of Michigan.
 * All Rights Reserved.  See COPYRIGHT.
 *
 * Copyright (C) 2003 The Reed Institute
 * Copyright (C) 2004 Bjoern Fernhomberg
 */

/*!
 * @file
 * @brief Kerberos UAM, Client Krb v2, through the GSS-API
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Kerberos includes */
#ifdef HAVE_GSSAPI_GSSAPI_H
#include <gssapi/gssapi.h>
#elif HAVE_GSSAPI_H
#include <gssapi.h>
#endif /* HAVE_GSSAPI_GSSAPI_H */

#ifdef HAVE_KERBEROS
#ifdef HAVE_KRB5_KRB5_H
#include <krb5/krb5.h>
#else
#include <krb5.h>
#endif /* HAVE_KRB5_KRB5_H */
#endif /* HAVE_KERBEROS */

#include <atalk/afp.h>
#include <atalk/compat.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/uam.h>
#include <atalk/util.h>

#define LOG_UAMS(log_level, ...) \
    LOG(log_level, logtype_uams, __VA_ARGS__)

#define LOG_LOGINCONT(log_level, ...) \
    LOG_UAMS(log_level, "FPLoginCont: " __VA_ARGS__)

/*!
 * @brief Log the GSS-API major and minor status messages of a failed call
 *
 * @param[in] s             name of the failed call, as the prefix of each line
 * @param[in] major_status  GSS major status
 * @param[in] minor_status  mechanism minor status
 */
static void log_status(char *s,
                       OM_uint32 major_status,
                       OM_uint32 minor_status)
{
    gss_buffer_desc msg = GSS_C_EMPTY_BUFFER;
    OM_uint32 min_status, maj_status;
    OM_uint32 maj_ctx = 0, min_ctx = 0;

    while (1) {
        maj_status = gss_display_status(&min_status, major_status,
                                        GSS_C_GSS_CODE, GSS_C_NULL_OID,
                                        &maj_ctx, &msg);
        LOG_UAMS(log_error, "%s %.*s (error %s)",
                 s, msg.length, msg.value, strerror(errno));
        gss_release_buffer(&min_status, &msg);

        if (!maj_ctx) {
            break;
        }
    }

    while (1) {
        maj_status = gss_display_status(&min_status, minor_status,
                                        GSS_C_MECH_CODE, GSS_C_NULL_OID,
                                        &min_ctx, &msg);
        LOG_UAMS(log_error, "%s %.*s (error %s)",
                 s, msg.length, msg.value, strerror(errno));
        gss_release_buffer(&min_status, &msg);

        if (!min_ctx) {
            break;
        }
    }
}

/*!
 * @brief Log each flag of an accepted GSS context at debug level
 *
 * @param[in] flags  context flags from gss_accept_sec_context
 */
static void log_ctx_flags(OM_uint32 flags)
{
    if (flags & GSS_C_DELEG_FLAG) {
        LOG_LOGINCONT(log_debug, "context flag: GSS_C_DELEG_FLAG");
    }

    if (flags & GSS_C_MUTUAL_FLAG) {
        LOG_LOGINCONT(log_debug, "context flag: GSS_C_MUTUAL_FLAG");
    }

    if (flags & GSS_C_REPLAY_FLAG) {
        LOG_LOGINCONT(log_debug, "context flag: GSS_C_REPLAY_FLAG");
    }

    if (flags & GSS_C_SEQUENCE_FLAG) {
        LOG_LOGINCONT(log_debug, "context flag: GSS_C_SEQUENCE_FLAG");
    }

    if (flags & GSS_C_CONF_FLAG) {
        LOG_LOGINCONT(log_debug, "context flag: GSS_C_CONF_FLAG");
    }

    if (flags & GSS_C_INTEG_FLAG) {
        LOG_LOGINCONT(log_debug, "context flag: GSS_C_INTEG_FLAG");
    }
}

/*!
 * @brief Log the service principal of an accepted GSS context at debug level
 *
 * @param[in] context  accepted context
 */
static void log_service_name(gss_ctx_id_t context)
{
    OM_uint32 major_status = 0, minor_status = 0;
    gss_name_t service_name;
    gss_buffer_desc service_name_buffer;
    major_status = gss_inquire_context(&minor_status,
                                       context,
                                       NULL,
                                       &service_name,
                                       NULL,
                                       NULL,
                                       NULL,
                                       NULL,
                                       NULL);

    if (major_status != GSS_S_COMPLETE) {
        log_status("gss_inquire_context", major_status, minor_status);
        return;
    }

    major_status = gss_display_name(&minor_status,
                                    service_name,
                                    &service_name_buffer,
                                    NULL);

    if (major_status == GSS_S_COMPLETE) {
        LOG_LOGINCONT(log_debug,
                      "service principal is `%s'",
                      service_name_buffer.value);
        gss_release_buffer(&minor_status, &service_name_buffer);
    } else {
        log_status("gss_display_name", major_status, minor_status);
    }

    gss_release_name(&minor_status, &service_name);
}

/*!
 * @brief Write the user part of the client principal into the username buffer
 * of afpd
 *
 * The call cuts the principal at its first @ and its first /, so neither the
 * realm nor an instance reaches the local name.
 *
 * @param[out] username     receives the user name
 * @param[in]  ulen         size of username
 * @param[in]  client_name  client principal of the context
 * @returns 0, or 1 when the name does not display or does not fit
 */
static int get_client_username(char *username,
                               int ulen,
                               gss_name_t *client_name)
{
    OM_uint32 major_status = 0, minor_status = 0;
    gss_buffer_desc client_name_buffer;
    char *p;
    int ret = 0;
    /*
     * To extract the unix username, use gss_display_name on client_name.
     * We do rely on gss_display_name returning a zero terminated string.
     * The username returned contains the realm and possibly an instance.
     * We only want the username for afpd, so we have to strip those from
     * the username before copying it to afpd's buffer.
     */
    major_status = gss_display_name(&minor_status,
                                    *client_name,
                                    &client_name_buffer,
                                    NULL);

    if (major_status != GSS_S_COMPLETE) {
        log_status("gss_display_name", major_status, minor_status);
        return 1;
    }

    LOG_LOGINCONT(log_debug,
                  "user principal is `%s'",
                  client_name_buffer.value);
    /* chop off realm */
    p = strchr(client_name_buffer.value, '@');

    if (p) {
        *p = 0;
    }

    /* FIXME: chop off instance? */
    p = strchr(client_name_buffer.value, '/');

    if (p) {
        *p = 0;
    }

    /* check if this username fits into afpd's username buffer */
    size_t cnblen = strlen(client_name_buffer.value);

    if (cnblen >= ulen) {
        /* The username is too long for afpd's buffer, bail out */
        LOG_LOGINCONT(log_info,
                      "username `%s' too long (%d)",
                      client_name_buffer.value, cnblen);
        ret = 1;
    } else {
        /* copy stripped username to afpd's buffer */
        strlcpy(username, client_name_buffer.value, ulen);
    }

    gss_release_buffer(&minor_status, &client_name_buffer);
    return ret;
}

/*!
 * @brief Encrypt the sessionkey of afpd with gss_wrap into the cryptedkey field
 * of the session info
 *
 * Mac OS X 10.3 clients fetch the result with FPGetSessionToken type 8,
 * kGetKerberosSessionKey. The call asks gss_wrap for confidentiality and
 * integrity.
 *
 * @param[in]     context  established GSS context
 * @param[in,out] sinfo    session info with the sessionkey, receives the
 *                         cryptedkey
 * @returns 0, or 1 when gss_wrap or malloc fails
 */
static int wrap_sessionkey(gss_ctx_id_t context, struct session_info *sinfo)
{
    OM_uint32 major_status = 0, minor_status = 0;
    gss_buffer_desc sesskey_buff, wrap_buff;
    int ret = 0;
    /*
     * gss_wrap afpd's session_key.
     * This is needed fo OS X 10.3 clients. They request this information
     * with type 8 (kGetKerberosSessionKey) on FPGetSession.
     * See AFP 3.1 specs, page 77.
     */
    sesskey_buff.value = sinfo->sessionkey;
    sesskey_buff.length = sinfo->sessionkey_len;
    /* gss_wrap the session key with the default mechanism.
       Require both confidentiality and integrity services */
    major_status = gss_wrap(&minor_status,
                            context,
                            true,
                            GSS_C_QOP_DEFAULT,
                            &sesskey_buff,
                            NULL,
                            &wrap_buff);

    if (major_status != GSS_S_COMPLETE) {
        log_status("gss_wrap", major_status, minor_status);
        return 1;
    }

    /* store the wrapped session key in afpd's session_info struct */
    if (NULL == (sinfo->cryptedkey = malloc(wrap_buff.length))) {
        LOG_UAMS(log_error,
                 "wrap_sessionkey: out of memory trying to allocate %u bytes",
                 wrap_buff.length);
        ret = 1;
    } else {
        /* cryptedkey is binary data */
        memcpy(sinfo->cryptedkey, wrap_buff.value, wrap_buff.length);
        sinfo->cryptedkey_len = wrap_buff.length;
    }

    /* we're done with buffer, release */
    gss_release_buffer(&minor_status, &wrap_buff);
    return ret;
}

/*!
 * @brief Accept the GSS context that the ticket of the client starts, in one
 * step
 *
 * The call uses the default acceptor credential and needs GSS_S_COMPLETE, so
 * a mechanism that asks for another round fails.
 *
 * @param[in,out] context             receives the context
 * @param[in]     ticket_buffer       ticket from the request
 * @param[out]    client_name         receives the client principal
 * @param[out]    authenticator_buff  receives the token for the client
 * @returns 0, or 1 when the context does not complete
 */
static int accept_sec_context(gss_ctx_id_t *context,
                              gss_buffer_desc *ticket_buffer,
                              gss_name_t *client_name,
                              gss_buffer_desc *authenticator_buff)
{
    OM_uint32 major_status = 0, minor_status = 0, flags = 0;
    /* Initialize autheticator buffer. */
    authenticator_buff->length = 0;
    authenticator_buff->value = NULL;
    LOG_LOGINCONT(log_debug,
                  "accepting context (ticketlen: %u)",
                  ticket_buffer->length);
    /*
     * Try to accept the secondary context using the token in ticket_buffer.
     * We don't care about the principals or mechanisms used, nor for the time.
     * We don't act as a proxy either.
     */
    major_status = gss_accept_sec_context(&minor_status,
                                          context,
                                          GSS_C_NO_CREDENTIAL,
                                          ticket_buffer,
                                          GSS_C_NO_CHANNEL_BINDINGS,
                                          client_name,
                                          NULL,
                                          authenticator_buff,
                                          &flags,
                                          NULL,
                                          NULL);

    if (major_status != GSS_S_COMPLETE) {
        log_status("gss_accept_sec_context", major_status, minor_status);
        return 1;
    }

    log_ctx_flags(flags);
    return 0;
}

/*!
 * @brief Encode the authenticator with its 2-byte length, when the reply fits
 * in rbuf
 *
 * @param[out] rbuf           reply block
 * @param[in]  rbufsize       capacity of rbuf
 * @param[out] rbuflen        reply length on return, 0 on failure
 * @param[in]  authenticator  token for the client
 * @returns 0, or 1 when the authenticator does not fit
 */
static int build_gss_reply(char *rbuf, size_t rbufsize, size_t *rbuflen,
                           const gss_buffer_desc *authenticator)
{
    uint16_t auth_len;
    *rbuflen = 0;

    if (authenticator->length > UINT16_MAX ||
            rbufsize < sizeof(auth_len) ||
            authenticator->length > rbufsize - sizeof(auth_len)) {
        LOG_LOGINCONT(log_error, "authenticator does not fit in reply buffer");
        return 1;
    }

    auth_len = htons((uint16_t)authenticator->length);
    memcpy(rbuf, &auth_len, sizeof(auth_len));

    if (authenticator->length != 0) {
        memcpy(rbuf + sizeof(auth_len), authenticator->value,
               authenticator->length);
    }

    *rbuflen = sizeof(auth_len) + authenticator->length;
    return 0;
}

/*!
 * @brief Accept the ticket of the client, take its user name, encrypt the
 * sessionkey, and build the reply
 *
 * @param[in]     obj       session object, unused
 * @param[in]     ibuf      ticket
 * @param[in]     ibuflen   length of the ticket
 * @param[out]    rbuf      reply block
 * @param[in]     rbufsize  capacity of rbuf
 * @param[out]    rbuflen   reply length on return
 * @param[out]    username  receives the user part of the client principal
 * @param[in]     ulen      size of username
 * @param[in,out] sinfo     session info, receives the cryptedkey
 * @returns 0, or nonzero when a step fails
 */
static int do_gss_auth(void *obj _U_,
                       char *ibuf, size_t ibuflen,
                       char *rbuf, size_t rbufsize, size_t *rbuflen,
                       char *username, size_t ulen,
                       struct session_info *sinfo)
{
    OM_uint32 status = 0;
    gss_name_t client_name;
    gss_ctx_id_t context = GSS_C_NO_CONTEXT;
    gss_buffer_desc ticket_buffer, authenticator_buff;
    int ret = 0;
    /*
     * Try to accept the secondary context, using the ticket/token the
     * client sent us. Ticket is stored at current ibuf position.
     * Don't try to release ticket_buffer later, it points into ibuf!
     */
    ticket_buffer.length = ibuflen;
    ticket_buffer.value = ibuf;

    if ((ret = accept_sec_context(&context,
                                  &ticket_buffer,
                                  &client_name,
                                  &authenticator_buff))) {
        return ret;
    }

    log_service_name(context);

    /* We succesfully acquired the secondary context, now get the
       username for afpd and gss_wrap the sessionkey */
    if ((ret = get_client_username(username, ulen, &client_name))) {
        goto cleanup_client_name;
    }

    if ((ret = wrap_sessionkey(context, sinfo))) {
        goto cleanup_client_name;
    }

    /* Authenticated, construct the reply using:
     * authenticator length (uint16_t)
     * authenticator
     */
    ret = build_gss_reply(rbuf, rbufsize, rbuflen, &authenticator_buff);
cleanup_client_name:
    gss_release_name(&status, &client_name);
    gss_release_buffer(&status, &authenticator_buff);
    gss_delete_sec_context(&status, &context, NULL);
    return ret;
}

/* -------------------------- */

/*!
 * @brief Answer a Kerberos login with the 2-byte login ID 1
 *
 * Nothing that the client sent so far is trustworthy, since the signed ticket
 * comes with FPLoginCont. Apple returns 1 as well.
 *
 * @param[in]  obj      session object, unused
 * @param[out] uam_pwd  unused
 * @param[in]  ibuf     UAM data of the request, unused
 * @param[in]  ibuflen  length of ibuf, unused
 * @param[out] rbuf     reply block
 * @param[out] rbuflen  reply length on return
 * @returns AFPERR_AUTHCONT
 */
static int gss_login(void *obj _U_,
                     struct passwd **uam_pwd _U_,
                     char *ibuf _U_, size_t ibuflen _U_,
                     char *rbuf, size_t *rbuflen)
{
    *rbuflen = 0;
    /* The reply contains a two-byte ID value - note
     * that Apple's implementation seems to always return 1 as well
     */
    uint16_t temp16 = htons(1);
    memcpy(rbuf, &temp16, sizeof(temp16));
    *rbuflen += sizeof(temp16);
    return AFPERR_AUTHCONT;
}

/*!
 * @brief Authenticate a Kerberos login with the ticket of FPLoginCont
 *
 * The request holds a byte that is always 0, the login ID, and a
 * NUL-terminated user name that the call ignores. Padding to an even length
 * and the ticket with its 2-byte length follow. The user of the session
 * comes from the client principal, without its realm and instance, through
 * uam_getname. That user has to pass uam_checkuser. The reply holds the
 * authenticator for the client.
 *
 * @param[in]     obj      session object
 * @param[out]    uam_pwd  receives the user entry after a successful login
 * @param[in]     ibuf     UAM data of the request
 * @param[in]     ibuflen  length of ibuf
 * @param[out]    rbuf     reply block
 * @param[in,out] rbuflen  reply buffer capacity on entry, reply length on
 *                         return
 * @returns AFP_OK, AFPERR_PARAM for a malformed request, AFPERR_NOTAUTH for an
 *          unknown or refused user, or AFPERR_MISC when the ticket fails
 */
static int gss_logincont(void *obj,
                         struct passwd **uam_pwd,
                         char *ibuf, size_t ibuflen,
                         char *rbuf, size_t *rbuflen)
{
    struct passwd *pwd = NULL;
    uint16_t login_id;
    char *username;
    uint16_t ticket_len;
    const char *p;
    const char *username_end;
    size_t rblen;
    const size_t rbufsize = *rbuflen;
    size_t username_len;
    size_t userlen;
    struct session_info *sinfo;
    /* Apple's AFP 3.1 documentation specifies that this command
     * takes the following format:
     * pad (byte)
     * id returned in LoginExt response (uint16_t)
     * username (format unspecified)
     *   padded, when necessary, to end on an even boundary
     * ticket length (uint16_t)
     * ticket
     */
    /* Observation of AFP clients in the wild indicate that the actual
     * format of this request is as follows:
     * pad (byte) [consumed before login_ext is called]
     * ?? (byte) - always observed to be 0
     * id returned in LoginExt response (uint16_t)
     * username, encoding unspecified, null terminated C string,
     *   padded when the terminating null is an even numbered byte.
     *   The packet is formated such that the username begins on an
     *   odd numbered byte. E.g. if the username is 3 characters and the
     *   terminating null makes 4, expect to pad the the result.
     *   The encoding of this string is unknown.
     * ticket length (uint16_t)
     * ticket
     */
    rblen = *rbuflen = 0;

    if (ibuflen < 1 + sizeof(login_id)) {
        LOG_LOGINCONT(log_info, "received incomplete packet");
        return AFPERR_PARAM;
    }

    ibuf++, ibuflen--; /* ?? */
    /* 2 byte ID from LoginExt -- always '00 01' in this implementation */
    memcpy(&login_id, ibuf, sizeof(login_id));
    ibuf += sizeof(login_id), ibuflen -= sizeof(login_id);
    login_id = ntohs(login_id);

    /* get the username buffer from apfd */
    if (uam_afpserver_option(obj, UAM_OPTION_USERNAME, &username, &userlen) < 0) {
        return AFPERR_MISC;
    }

    /* get the session_info structure from afpd. We need the session key */
    if (uam_afpserver_option(obj, UAM_OPTION_SESSIONINFO, &sinfo, NULL) < 0) {
        return AFPERR_MISC;
    }

    if (sinfo->sessionkey == NULL || sinfo->sessionkey_len == 0) {
        /* Should never happen. Most likely way too old afpd version */
        LOG_LOGINCONT(log_error, "internal error: afpd's sessionkey not set");
        return AFPERR_MISC;
    }

    /* We skip past the 'username' parameter because all that matters is the ticket */
    p = ibuf;
    username_end = memchr(p, '\0', ibuflen);

    if (username_end == NULL) {
        LOG_LOGINCONT(log_info, "unterminated username");
        return AFPERR_PARAM;
    }

    username_len = (size_t)(username_end - p) + 1;
    ibuf += username_len;
    ibuflen -= username_len;

    if (username_len % 2) {
        /* deal with potential padding */
        if (ibuflen < 1) {
            LOG_LOGINCONT(log_info, "missing username padding");
            return AFPERR_PARAM;
        }

        ibuf++, ibuflen--;
    }

    if (ibuflen < sizeof(ticket_len)) {
        LOG_LOGINCONT(log_info, "missing ticket length");
        return AFPERR_PARAM;
    }

    LOG_LOGINCONT(log_debug, "ignored client username of %zu bytes",
                  username_len - 1);
    /* get the length of the ticket the client sends us */
    memcpy(&ticket_len, ibuf, sizeof(ticket_len));
    ibuf += sizeof(ticket_len);
    ibuflen -= sizeof(ticket_len);
    ticket_len = ntohs(ticket_len);

    /* a little bounds checking */
    if (ticket_len > ibuflen) {
        LOG_LOGINCONT(log_info,
                      "invalid ticket length (%u > %zu)",
                      ticket_len, ibuflen);
        return AFPERR_PARAM;
    }

    /* now try to authenticate */
    if (do_gss_auth(obj, ibuf, ticket_len, rbuf, rbufsize, &rblen,
                    username, userlen, sinfo)) {
        LOG_LOGINCONT(log_info, "do_gss_auth() failed");
        *rbuflen = 0;
        return AFPERR_MISC;
    }

    /* We use the username we got back from the gssapi client_name.
       Should we compare this to the username the client sent in the clear?
       We know the character encoding of the cleartext username (UTF8), what
       encoding is the gssapi name in? */
    if ((pwd = uam_getname(obj, username, userlen)) == NULL) {
        LOG_LOGINCONT(log_info, "uam_getname() failed for %s", username);
        return AFPERR_NOTAUTH;
    }

    if (uam_checkuser(obj, pwd) < 0) {
        LOG_LOGINCONT(log_info, "`%s'' not a valid user", username);
        return AFPERR_NOTAUTH;
    }

    *rbuflen = rblen;
    *uam_pwd = pwd;
    return AFP_OK;
}

/*!
 * @brief End a Kerberos login, which keeps no state
 */
static void gss_logout(void)
{
}

/*!
 * @brief Answer a Kerberos FPLoginExt as gss_login does, ignoring the user name
 *
 * @param[in]  obj      session object
 * @param[in]  uname    user name field of the request, unused
 * @param[out] uam_pwd  unused
 * @param[in]  ibuf     UAM data of the request
 * @param[in]  ibuflen  length of ibuf
 * @param[out] rbuf     reply block
 * @param[out] rbuflen  reply length on return
 * @returns AFPERR_AUTHCONT
 */
static int gss_login_ext(void *obj,
                         char *uname _U_,
                         struct passwd **uam_pwd,
                         char *ibuf, size_t ibuflen,
                         char *rbuf, size_t *rbuflen)
{
    return gss_login(obj, uam_pwd, ibuf, ibuflen, rbuf, rbuflen);
}

/*!
 * @brief Store the service principal for the directory names of FPGetSrvrInfo
 *
 * The buffer holds 1 principal: a count byte of 1, a length byte, and the
 * name without a NUL.
 *
 * @param[in,out] obj        AFP object, receives k5principal and
 *                           k5principal_buflen
 * @param[in]     principal  principal name, up to 255 bytes
 * @returns 0, or -1 for a longer name or a failed malloc
 */
static int set_principal(AFPObj *obj, char *principal)
{
    size_t len = strlen(principal);

    if (len > 255) {
        LOG(log_error, logtype_afpd, "set_principal: principal '%s' too long (max=255)",
            principal, len);
        return -1;
    }

    /* We store: 1 byte number principals (1) + 1 byte principal name length + zero terminated principal */
    if ((obj->options.k5principal = malloc(len + 3)) == NULL) {
        LOG(log_error, logtype_afpd, "set_principal: OOM");
        return -1;
    }

    LOG(log_info, logtype_afpd, "Using AFP Kerberos service principal name: %s",
        principal);
    obj->options.k5principal[0] = 1;
    obj->options.k5principal[1] = (unsigned char)len;
    obj->options.k5principal_buflen = len + 2;
    strncpy(obj->options.k5principal + 2, principal, len);
    return 0;
}

/*!
 * @brief Pick the service principal of the Kerberos UAM and store it in the AFP
 * options
 *
 * With Kerberos and all 3 of k5 service, fqdn, and k5 realm in afp.conf, the
 * principal comes from them. It has to be in the default keytab. Without them
 * the first keytab entry serves. A build without the Kerberos library composes
 * `service/fqdn@realm` from the 3 options, which it then needs.
 *
 * @param[in,out] obj  AFP object with the options
 * @returns 0, or -1 without a usable principal
 */
static int gss_create_principal(AFPObj *obj)
{
    int rv = -1;
#ifdef HAVE_KERBEROS
    krb5_context context;
    krb5_error_code ret;
    const char *error_msg;
    krb5_keytab keytab;
    krb5_keytab_entry entry;
    krb5_principal service_principal;
    char *principal;
    krb5_kt_cursor cursor;

    if (krb5_init_context(&context)) {
        LOG(log_error, logtype_afpd,
            "gss_create_principal: failed to initialize a krb5_context");
        goto exit;
    }

    if ((ret = krb5_kt_default(context, &keytab))) {
        goto krb5_error;
    }

    if (obj->options.k5service && obj->options.fqdn && obj->options.k5realm) {
        LOG(log_debug, logtype_afpd,
            "gss_create_principal: using service principal specified in options");

        if ((ret = krb5_build_principal(context,
                                        &service_principal,
                                        strlen(obj->options.k5realm),
                                        obj->options.k5realm,
                                        obj->options.k5service,
                                        obj->options.fqdn,
                                        NULL))) {
            goto krb5_error;
        }

        if ((ret = krb5_kt_get_entry(context,
                                     keytab,
                                     service_principal,
                                     /* kvno - wildcard */
                                     0,
                                     /* enctype - wildcard */
                                     0,
                                     &entry)) == KRB5_KT_NOTFOUND) {
            krb5_unparse_name(context, service_principal, &principal);
            LOG(log_error, logtype_afpd,
                "gss_create_principal: specified service principal '%s' not found in keytab",
                principal);
#ifdef HAVE_KRB5_FREE_UNPARSED_NAME
            krb5_free_unparsed_name(context, principal);
#else
            krb5_xfree(principal);
#endif
            goto krb5_cleanup;
        }

        krb5_free_principal(context, service_principal);

        if (ret) {
            goto krb5_error;
        }
    } else {
        LOG(log_debug, logtype_afpd,
            "gss_create_principal: using first entry from keytab as service principal");

        if ((ret = krb5_kt_start_seq_get(context, keytab, &cursor))) {
            goto krb5_error;
        }

        ret = krb5_kt_next_entry(context, keytab, &entry, &cursor);
        krb5_kt_end_seq_get(context, keytab, &cursor);

        if (ret) {
            goto krb5_error;
        }
    }

    krb5_unparse_name(context, entry.principal, &principal);
#ifdef HAVE_KRB5_FREE_KEYTAB_ENTRY_CONTENTS
    krb5_free_keytab_entry_contents(context, &entry);
#elif defined(HAVE_KRB5_KT_FREE_ENTRY)
    krb5_kt_free_entry(context, &entry);
#endif
    set_principal(obj, principal);
    free(principal);
    rv = 0;
    goto krb5_cleanup;
krb5_error:

    if (ret) {
        error_msg = krb5_get_error_message(context, ret);
        LOG(log_note, logtype_afpd, "Can't get principal from default keytab: %s",
            (char *)error_msg);
#ifdef HAVE_KRB5_FREE_ERROR_MESSAGE
        krb5_free_error_message(context, error_msg);
#else
        krb5_xfree(error_msg);
#endif
    }

krb5_cleanup:
    krb5_kt_close(context, keytab);
    krb5_free_context(context);
#else /* ! HAVE_KERBEROS */

    if (!obj->options.k5service || !obj->options.fqdn || !obj->options.k5realm) {
        goto exit;
    }

    char principal[255];
    size_t len _U_ = snprintf(principal, sizeof(principal), "%s/%s@%s",
                              obj->options.k5service, obj->options.fqdn, obj->options.k5realm);
    (void)set_principal(obj, principal);
    rv = 0;
#endif /* HAVE_KERBEROS */
exit:
    return rv;
}

/*!
 * @brief Pick the service principal and register the Client Krb v2 login
 *
 * @param[in] handle  AFP object
 * @param[in] path    path of the module
 * @returns 0, or -1 without a principal or when the registration fails
 */
static int uam_setup(void *handle, const char *path)
{
    AFPObj *obj = (AFPObj *)handle;

    if (gss_create_principal(obj) != 0) {
        return -1;
    }

    return uam_register(UAM_SERVER_LOGIN_EXT, path, "Client Krb v2",
                        gss_login, gss_logincont, gss_logout, gss_login_ext);
}

/*!
 * @brief Unregister the Client Krb v2 login
 */
static void uam_cleanup(void)
{
    uam_unregister(UAM_SERVER_LOGIN_EXT, "Client Krb v2");
}

UAM_MODULE_EXPORT struct uam_export uams_gss = {
    UAM_MODULE_SERVER,
    UAM_MODULE_VERSION,
    uam_setup,
    uam_cleanup
};
