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
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <atalk/compat.h>
#include <atalk/logger.h>
#include <atalk/uam.h>

#include "pam_common.h"

/*!
 * @brief Answer PAM's prompts with the user name and the passwords
 *
 * @param[in]  num_msg      number of messages
 * @param[in]  msg          PAM messages
 * @param[out] resp         receives the responses
 * @param[in]  appdata_ptr  the struct uams_pam_answers
 * @returns PAM_SUCCESS, or PAM_CONV_ERR
 */
int uams_pam_conv(int num_msg, uams_pam_message **msg,
                  struct pam_response **resp, void *appdata_ptr)
{
    const struct uams_pam_answers *answers = appdata_ptr;
    struct pam_response *reply;

    if (num_msg < 1 || (reply = calloc(num_msg, sizeof(*reply))) == NULL) {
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
            /* SSSD and pam-krb5 ask root for "Current ...", winbind for
             * "(current) ..." */
            answer = answers->oldpw != NULL
                     && strncasecmp(text + (*text == '('), "current", 7) == 0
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
