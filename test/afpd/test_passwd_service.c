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
 * @brief Tests of the password helper's PAM steps, against a stand-in PAM
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Load the system declarations before the PAM calls are renamed */
#ifdef HAVE_SECURITY_PAM_APPL_H
#include <security/pam_appl.h>
#endif
#ifdef HAVE_PAM_PAM_APPL_H
#include <pam/pam_appl.h>
#endif

static int fake_pam_start(const char *service, const char *user,
                          const struct pam_conv *conversation,
                          pam_handle_t **handle);
static int fake_pam_set_item(pam_handle_t *handle, int type, const void *item);
static int fake_pam_get_item(const pam_handle_t *handle, int type,
                             const void **item);
static int fake_pam_authenticate(pam_handle_t *handle, int flags);
static int fake_pam_acct_mgmt(pam_handle_t *handle, int flags);
static int fake_pam_chauthtok(pam_handle_t *handle, int flags);
static int fake_pam_end(pam_handle_t *handle, int status);
static const char *fake_pam_strerror(const pam_handle_t *handle, int error);
#define pam_start fake_pam_start
#define pam_set_item fake_pam_set_item
#define pam_get_item fake_pam_get_item
#define pam_authenticate fake_pam_authenticate
#define pam_acct_mgmt fake_pam_acct_mgmt
#define pam_chauthtok fake_pam_chauthtok
#define pam_end fake_pam_end
#define pam_strerror fake_pam_strerror
#include "../../etc/afpd/passwd_service.c"
#undef pam_start
#undef pam_set_item
#undef pam_get_item
#undef pam_authenticate
#undef pam_acct_mgmt
#undef pam_chauthtok
#undef pam_end
#undef pam_strerror

/*! What PAM answers, and what the helper then has to do */
struct change_case {
    const char *what;
    int start;
    int authenticate;
    int acct_mgmt;
    int chauthtok;
    bool other_account;  /*!< the session's uid is not PAM_USER's */
    int32_t want;
    const char *steps;   /*!< each PAM step, the client and the passwords */
    int authenticate_new; /*!< what the check of the new password answers */
    int acct_mgmt_new;
};

/* the steps of a change up to PAM's answer */
#define DONE "start from:client auth:old acct chauthtok:old,old,new,new, end "

static const struct change_case cases[] = {
    {
        "a change", PAM_SUCCESS, PAM_SUCCESS, PAM_SUCCESS, PAM_SUCCESS, false,
        AFP_OK, DONE, PAM_SUCCESS, PAM_SUCCESS
    },
    {
        "an expired password", PAM_SUCCESS, PAM_SUCCESS, PAM_NEW_AUTHTOK_REQD,
        PAM_SUCCESS, false,
        AFP_OK, DONE "start from:client auth:new acct end ", PAM_SUCCESS,
        PAM_SUCCESS
    },
    {
        "an expired password that PAM does not store", PAM_SUCCESS,
        PAM_SUCCESS, PAM_NEW_AUTHTOK_REQD, PAM_SUCCESS, false,
        AFPERR_ACCESS, DONE "start from:client auth:new end ", PAM_AUTH_ERR,
        PAM_SUCCESS
    },
    {
        "an expired password that stays expired", PAM_SUCCESS, PAM_SUCCESS,
        PAM_NEW_AUTHTOK_REQD, PAM_SUCCESS, false,
        AFPERR_ACCESS, DONE "start from:client auth:new acct end ",
        PAM_SUCCESS, PAM_NEW_AUTHTOK_REQD
    },
    {
        "a wrong old password", PAM_SUCCESS, PAM_AUTH_ERR, PAM_SUCCESS,
        PAM_SUCCESS, false, AFPERR_NOTAUTH, "start from:client auth:old end ",
        PAM_SUCCESS, PAM_SUCCESS
    },
    {
        "an account that may not log in", PAM_SUCCESS, PAM_SUCCESS,
        PAM_ACCT_EXPIRED, PAM_SUCCESS, false,
        AFPERR_NOTAUTH, "start from:client auth:old acct end ", PAM_SUCCESS,
        PAM_SUCCESS
    },
    {
        "a new password PAM refuses", PAM_SUCCESS, PAM_SUCCESS,
        PAM_NEW_AUTHTOK_REQD, PAM_AUTHTOK_ERR, false,
        AFPERR_ACCESS, DONE, PAM_SUCCESS, PAM_SUCCESS
    },
    {
        "a PAM that asks without end", PAM_SUCCESS, PAM_SUCCESS, PAM_SUCCESS,
        PAM_TRY_AGAIN, false, AFPERR_ACCESS,
        "start from:client auth:old acct chauthtok:end ", PAM_SUCCESS,
        PAM_SUCCESS
    },
    {
        "another account named by PAM", PAM_SUCCESS, PAM_SUCCESS, PAM_SUCCESS,
        PAM_SUCCESS, true, AFPERR_ACCESS, "start from:client auth:old acct end ",
        PAM_SUCCESS, PAM_SUCCESS
    },
    {
        "a PAM that does not start", PAM_SERVICE_ERR, PAM_SUCCESS, PAM_SUCCESS,
        PAM_SUCCESS, false, AFPERR_PARAM, "start ", PAM_SUCCESS, PAM_SUCCESS
    },
};

