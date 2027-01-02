/*!
 * @file
 * @brief PAM code that the ClearTxt, DHX and DHX2 UAMs share
 */

#ifndef UAMS_PAM_COMMON_H
#define UAMS_PAM_COMMON_H

#ifdef HAVE_SECURITY_PAM_APPL_H
#include <security/pam_appl.h>
#endif
#ifdef HAVE_PAM_PAM_APPL_H
#include <pam/pam_appl.h>
#endif

#include <atalk/logger.h>

#ifdef HAVE_PAM_CONV_CONST_PAM_MESSAGE
typedef const struct pam_message uams_pam_message;
#else
typedef struct pam_message uams_pam_message;
#endif

/*! What PAM's prompts get */
struct uams_pam_answers {
    const char *user;
    const char *password;
    const char *oldpw;  /*!< at a change, for a prompt that names the current one */
    int calls;          /*!< at a change, how often PAM has asked */
};

/* hidden, as afpd loads each module's copy with RTLD_GLOBAL */
#pragma GCC visibility push(hidden)
extern int uams_pam_conv(int num_msg, uams_pam_message **msg,
                         struct pam_response **resp, void *appdata_ptr);
extern void uams_pam_log(enum loglevels level, const char *uam,
                         pam_handle_t *pamh, const char *user,
                         const char *step, int err);
extern int uams_pam_change(void *obj, const char *user, const char *oldpw,
                           const char *newpw);
#pragma GCC visibility pop

#endif /* UAMS_PAM_COMMON_H */
