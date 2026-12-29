/*
 * Copyright (C) 1999 Adrian Sun (asun@cobalt.com)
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
 * @brief User authentication module registration and server callback interface
 */

#ifndef UAM_H
#define UAM_H 1

#include <pwd.h>
#include <stdarg.h>

#include <atalk/logger.h>

/* just a label for exported bits */
#ifndef UAM_MODULE_EXPORT
#define UAM_MODULE_EXPORT
#endif

/* type of uam */
#define UAM_MODULE_SERVER        1
#define UAM_MODULE_CLIENT        2

/* in case something drastic has to change */
#define UAM_MODULE_VERSION       1

/* Keep this in sync with the minimum version required by the build system. */
#define UAM_NEED_LIBGCRYPT_VERSION  "1.2.3"

/* things for which we can have uams */
#define UAM_SERVER_LOGIN         (1 << 0)
#define UAM_SERVER_CHANGEPW      (1 << 1)
#define UAM_SERVER_PRINTAUTH     (1 << 2)
#define UAM_SERVER_LOGIN_EXT     (1 << 3)
#define UAM_SERVER_CHANGEPW_ROOT (1 << 4) /*!< a change function that runs as
                                               root and checks the old password */

/* options */
#define UAM_OPTION_USERNAME     (1 << 0) /*!< get space for username */
#define UAM_OPTION_GUEST        (1 << 1) /*!< get guest user */
#define UAM_OPTION_PASSWDOPT    (1 << 2) /*!< get the password file */
#define UAM_OPTION_SIGNATURE    (1 << 3) /*!< get server signature */
#define UAM_OPTION_RANDNUM      (1 << 4) /*!< request a random number */
#define UAM_OPTION_HOSTNAME     (1 << 5) /*!< get host name */
#define UAM_OPTION_COOKIE       (1 << 6) /*!< cookie handle */
#define UAM_OPTION_PROTOCOL     (1 << 7) /*!< DSI or ASP */
#define UAM_OPTION_CLIENTNAME   (1 << 8) /*!< get client IP address */
#define UAM_OPTION_KRB5SERVICE  (1 << 9) /*!< service name for krb5 principal */
#define UAM_OPTION_MACCHARSET   (1 << 10) /*!< mac charset handle */
#define UAM_OPTION_UNIXCHARSET  (1 << 11) /*!< unix charset handle */
#define UAM_OPTION_SESSIONINFO  (1 << 12) /*!< unix charset handle */
#define UAM_OPTION_KRB5REALM    (1 << 13) /*!< krb realm */
#define UAM_OPTION_FQDN         (1 << 14) /*!< fully qualified name */

/* some password options. you pass these in the length parameter and
 * get back the corresponding option. not all of these are implemented. */
#define UAM_PASSWD_FILENAME     (1 << 0)
#define UAM_PASSWD_MINLENGTH    (1 << 1)
#define UAM_PASSWD_SRP_VERIFIER_PATH (1 << 2)
#define UAM_PASSWD_EXPIRETIME   (1 << 3) /*!< not implemented yet. */

/* max lenght of username  */
#define UAM_USERNAMELEN 255

/* i'm doing things this way because os x server's dynamic linker
 * support is braindead. it also allows me to do a little versioning. */
struct uam_export {
    int uam_type, uam_version;
    int (*uam_setup)(void *, const char *);
    void (*uam_cleanup)(void);
};

#define SESSIONKEY_LEN  64
#define SESSIONTOKEN_LEN 8

struct session_info {
    void    *sessionkey;      /*!< random session key */
    size_t  sessionkey_len;
    void    *cryptedkey;      /*!< kerberos/gssapi crypted key */
    size_t  cryptedkey_len;
    void    *sessiontoken;    /*!< session token sent to the client on FPGetSessionToken */
    size_t  sessiontoken_len;
    void    *clientid;        /*!< whole buffer cotaining e.g. idlen, id and boottime */
    size_t  clientid_len;
};

/* register and unregister uams with these functions */
extern UAM_MODULE_EXPORT int uam_register(const int, const char *, const char *,
                                          ...);
extern UAM_MODULE_EXPORT void uam_unregister(const int, const char *);

/* helper functions */
extern UAM_MODULE_EXPORT struct passwd *uam_getname(void *, char *, const int);
extern UAM_MODULE_EXPORT int uam_checkuser(void *, const struct passwd *);
extern UAM_MODULE_EXPORT void uam_log_pam_failure(enum loglevels level,
                                                  const char *uam,
                                                  const char *user,
                                                  const char *step,
                                                  const char *errtext,
                                                  int code, int err);

/* afp helper functions */
extern UAM_MODULE_EXPORT int uam_afp_read(void *, char *, size_t *,
                                          int (*)(void *, void *, const int));
extern UAM_MODULE_EXPORT int uam_afpserver_option(void *, const int, void *,
                                                  size_t *);
extern UAM_MODULE_EXPORT int uam_change_password(void *obj, const char *user,
                                                 const char *oldpw,
                                                 const char *newpw);

#endif
