/*
 * Copyright (C) 2006 Daniel S. Haischt <daniel.haischt@gmail.com>
 * Copyright (C) 2012 Lee Essen <lee.essen@nowonline.co.uk>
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
 * @brief mDNS based Zeroconf support
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#ifdef HAVE_MDNS

#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <atalk/logger.h>
#include <atalk/netatalk_conf.h>
#include <atalk/unicode.h>
#include <atalk/util.h>

#include "afp_mdns.h"
#include "afp_zeroconf.h"

/*
 * We'll store all the DNSServiceRef's here so that we can
 * deallocate them later
 */
static DNSServiceRef   *svc_refs = NULL;
static int             svc_ref_count = 0;
static pthread_t       poller;

/*!
 * @brief Set a TXT record entry to a value formatted with vasprintf
 *
 * @param[in,out] rec  TXT record
 * @param[in]     key  entry name
 * @param[in]     fmt  printf format of the value
 * @param[in]     ...  format arguments
 * @returns 0, or -1 when the format or TXTRecordSetValue fails
 */
int TXTRecordPrintf(TXTRecordRef *rec, const char *key, const char *fmt, ...)
{
    int ret = 0;
    char *str;
    va_list ap;
    va_start(ap, fmt);

    if (0 > vasprintf(&str, fmt, ap)) {
        va_end(ap);
        return -1;
    }

    va_end(ap);

    if (kDNSServiceErr_NoError != TXTRecordSetValue(rec, key, strlen(str), str)) {
        ret = -1;
    }

    free(str);
    return ret;
}

/*!
 * @brief Set a TXT record entry, named with an int, to a value formatted with
 * vasprintf
 *
 * The adisk record uses it for the dk0, dk1, and later entries of the volumes.
 *
 * @param[in,out] rec      TXT record
 * @param[in]     key_fmt  printf format of the entry name, with one int
 * @param[in]     key_var  int for key_fmt
 * @param[in]     fmt      printf format of the value
 * @param[in]     ...      format arguments
 * @returns 0, or -1 when a format or TXTRecordSetValue fails
 */
int TXTRecordKeyPrintf(TXTRecordRef *rec, const char *key_fmt, int key_var,
                       const char *fmt, ...)
{
    int ret = 0;
    char *key = NULL, *str = NULL;
    va_list ap;

    if (0 > asprintf(&key, key_fmt, key_var)) {
        return -1;
    }

    va_start(ap, fmt);

    if (0 > vasprintf(&str, fmt, ap)) {
        va_end(ap);
        ret = -1;
        goto exit;
    }

    va_end(ap);

    if (kDNSServiceErr_NoError != TXTRecordSetValue(rec, key, strlen(str), str)) {
        ret = -1;
        goto exit;
    }

exit:

    if (str) {
        free(str);
    }

    if (key) {
        free(key);
    }

    return ret;
}

static struct pollfd *fds;

/*!
 * @brief Poll the sockets of the registered services and run their callbacks
 *
 * The thread watches every service socket for input and runs
 * DNSServiceProcessResult on it. It ends when poll fails, EINTR included.
 *
 * @param[in] arg  unused
 * @returns NULL
 */
static void *polling_thread(void *arg _U_)
{
    /* First we loop through getting the filehandles and adding them to our poll, we
     * need to allocate our pollfd's */
    DNSServiceErrorType error;
    fds = calloc(svc_ref_count, sizeof(struct pollfd));
    assert(fds);

    for (int i = 0; i < svc_ref_count; i++) {
        int fd = DNSServiceRefSockFD(svc_refs[i]);
        fds[i].fd = fd;
        fds[i].events = POLLIN;
    }

    /* Now we can poll and process the results... */
    while (poll(fds, svc_ref_count, -1) > 0) {
        for (int i = 0; i < svc_ref_count; i++) {
            if (fds[i].revents & POLLIN) {
                error = DNSServiceProcessResult(svc_refs[i]);
            }
        }
    }

    return NULL;
}

/*!
 * @brief Log a failed registration, as the DNSServiceRegister callback
 *
 * A failure leaves nothing to retry, so the call only logs it.
 *
 * @param[in] sdRef      service reference, unused
 * @param[in] flags      flags, unused
 * @param[in] errorCode  result of the registration
 * @param[in] name       service name
 * @param[in] regtype    service type
 * @param[in] domain     domain
 * @param[in] context    unused
 */
