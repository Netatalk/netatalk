/*
 * taken from the quota-1.55 used on linux, modified for Netatalk
 *
 * Copyright (C) 1980, 1990 Regents of the University of California.
 * All rights reserved.
 *
 * This code is derived from software contributed to Berkeley by Robert Elz at
 * The University of Melbourne.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 4. Neither the name of the University nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE REGENTS AND CONTRIBUTORS ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED.  IN NO EVENT SHALL THE REGENTS OR CONTRIBUTORS BE LIABLE FOR
 * ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*!
 * @file
 * @brief XDR routines of the rquota protocol, from the Linux quota tools
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <stdio.h> /* to get __GNU_LIBRARY__ */

/* list of machines that don't have these functions:
	solaris
	linux libc5
	macOS
*/
#if defined(NEED_RQUOTA) || defined(SOLARIS) || (defined(__GNU_LIBRARY__) && __GNU_LIBRARY__ < 6) || defined(__APPLE__)

#include <rpcsvc/rquota.h>

#ifndef u_int
#define u_int unsigned
#endif

bool_t xdr_getquota_args(XDR *xdrs, getquota_args *objp)
{
    if (!xdr_string(xdrs, &objp->gqa_pathp, RQ_PATHLEN)) {
        return FALSE;
    }

    if (!xdr_int(xdrs, &objp->gqa_uid)) {
        return FALSE;
    }

    return TRUE;
}


bool_t xdr_rquota(XDR *xdrs, rquota *objp)
{
    if (!xdr_int(xdrs, &objp->rq_bsize)) {
        return FALSE;
    }

    if (!xdr_bool(xdrs, &objp->rq_active)) {
        return FALSE;
    }

    if (!xdr_u_int(xdrs, &objp->rq_bhardlimit)) {
        return FALSE;
    }

    if (!xdr_u_int(xdrs, &objp->rq_bsoftlimit)) {
        return FALSE;
    }

    if (!xdr_u_int(xdrs, &objp->rq_curblocks)) {
        return FALSE;
    }

    if (!xdr_u_int(xdrs, &objp->rq_fhardlimit)) {
        return FALSE;
    }

    if (!xdr_u_int(xdrs, &objp->rq_fsoftlimit)) {
        return FALSE;
    }

    if (!xdr_u_int(xdrs, &objp->rq_curfiles)) {
        return FALSE;
    }

    if (!xdr_u_int(xdrs, &objp->rq_btimeleft)) {
        return FALSE;
    }

    if (!xdr_u_int(xdrs, &objp->rq_ftimeleft)) {
        return FALSE;
    }

    return TRUE;
}



#if defined(HAVE_RQUOTA_H_QR_STATUS)
bool_t xdr_gqr_status(XDR *xdrs, qr_status *objp)
#else
bool_t xdr_gqr_status(XDR *xdrs, gqr_status *objp)
#endif
{
    if (!xdr_enum(xdrs, (enum_t *)objp)) {
        return FALSE;
    }

    return TRUE;
}


bool_t xdr_getquota_rslt(XDR *xdrs, getquota_rslt *objp)
{
    if (!xdr_gqr_status(xdrs, &objp->status)) {
        return FALSE;
    }

    switch (objp->status) {
    case Q_OK:
        if (!xdr_rquota(xdrs, &objp->getquota_rslt_u.gqr_rquota)) {
            return FALSE;
        }

        break;

    case Q_NOQUOTA:
        break;

    case Q_EPERM:
        break;

    default:
        return FALSE;
    }

    return TRUE;
}
#endif
