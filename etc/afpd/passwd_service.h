/*!
 * @file
 * @brief The afpd master's password service for sessions without root
 */

#ifndef AFPD_PASSWD_SERVICE_H
#define AFPD_PASSWD_SERVICE_H

#include <sys/types.h>

#include <atalk/globals.h>
#include <atalk/server_child.h>

/* a password field: DHX2's 255 bytes and their NUL */
#define PWSRV_PASSWDLEN 256

/* a session's request to its helper, three NUL-terminated fields */
struct pwsrv_request {
    char user[MAXUSERLEN];
    char oldpw[PWSRV_PASSWDLEN];
    char newpw[PWSRV_PASSWDLEN];
};

extern int  pwsrv_check_request(const struct pwsrv_request *req, uid_t uid);
extern void pwsrv_start(afp_child_t *child);

#endif /* AFPD_PASSWD_SERVICE_H */
