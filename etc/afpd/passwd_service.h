/*!
 * @file
 * @brief The main afpd process's password service for sessions
 */

#ifndef AFPD_PASSWD_SERVICE_H
#define AFPD_PASSWD_SERVICE_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <atalk/globals.h>
#include <atalk/server_child.h>

/* a password field: DHX2's 255 bytes, after its conversion, and their NUL */
#define PWSRV_PASSWDLEN 256
/* a UAM's name with its NUL */
#define PWSRV_UAMLEN 32
/* a UAM's request data, with a byte to spare for a NUL */
#define PWSRV_BLOCKLEN 64

/* a session's request to its helper: a change with PAM, or one that a UAM's
 * own function makes */
struct pwsrv_request {
    char user[MAXUSERLEN];
    char oldpw[PWSRV_PASSWDLEN];  /*!< for PAM */
    char newpw[PWSRV_PASSWDLEN];  /*!< for PAM */
    char uam[PWSRV_UAMLEN];       /*!< name of the UAM, or "" for PAM */
    char block[PWSRV_BLOCKLEN];   /*!< request data for the UAM */
    uint32_t blocklen;            /*!< bytes in block, fewer than its size */
};

extern int  pwsrv_check_request(const struct pwsrv_request *req, uid_t uid);
extern void pwsrv_offer(server_child_t *children, AFPObj *obj);
extern void pwsrv_start(afp_child_t *child);
extern int  pwsrv_uam_change(AFPObj *obj, const char *user, const char *uam,
                             const char *block, size_t len);

#endif /* AFPD_PASSWD_SERVICE_H */
