/*
 * Copyright (C) 2010 Mark Williams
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

/*
 * for every detected filesystem change a UDP packet is sent to an arbitrary list
 * of listeners. Each packet contains unix path of modified filesystem element,
 * event reason, and a consecutive event id (32 bit). Technically we are UDP client and are sending
 * out packets synchronuosly as they are created by the afp functions. This should not affect
 * performance measurably. The only delaying calls occur during initialization, if we have to
 * resolve non-IP hostnames to IP. All numeric data inside the packet is network byte order, so use
 * ntohs / ntohl to resolve length and event id. Ideally a listener receives every packet with
 * no gaps in event ids, starting with event id 1 and mode FCE_CONN_START followed by
 * data events from id 2 up to 0xFFFFFFFF, followed by 0 to 0xFFFFFFFF and so on.
 *
 * A gap or not starting with 1 mode FCE_CONN_START or receiving mode FCE_CONN_BROKEN means that
 * the listener has lost at least one filesystem event
 */

/*!
 * @file
 * @brief Event coalescing for the file change event (FCE) API
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <time.h>

#include <atalk/adouble.h>
#include <atalk/afp.h>
#include <atalk/cnid.h>
#include <atalk/fce_api.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/unix.h>
#include <atalk/util.h>
#include <atalk/vfs.h>

#include "desktop.h"
#include "directory.h"

/* ONLY USED IN THIS FILE */
#include "fce_api_internal.h"

#include "file.h"
#include "fork.h"
#include "volume.h"



/* We store our connection data here */
static uint32_t coalesce = 0;
static struct fce_history fce_history_list[FCE_HISTORY_LEN];

/*!
 * @brief Return the milliseconds from one time to a later one
 *
 * @param[in] tv1  earlier time
 * @param[in] tv2  later time
 * @returns tv2 minus tv1 in milliseconds, with the microseconds truncated
 */
static long get_ms_difftime(struct timeval *tv1, struct timeval *tv2)
{
    unsigned long s = tv2->tv_sec - tv1->tv_sec;
    long us = tv2->tv_usec - tv1->tv_usec;
    return s * 1000 + us / 1000;
}

/******************************************************************************
 * Public functions follow
 ******************************************************************************/

/*!
 * @brief Clear the event history that coalescing compares against
 */
void fce_initialize_history(void)
{
    for (int i = 0; i < FCE_HISTORY_LEN; i++) {
        memset(&fce_history_list[i], 0, sizeof(fce_history_list[i]));
    }
}

/*!
 * @brief Decide whether the fce coalesce option drops an event
 *
 * Coalescing assumes a listener that tracks events per directory, and it
 * spares that listener the events of objects inside a reported directory.
 * The history keeps the last FCE_HISTORY_LEN events that passed, each for
 * MAX_COALESCE_TIME_MS ms. A large tree or file can take longer than that.
 *
 * Create coalescing drops every file create, since a file modify follows it.
 * It also drops every event under a directory created within the window.
 * Delete coalescing drops a delete under any path in the history. Both tests
 * compare path prefixes as strings. An event that passes enters the history.
 *
 * @param[in] event  event code
 * @param[in] path   path of the event
 * @returns true when the event drops out
 */
bool fce_handle_coalescation(int event, const char *path)
{
    /* These two are used to eval our next index in history */
    /* the history is unsorted, speed should not be a problem, length is 10 */
    unsigned long oldest_entry = (unsigned long)((long) -1);
    int oldest_entry_idx = -1;
    struct timeval tv;

    if (coalesce == 0) {
        return false;
    }

    /* After a file creation *ALWAYS* a file modification is produced */
    if ((event == FCE_FILE_CREATE) && (coalesce & FCE_COALESCE_CREATE)) {
        return true;
    }

    /* get timestamp */
    gettimeofday(&tv, 0);

    /* Now detect events in the very near history */
    for (int i = 0; i < FCE_HISTORY_LEN; i++) {
        struct fce_history *fh = &fce_history_list[i];

        /* Not inited ? */
        if (fh->fce_h_tv.tv_sec == 0) {
            /* we can use it for new elements */
            oldest_entry = 0;
            oldest_entry_idx = i;
            continue;
        }

        /* Too old ? */
        if (get_ms_difftime(&fh->fce_h_tv, &tv) > MAX_COALESCE_TIME_MS) {
            /* Invalidate entry */
            fh->fce_h_tv.tv_sec = 0;
            oldest_entry = 0;
            oldest_entry_idx = i;
            continue;
        }

        /* If we find a parent dir wich was created we are done */
        if ((coalesce & FCE_COALESCE_CREATE) && (fh->fce_h_event == FCE_DIR_CREATE)) {
            /* Parent dir ? */
            if (!strncmp(fh->fce_h_path, path, strlen(fh->fce_h_path))) {
                return true;
            }
        }

        /* If we find a parent dir we should be DELETED we are done */
        if ((coalesce & FCE_COALESCE_DELETE)
                && (event == FCE_FILE_DELETE || event == FCE_DIR_DELETE)) {
            /* Parent dir ? */
            if (!strncmp(fh->fce_h_path, path, strlen(fh->fce_h_path))) {
                return true;
            }
        }

        /* Detect oldest entry for next new entry */
        if (oldest_entry_idx == -1 || fh->fce_h_tv.tv_sec < oldest_entry) {
            oldest_entry = fh->fce_h_tv.tv_sec;
            oldest_entry_idx = i;
        }
    }

    /* We have a new entry for the history, register it */
    fce_history_list[oldest_entry_idx].fce_h_tv = tv;
    fce_history_list[oldest_entry_idx].fce_h_event = event;
    strncpy(fce_history_list[oldest_entry_idx].fce_h_path, path, MAXPATHLEN);
    /* we have to handle this event */
    return false;
}

/*!
 * @brief Set event coalescing from the fce coalesce option
 *
 * The option lists all, delete, or create, separated by commas. The last
 * known name in the list decides, so delete and create together need all.
 *
 * @param[in] opt  option value
 * @returns AFP_OK, AFPERR_PARAM for NULL, or AFPERR_MISC when the copy fails
 */
int fce_set_coalesce(const char *opt)
{
    char *e;
    char *p;

    if (opt == NULL) {
        return AFPERR_PARAM;
    }

    if ((e = strdup(opt)) == NULL) {
        return AFPERR_MISC;
    }

    /* a reload replaces the setting */
    coalesce = 0;

    for (p = strtok(e, ","); p; p = strtok(NULL, ",")) {
        if (strcmp(p, "all") == 0) {
            coalesce = FCE_COALESCE_ALL;
        } else if (strcmp(p, "delete") == 0) {
            coalesce = FCE_COALESCE_DELETE;
        } else if (strcmp(p, "create") == 0) {
            coalesce = FCE_COALESCE_CREATE;
        }
    }

    free(e);
    return AFP_OK;
}




