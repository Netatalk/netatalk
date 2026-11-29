/*
 * Copyright (C) 1998 Adrian Sun (asun@cobalt.com)
 *
 * Permission to use, copy, modify, and distribute this software and
 * its documentation for any purpose and without fee is hereby granted,
 * provided that the above copyright notice appears in all copies and
 * that both that copyright notice and this permission notice appear
 * in supporting documentation. This software is supplied as is
 * without expressed or implied warranties of any kind.
 *
 * Copyright (C) 1990,1991 Regents of The University of Michigan.
 * All rights reserved. See COPYRIGHT.
 */

/*!
 * @file
 * @brief Date entries of an AppleDouble
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <errno.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include <atalk/adouble.h>
#include <atalk/logger.h>

/*!
 * @brief Convert an AFP date-time value between local time and UTC
 *
 * AD_DATE_START, the earliest AFP date, passes through unchanged. The
 * conversion to UTC can be an hour off during the transition to or from
 * daylight saving time.
 *
 * @param[in,out] aint_p      AFP date-time to convert, replaced by the result
 * @param[in]     offset_dir  TO_LOCALTIME or TO_UTC
 * @returns 0 on success, -1 when the time conversion fails
 */
int set_utc_offset(uint32_t *aint_p, ad_time_offset_dir_t offset_dir)
{
    /* If we somehow pass the earliest AFP date-time available, just exit. */
    if (*aint_p == AD_DATE_START) {
        return 0;
    }

    struct timeval tv;

    tv.tv_sec = AD_DATE_TO_UNIX(*aint_p);
    tv.tv_usec = 0;
    struct tm tm;

    if (offset_dir == TO_LOCALTIME) {
        if (localtime_r(&tv.tv_sec, &tm) == NULL) {
            LOG(log_error, logtype_default, "set_utc_offset: localtime_r: %s",
                strerror(errno));
            return -1;
        }

        tv.tv_sec = timegm(&tm);
        *aint_p = AD_DATE_FROM_UNIX(tv.tv_sec);
    } else {
        /*
         * This won't work reliably during the transition to/from DST.
         * The timestamp may be a hour off during the transistion back
         * to standard time at 0200 hours.
         */
        if (gmtime_r(&tv.tv_sec, &tm) == NULL) {
            LOG(log_error, logtype_default, "set_utc_offset: gmtime_r: %s",
                strerror(errno));
            return -1;
        }

        tm.tm_isdst = -1;
        tv.tv_sec = mktime(&tm);
        *aint_p = AD_DATE_FROM_UNIX(tv.tv_sec);
    }

    return 0;
}

/*!
 * @brief Store a date in the AppleDouble file dates entry
 *
 * @param[in,out] ad       AppleDouble with its metadata loaded
 * @param[in]     dateoff  AD_DATE_CREATE, AD_DATE_MODIFY, AD_DATE_BACKUP, or
 *                         AD_DATE_ACCESS, plus AD_DATE_UNIX when date is a Unix
 *                         time
 * @param[in]     date     date to store, a Unix time when dateoff carries
 *                         AD_DATE_UNIX
 * @returns 0, or -1 when the entry is missing or dateoff is out of range
 */
int ad_setdate(struct adouble *ad,
               unsigned int dateoff, uint32_t date)
{
    int xlate = (dateoff & AD_DATE_UNIX);
    char *ade = NULL;
    dateoff &= AD_DATE_MASK;

    if (xlate) {
        date = AD_DATE_FROM_UNIX(date);
    }

    if (!ad_getentryoff(ad, ADEID_FILEDATESI) || !ad_entry(ad, ADEID_FILEDATESI)) {
        return -1;
    }

    if (dateoff > AD_DATE_ACCESS) {
        return -1;
    }

    ade = ad_entry(ad, ADEID_FILEDATESI);

    if (ade == NULL) {
        return -1;
    }

    memcpy(ade + dateoff, &date, sizeof(date));
    return 0;
}

/*!
 * @brief Read a date from the AppleDouble file dates entry
 *
 * @param[in]  ad       AppleDouble with its metadata loaded
 * @param[in]  dateoff  AD_DATE_CREATE, AD_DATE_MODIFY, AD_DATE_BACKUP, or
 *                      AD_DATE_ACCESS, plus AD_DATE_UNIX to receive a Unix time
 * @param[out] date     receives the date
 * @returns 0, or -1 when the entry is missing or dateoff is out of range
 */
int ad_getdate(const struct adouble *ad,
               unsigned int dateoff, uint32_t *date)
{
    int xlate = (dateoff & AD_DATE_UNIX);
    char *ade = NULL;
    dateoff &= AD_DATE_MASK;

    if (!ad_getentryoff(ad, ADEID_FILEDATESI) || !ad_entry(ad, ADEID_FILEDATESI)) {
        return -1;
    }

    if (dateoff > AD_DATE_ACCESS) {
        return -1;
    }

    ade = ad_entry(ad, ADEID_FILEDATESI);

    if (ade == NULL) {
        return -1;
    }

    memcpy(date, ade + dateoff, sizeof(uint32_t));

    if (xlate) {
        *date = AD_DATE_TO_UNIX(*date);
    }

    return 0;
}
