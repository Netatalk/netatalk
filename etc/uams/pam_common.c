/*
 * Copyright (C) 2026 Andy Lemin (andylemin)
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
 * @brief PAM code that the ClearTxt, DHX and DHX2 UAMs share
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <locale.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <atalk/afp.h>
#include <atalk/compat.h>
#include <atalk/logger.h>
#include <atalk/uam.h>

#include "pam_common.h"

/* NetBSD's pam_unix asks until the new password is long enough */
#define CHANGE_CALLS 100

/*!
 * @brief Answer PAM's prompts with the user name and the passwords
 *
 * @param[in]     num_msg      number of messages
 * @param[in]     msg          PAM messages
 * @param[out]    resp         receives the responses
 * @param[in,out] appdata_ptr  the struct uams_pam_answers
 * @returns PAM_SUCCESS, or PAM_CONV_ERR
 */
int uams_pam_conv(int num_msg, uams_pam_message **msg,
                  struct pam_response **resp, void *appdata_ptr)
{
    struct uams_pam_answers *answers = appdata_ptr;
    struct pam_response *reply;

    if (num_msg < 1
            || (answers->oldpw != NULL && answers->calls++ >= CHANGE_CALLS)
            || (reply = calloc(num_msg, sizeof(*reply))) == NULL) {
        return PAM_CONV_ERR;
    }

    for (int i = 0; i < num_msg; i++) {
        const char *text = msg[i]->msg;
        const char *answer;

        switch (msg[i]->msg_style) {
        case PAM_PROMPT_ECHO_ON:
            answer = answers->user;
            break;

        case PAM_PROMPT_ECHO_OFF:
            /* the current one: "Current ..." of SSSD and pam-krb5,
             * "(current) ..." of winbind, "Old ..." of OpenPAM */
            answer = answers->oldpw != NULL && text != NULL
                     && (strncasecmp(text + (*text == '('), "current", 7) == 0
                         || strncasecmp(text, "old", 3) == 0)
                     ? answers->oldpw : answers->password;
            break;

        case PAM_TEXT_INFO:
#ifdef PAM_BINARY_PROMPT
        case PAM_BINARY_PROMPT:
#endif
            continue;

        default:
            goto fail;
        }

        if (answer == NULL || (reply[i].resp = strdup(answer)) == NULL) {
            goto fail;
        }
    }

    *resp = reply;
    return PAM_SUCCESS;
fail:

    for (int i = 0; i < num_msg; i++) {
        if (reply[i].resp) {
            explicit_bzero(reply[i].resp, strlen(reply[i].resp));
            free(reply[i].resp);
        }
    }

    free(reply);
    return PAM_CONV_ERR;
}

/*!
 * @brief Log a failed PAM step through uam_log_pam_failure()
 *
 * errno is read before pam_strerror(), whose message lookup can change it.
 *
 * @param[in] level  log level of the line
 * @param[in] uam    UAM name that leads the line
 * @param[in] pamh   PAM handle, NULL when pam_start() failed
 * @param[in] user   user being authenticated
 * @param[in] step   PAM function that failed
 * @param[in] err    its return code
 */
void uams_pam_log(enum loglevels level, const char *uam, pam_handle_t *pamh,
                  const char *user, const char *step, int err)
{
    const int saved_errno = errno;
    uam_log_pam_failure(level, uam, user, step, pam_strerror(pamh, err), err,
                        saved_errno);
}

/*!
 * @brief Start PAM and have it check a password and its account
 *
 * @param[in]  user   user whose password changes
 * @param[in]  rhost  the client's name or address, or NULL
 * @param[in]  conv   conversation that gives the password
 * @param[out] pamh   receives the PAM handle for AFP_OK and AFPERR_PWDEXPR
 * @returns AFP_OK, AFPERR_PWDEXPR for an expired password, AFPERR_NOTAUTH, or
 *          AFPERR_PARAM when PAM does not start
 */
static int check_password(const char *user, const char *rhost,
                          const struct pam_conv *conv, pam_handle_t **pamh)
{
    const char *step = "pam_authenticate";
    int err = pam_start("netatalk", user, conv, pamh);

    if (err != PAM_SUCCESS) {
        uams_pam_log(log_error, "password change", NULL, user, "pam_start", err);
        return AFPERR_PARAM;
    }

    pam_set_item(*pamh, PAM_TTY, "afpd");
    pam_set_item(*pamh, PAM_RHOST, rhost);

    if ((err = pam_authenticate(*pamh, 0)) == PAM_SUCCESS) {
        step = "pam_acct_mgmt";

        if ((err = pam_acct_mgmt(*pamh, 0)) == PAM_SUCCESS) {
            return AFP_OK;
        }

        if (err == PAM_NEW_AUTHTOK_REQD) {
            return AFPERR_PWDEXPR;
        }
    }

    uams_pam_log(log_info, "password change", *pamh, user, step, err);
    pam_end(*pamh, err);
    return AFPERR_NOTAUTH;
}

/*!
 * @brief Change a password with PAM
 *
 * @param[in] obj    session object
 * @param[in] user   user whose password changes
 * @param[in] oldpw  current password
 * @param[in] newpw  new password
 * @returns AFP_OK, AFPERR_PWDSAME, AFPERR_NOTAUTH for a wrong current
 *          password, AFPERR_ACCESS when PAM does not store the new one, or
 *          AFPERR_PARAM when PAM does not start
 */
int uams_pam_change(void *obj, const char *user, const char *oldpw,
                    const char *newpw)
{
    struct uams_pam_answers answers = { .user = user, .password = oldpw };
    struct pam_conv conv = { uams_pam_conv, &answers };
    const char *rhost = NULL;
    pam_handle_t *pamh;
    char *locale;
    int err;
    int ret;

    /* pam_unix does not compare them for root */
    if (strcmp(oldpw, newpw) == 0) {
        return AFPERR_PWDSAME;
    }

    (void)uam_afpserver_option(obj, UAM_OPTION_CLIENTNAME, &rhost, NULL);
    ret = check_password(user, rhost, &conv, &pamh);

    if (ret != AFP_OK && ret != AFPERR_PWDEXPR) {
        return ret;
    }

    answers.password = newpw;
    answers.oldpw = oldpw;
    /* with 'unix charset = LOCALE' PAM would translate its prompts */
    locale = strdup(setlocale(LC_MESSAGES, NULL));
    setlocale(LC_MESSAGES, "C");

    if ((err = pam_chauthtok(pamh, 0)) != PAM_SUCCESS) {
        uams_pam_log(log_info, "password change", pamh, user, "pam_chauthtok",
                     err);
    }

    setlocale(LC_MESSAGES, locale);
    free(locale);
    pam_end(pamh, err);

    if (err != PAM_SUCCESS) {
        return AFPERR_ACCESS;
    }

    if (ret == AFP_OK) {
        return AFP_OK;
    }

    /* pam_permit's password line succeeds too, and stores nothing */
    ret = check_password(user, rhost, &conv, &pamh);

    if (ret == AFP_OK || ret == AFPERR_PWDEXPR) {
        pam_end(pamh, PAM_SUCCESS);
    }

    if (ret != AFP_OK) {
        LOG(log_error, logtype_uams,
            "password change for %s: PAM does not accept the new password, "
            "check the password line of the netatalk PAM service", user);
        return AFPERR_ACCESS;
    }

    return AFP_OK;
}