static void RegisterReply(DNSServiceRef sdRef _U_, DNSServiceFlags flags _U_,
                          DNSServiceErrorType errorCode,
                          const char *name, const char *regtype, const char *domain, void *context _U_)
{
    if (errorCode != kDNSServiceErr_NoError) {
        LOG(log_error, logtype_afpd, "Failed to register mDNS service: %s%s%s: code=%d",
            name, regtype, domain, errorCode);
    }
}

/*!
 * This function unregisters anything we have already
 * registered and frees associated memory
 */
static void unregister_stuff(void)
{
    pthread_cancel(poller);

    for (int i = 0; i < svc_ref_count; i++) {
        close(fds[i].fd);
    }

    free(fds);
    fds = NULL;

    if (svc_refs) {
        for (int i = 0; i < svc_ref_count; i++) {
            DNSServiceRefDeallocate(svc_refs[i]);
        }

        free(svc_refs);
        svc_refs = NULL;
        svc_ref_count = 0;
    }
}

/*!
 * @brief Register the AFP service, the Time Machine volumes, and the device
 * model with mDNSResponder
 *
 * An earlier registration goes first. The AFP service goes out under the
 * server name, or the host name without one. Time Machine volumes go into
 * the TXT record of an adisk service, each with its volume UUID when it has
 * one. The mimic model adds a device-info service on port 9. A thread then
 * polls the service sockets.
 *
 * @param[in] obj  AFP object with the options
 */