static const struct change_case *now;
static const struct pam_conv *conv_now;
static int starts;
static char steps[128];
static char user[MAXUSERLEN];
static char handle_byte;

/* No UAM asks for the helper here */
struct uam_obj *auth_uamfind(const int type, const char *name, const int len)
{
    (void)type;
    (void)name;
    (void)len;
    return NULL;
}

/*!
 * @brief Ask the helper's conversation for a password and note the answer
 *
 * @param[in] prompt  PAM's text, which some systems declare without const
 * @returns whether an answer came
 */
static bool ask_password(char *prompt)
{
    struct pam_message message = { PAM_PROMPT_ECHO_OFF, prompt };
#ifdef HAVE_PAM_CONV_CONST_PAM_MESSAGE
    const struct pam_message *message_ptr = &message;
#else
    struct pam_message *message_ptr = &message;
#endif
    struct pam_response *response = NULL;
    const bool answered = conv_now->conv(1, &message_ptr, &response,
                                         conv_now->appdata_ptr) == PAM_SUCCESS
                          && response != NULL && response->resp != NULL;

    if (answered) {
        strlcat(steps, response->resp, sizeof(steps));
    }

    if (response != NULL) {
        free(response->resp);
        free(response);
    }

    return answered;
}

static int fake_pam_start(const char *service, const char *name,
                          const struct pam_conv *conversation,
                          pam_handle_t **handle)
{
    (void)service;
    (void)name;
    conv_now = conversation;
    *handle = (pam_handle_t *)&handle_byte;
    starts++;
    strlcat(steps, "start ", sizeof(steps));
    return now->start;
}

static int fake_pam_set_item(pam_handle_t *handle, int type, const void *item)
{
    (void)handle;

    if (type == PAM_RHOST) {
        strlcat(steps, "from:", sizeof(steps));
        strlcat(steps, item, sizeof(steps));
        strlcat(steps, " ", sizeof(steps));
    }

    return PAM_SUCCESS;
}

static int fake_pam_get_item(const pam_handle_t *handle, int type,
                             const void **item)
{
    (void)handle;
    *item = user;
    return type == PAM_USER ? PAM_SUCCESS : PAM_SYSTEM_ERR;
}

static int fake_pam_authenticate(pam_handle_t *handle, int flags)
{
    (void)handle;
    (void)flags;
    strlcat(steps, "auth:", sizeof(steps));
    ask_password("Password: ");
    strlcat(steps, " ", sizeof(steps));
    return starts == 1 ? now->authenticate : now->authenticate_new;
}

static int fake_pam_acct_mgmt(pam_handle_t *handle, int flags)
{
    (void)handle;
    (void)flags;
    strlcat(steps, "acct ", sizeof(steps));
    return starts == 1 ? now->acct_mgmt : now->acct_mgmt_new;
}

/*!
 * @brief pam_chauthtok(), asking for the current password as SSSD does and as
 *        winbind does, then for the new one and its repeat, or for
 *        PAM_TRY_AGAIN for the new one until no answer comes
 */
static int fake_pam_chauthtok(pam_handle_t *handle, int flags)
{
    static char *const prompts[] = {
        "Current Password: ", "(current) NT password: ", "New password: ",
        "Retype new password: "
    };
    (void)handle;
    (void)flags;
    strlcat(steps, "chauthtok:", sizeof(steps));

    if (now->chauthtok == PAM_TRY_AGAIN) {
        const size_t noted = strlen(steps);

        for (int i = 0; i < 1000; i++) {
            if (!ask_password("New password: ")) {
                return PAM_CONV_ERR;
            }

            steps[noted] = '\0';
        }

        return PAM_SUCCESS;
    }

    for (size_t i = 0; i < sizeof(prompts) / sizeof(prompts[0]); i++) {
        ask_password(prompts[i]);
        strlcat(steps, ",", sizeof(steps));
    }

    strlcat(steps, " ", sizeof(steps));
    return now->chauthtok;
}

static int fake_pam_end(pam_handle_t *handle, int status)
{
    (void)handle;
    (void)status;
    strlcat(steps, "end ", sizeof(steps));
    return PAM_SUCCESS;
}

static const char *fake_pam_strerror(const pam_handle_t *handle, int error)
{
    (void)handle;
    (void)error;
    return "refused";
}

/*!
 * @brief Change the password of the test's own user in each case
 *
 * @returns EXIT_SUCCESS when every check passes, 77, which Meson takes for a
 *          skip, when the user has no entry, else EXIT_FAILURE
 */
int main(void)
{
    const uid_t uid = getuid();
    const struct passwd *pw = getpwuid(uid);
    int failures = 0;

    if (pw == NULL) {
        fprintf(stderr, "uid %u has no account\n", (unsigned int)uid);
        return 77;
    }

    strlcpy(user, pw->pw_name, sizeof(user));

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        now = &cases[i];
        starts = 0;
        steps[0] = '\0';
        const int32_t result = pwsrv_pam_change(user,
                                                now->other_account ? uid + 1
                                                : uid, "client", "old", "new");

        if (result != now->want || strcmp(steps, now->steps) != 0) {
            fprintf(stderr, "%s: answered %d, not %d, after \"%s\", not "
                            "\"%s\"\n", now->what, (int)result, (int)now->want,
                    steps, now->steps);
            failures++;
        }
    }

    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