static void register_stuff(const AFPObj *obj)
{
    uint                                        port;
    const struct vol                *volume;
    char                                        name[MAXINSTANCENAMELEN + 1];
    DNSServiceErrorType         error;
    TXTRecordRef                        txt_adisk;
    TXTRecordRef                        txt_devinfo;
    char                                        tmpname[256];

    /* If we had already registered, then we will unregister and re-register */
    if (svc_refs) {
        unregister_stuff();
    }

    /* Register our service, prepare the TXT record */
    TXTRecordCreate(&txt_adisk, 0, NULL);

    if (0 > TXTRecordPrintf(&txt_adisk, "sys", "waMa=0,adVF=0x100")) {
        LOG(log_error, logtype_afpd, "Could not create Zeroconf TXTRecord for sys");
        goto fail;
    }

    /* Build AFP volumes list */
    int i = 0;

    for (volume = getvolumes(); volume; volume = volume->v_next) {
        if (convert_string(CH_UCS2, CH_UTF8_MAC, volume->v_u8mname, -1, tmpname,
                           255) <= 0) {
            LOG(log_error, logtype_afpd,
                "Could not set Zeroconf volume name for TimeMachine");
            goto fail;
        }

        if (volume->v_flags & AFPVOL_TM) {
            if (volume->v_uuid) {
                LOG(log_info, logtype_afpd,
                    "Registering volume '%s' with UUID: '%s' for TimeMachine",
                    volume->v_localname, volume->v_uuid);

                if (0 > TXTRecordKeyPrintf(&txt_adisk, "dk%u", i++, "adVN=%s,adVF=0xa1,adVU=%s",
                                           tmpname, volume->v_uuid)) {
                    LOG(log_error, logtype_afpd, "Could not set Zeroconf TXTRecord for dk%u", i);
                    goto fail;
                }
            } else {
                LOG(log_warning, logtype_afpd,
                    "Registering volume '%s' for TimeMachine. But UUID is invalid.",
                    volume->v_localname);

                if (0 > TXTRecordKeyPrintf(&txt_adisk, "dk%u", i++, "adVN=%s,adVF=0xa1",
                                           tmpname)) {
                    LOG(log_error, logtype_afpd, "Could not set Zeroconf TXTRecord for dk%u", i);
                    goto fail;
                }
            }
        }
    }

    /* Allocate the memory to store our service refs */
    svc_refs = calloc(svc_ref_count, sizeof(DNSServiceRef));
    assert(svc_refs);
    svc_ref_count = 0;
    port = atoi(obj->options.port);

    if (obj->options.servername) {
        if (convert_string(obj->options.unixcharset,
                           CH_UTF8,
                           obj->options.servername,
                           -1,
                           name,
                           MAXINSTANCENAMELEN) <= 0) {
            LOG(log_error, logtype_afpd, "Could not set Zeroconf instance name: %s",
                obj->options.servername);
            goto fail;
        }
    } else {
        if (convert_string(obj->options.unixcharset,
                           CH_UTF8,
                           obj->options.hostname,
                           -1,
                           name,
                           MAXINSTANCENAMELEN) <= 0) {
            LOG(log_error, logtype_afpd, "Could not set Zeroconf instance name: %s",
                obj->options.hostname);
            goto fail;
        }
    }

    error = DNSServiceRegister(&svc_refs[svc_ref_count++],
                               /* no flags */
                               0,
                               /* all network interfaces */
                               0,
                               name,
                               AFP_DNS_SERVICE_TYPE,
                               /* default domains */
                               "",
                               /* default host name */
                               NULL,
                               htons(port),
                               /* length of TXT */
                               0,
                               /* no TXT */
                               NULL,
                               /* callback */
                               RegisterReply,
                               /* no context */
                               NULL);

    if (error != kDNSServiceErr_NoError) {
        LOG(log_error, logtype_afpd, "Failed to add service: %s, error=%d",
            AFP_DNS_SERVICE_TYPE, error);
        svc_ref_count--;
        goto fail;
    }

    if (i) {
        error = DNSServiceRegister(&svc_refs[svc_ref_count++],
                                   /* no flags */
                                   0,
                                   /* all network interfaces */
                                   0,
                                   name,
                                   ADISK_SERVICE_TYPE,
                                   /* default domains */
                                   "",
                                   /* default host name */
                                   NULL,
                                   htons(port),
                                   TXTRecordGetLength(&txt_adisk),
                                   TXTRecordGetBytesPtr(&txt_adisk),
                                   /* callback */
                                   RegisterReply,
                                   /* no context */
                                   NULL);

        if (error != kDNSServiceErr_NoError) {
            LOG(log_error, logtype_afpd, "Failed to add service: %s, error=%d",
                ADISK_SERVICE_TYPE, error);
            svc_ref_count--;
            goto fail;
        }
    }

    if (obj->options.mimicmodel) {
        LOG(log_info, logtype_afpd, "Registering server as model '%s'",
            obj->options.mimicmodel);
        TXTRecordCreate(&txt_devinfo, 0, NULL);

        if (0 > TXTRecordPrintf(&txt_devinfo, "model", obj->options.mimicmodel)) {
            LOG(log_error, logtype_afpd, "Could not create Zeroconf TXTRecord for model");
            goto fail;
        }

        error = DNSServiceRegister(&svc_refs[svc_ref_count++],
                                   /* no flags */
                                   0,
                                   /* all network interfaces */
                                   0,
                                   name,
                                   DEV_INFO_SERVICE_TYPE,
                                   /* default domains */
                                   "",
                                   /* default host name */
                                   NULL,
                                   /*
                                    * We would probably use port 0 zero, but we can't, from man DNSServiceRegister:
                                    *   "A value of 0 for a port is passed to register placeholder services.
                                    *    Place holder services are not found  when browsing, but other
                                    *    clients cannot register with the same name as the placeholder service."
                                    * We therefor use port 9 which is used by the adisk service type.
                                    */
                                   htons(9),
                                   TXTRecordGetLength(&txt_devinfo),
                                   TXTRecordGetBytesPtr(&txt_devinfo),
                                   /* callback */
                                   RegisterReply,
                                   /* no context */
                                   NULL);
        TXTRecordDeallocate(&txt_devinfo);

        if (error != kDNSServiceErr_NoError) {
            LOG(log_error, logtype_afpd, "Failed to add service: %s, error=%d",
                DEV_INFO_SERVICE_TYPE, error);
            svc_ref_count--;
            goto fail;
        }
    } /* if (config->obj.options.mimicmodel) */

    /*
     * Now we can create the thread that will poll for the results
     * and handle the calling of the callbacks
     */
    if (pthread_create(&poller, NULL, polling_thread, NULL) != 0) {
        LOG(log_error, logtype_afpd, "Unable to start mDNS polling thread");
        goto fail;
    }

fail:
    TXTRecordDeallocate(&txt_adisk);
    return;
}

/************************************************************************
 * Public funcions
 ************************************************************************/

/*!
 * @brief Register the AFP services with mDNSResponder and start the polling
 * thread
 *
 * @param[in] obj  AFP object with the options
 */
void md_zeroconf_register(const AFPObj *obj)
{
    int error _U_;
    register_stuff(obj);
    return;
}

/*!
 * @brief Cancel the polling thread and withdraw the mDNS services
 *
 * The call cancels the polling thread, so the caller has to run outside it.
 *
 * @returns 0
 */
int md_zeroconf_unregister(void)
{
    unregister_stuff();
    return 0;
}

#endif /* USE_MDNS */
