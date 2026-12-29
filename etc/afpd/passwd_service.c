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
 * @brief The main afpd process's password service: a root helper per change
 *
 * A local account's password is root's to store. Per change the main process
 * forks a helper, which checks the old password and stores the new one for
 * the session's own account, with PAM or with a UAM's own function.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifdef HAVE_PAM
#ifdef HAVE_SECURITY_PAM_APPL_H
#include <security/pam_appl.h>
#endif
#ifdef HAVE_PAM_PAM_APPL_H
#include <pam/pam_appl.h>
#endif
#endif /* HAVE_PAM */

#include <atalk/afp.h>
#include <atalk/compat.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/server_child.h>
#include <atalk/server_ipc.h>
#include <atalk/uam.h>
#include <atalk/util.h>

#include "passwd_service.h"
#include "uam_auth.h"

/* the server object a UAM's change function gets, from pwsrv_offer() */
static AFPObj *pwsrv_obj;

/*!
 * @brief Have the main process's service serve a request
 *
 * The main process passes a socket whose other end the helper holds. The wait
 * for the pass ends with it, the main process's end or the session's; the wait
 * for the answer ends with the answer, the socket's close, or the session's
 * end.
 *
 * @param[in]     obj  session object
 * @param[in,out] req  the request, wiped on return
 * @returns the helper's AFP result, or AFPERR_MISC when the main process
 *          refuses or no answer comes
 */
static int pwsrv_ask(AFPObj *obj, struct pwsrv_request *req)
{
    int32_t result = AFPERR_MISC;
    int fd;

    if (ipc_child_write(obj, IPC_CHANGEPW, 0, "") != 0
            || (fd = ipc_passed(obj, IPC_PASS_CHANGEPW, NULL, true)) == -1) {
        LOG(log_error, logtype_afpd, "password change for %s: %s", req->user,
            obj->ending != NULL && *obj->ending ? "the session ends"
            : "no socket came from the main afpd process, whose log may give "
            "the reason");
        explicit_bzero(req, sizeof(*req));
        return AFPERR_MISC;
    }

    if (writet(fd, req, sizeof(*req), 1, 0) != (ssize_t)sizeof(*req)
            || atalk_sigpipe_wait(fd, obj->ending) != 0
            || readt(fd, &result, sizeof(result), 1, 0)
            != (ssize_t)sizeof(result)) {
        LOG(log_error, logtype_afpd, "password change for %s: %s", req->user,
            obj->ending != NULL && *obj->ending
            ? "the session ends before the helper's answer came, and the "
            "change may still be stored"
            : "the helper gave no answer");
        result = AFPERR_MISC;
    } else {
        /* the helper's end closes as it exits, just before the main process
         * reaps it and takes the session's next change */
        (void)atalk_sigpipe_wait(fd, obj->ending);
    }

    explicit_bzero(req, sizeof(*req));
    close(fd);
    return result;
}

/*!
 * @brief Change the session user's password with PAM
 *
 * @param[in] private  session object
 * @param[in] user     user whose password changes
 * @param[in] oldpw    current password
 * @param[in] newpw    new password
 * @returns the result of pwsrv_ask(), AFPERR_PWDSAME for equal passwords, or
 *          AFPERR_PARAM for a field too long
 */
int uam_change_password(void *private, const char *user, const char *oldpw,
                        const char *newpw)
{
    struct pwsrv_request req;

    /* pam_unix asks root for no old password, so it compares nothing */
    if (strcmp(oldpw, newpw) == 0) {
        return AFPERR_PWDSAME;
    }

    memset(&req, 0, sizeof(req));

    if (strlcpy(req.user, user, sizeof(req.user)) >= sizeof(req.user)
            || strlcpy(req.oldpw, oldpw, sizeof(req.oldpw)) >= sizeof(req.oldpw)
            || strlcpy(req.newpw, newpw, sizeof(req.newpw)) >= sizeof(req.newpw)) {
        explicit_bzero(&req, sizeof(req));
        return AFPERR_PARAM;
    }

    return pwsrv_ask(private, &req);
}

/*!
 * @brief Have the helper run a UAM's own password change
 *
 * @param[in] obj    session object
 * @param[in] user   user whose password changes
 * @param[in] uam    name of a UAM registered as UAM_SERVER_CHANGEPW_ROOT
 * @param[in] block  the UAM's request data
 * @param[in] len    its length
 * @returns the result of pwsrv_ask(), or AFPERR_PARAM for a field too long
 */
int pwsrv_uam_change(AFPObj *obj, const char *user, const char *uam,
                     const char *block, size_t len)
{
    struct pwsrv_request req;
    memset(&req, 0, sizeof(req));

    if (strlcpy(req.user, user, sizeof(req.user)) >= sizeof(req.user)
            || strlcpy(req.uam, uam, sizeof(req.uam)) >= sizeof(req.uam)
            || len >= sizeof(req.block)) {
        return AFPERR_PARAM;
    }

    memcpy(req.block, block, len);
    req.blocklen = (uint32_t)len;
    return pwsrv_ask(obj, &req);
}

/*!
 * @brief Check that a password change names the session's own account
 *
 * @param[in] req  the request as the helper read it
 * @param[in] uid  the session's user, from its login report
 * @returns AFP_OK, AFPERR_PARAM for a field without its NUL or a block too
 *          long, or AFPERR_ACCESS for a name that is not the session's user
 */
int pwsrv_check_request(const struct pwsrv_request *req, uid_t uid)
{
    const struct passwd *pw;

    if (memchr(req->user, '\0', sizeof(req->user)) == NULL
            || memchr(req->oldpw, '\0', sizeof(req->oldpw)) == NULL
            || memchr(req->newpw, '\0', sizeof(req->newpw)) == NULL
            || memchr(req->uam, '\0', sizeof(req->uam)) == NULL
            || req->blocklen >= sizeof(req->block)) {
        return AFPERR_PARAM;
    }

    if ((pw = getpwnam(req->user)) == NULL || pw->pw_uid != uid) {
        return AFPERR_ACCESS;
    }

    return AFP_OK;
}

/*!
 * @brief Run the change function of a UAM that asks for the helper
 *
 * The UAM is the one the main process has loaded. It gets the main process's
 * server object, and what it writes to the reply buffer goes nowhere.
 *
 * @param[in,out] req  the checked request
 * @returns the function's AFP result, or AFPERR_BADUAM
 */
static int32_t pwsrv_run_uam(struct pwsrv_request *req)
{
    char rbuf[PWSRV_BLOCKLEN];
    size_t rbuflen = 0;
    const struct uam_obj *uam = auth_uamfind(UAM_SERVER_CHANGEPW_ROOT, req->uam,
                                             (int)strlen(req->uam));

    if (uam == NULL || !uam->uam_as_root) {
        LOG(log_warning, logtype_afpd,
            "password change for %s: refused, UAM \"%s\" %s", req->user,
            req->uam, uam == NULL ? "is not loaded"
            : "does not change passwords as root");
        return AFPERR_BADUAM;
    }

    req->block[req->blocklen] = '\0';
    return uam->u.uam_changepw(pwsrv_obj, req->user, getpwnam(req->user),
                               req->block, (int)req->blocklen, rbuf, &rbuflen);
}

#ifdef HAVE_PAM
/* the calls that get an answer; NetBSD's pam_unix asks for ever for a password
 * that is long enough */
#define PWSRV_PAM_CALLS 100

/* what the helper's PAM prompts get */
struct pwsrv_answers {
    const char *user;
    const char *oldpw;     /*!< for a question that names the current password */
    const char *password;  /*!< for any other password */
    int calls;
};

/*!
 * @brief Whether a prompt asks for the current password
 *
 * PAM tells it by the text alone. The modules of directory services log in
 * with the current password before a change, and ask root for it too: SSSD and
 * pam-krb5 with "Current ...", winbind with "(current) ...".
 *
 * @param[in] prompt  PAM's text, in English
 * @returns true when the prompt starts with that word
 */
static bool pwsrv_asks_current(const char *prompt)
{
    return strncasecmp(prompt + (*prompt == '('), "current", 7) == 0;
}

/*!
 * @brief Answer the helper's PAM prompts with the user name and the passwords
 *
 * @param[in]     num_msg      number of messages
 * @param[in]     msg          PAM messages
 * @param[out]    resp         receives the responses
 * @param[in,out] appdata_ptr  the struct pwsrv_answers
 * @returns PAM_SUCCESS, or PAM_CONV_ERR
 */
static int pwsrv_conv(int num_msg,
#ifdef HAVE_PAM_CONV_CONST_PAM_MESSAGE
                      const struct pam_message **msg,
#else
                      struct pam_message **msg,
#endif
                      struct pam_response **resp, void *appdata_ptr)
{
    struct pwsrv_answers *answers = appdata_ptr;
    struct pam_response *reply;

    if (num_msg < 1 || answers->calls >= PWSRV_PAM_CALLS
            || (reply = calloc(num_msg, sizeof(*reply))) == NULL) {
        return PAM_CONV_ERR;
    }

    answers->calls++;

    for (int i = 0; i < num_msg; i++) {
        const char *answer;

        switch (msg[i]->msg_style) {
        case PAM_PROMPT_ECHO_ON:
            answer = answers->user;
            break;

        case PAM_PROMPT_ECHO_OFF:
            answer = pwsrv_asks_current(msg[i]->msg) ? answers->oldpw
                     : answers->password;
            break;

        case PAM_TEXT_INFO:
#ifdef PAM_BINARY_PROMPT
        case PAM_BINARY_PROMPT:
#endif
            continue;

        default:
            goto fail;
        }

        if ((reply[i].resp = strdup(answer)) == NULL) {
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
 * @brief Log a failed PAM step of a password change
 *
 * A PAM that does not start is an error of the server's, the rest a refusal.
 * errno is read before pam_strerror(), whose message lookup can change it.
 *
 * @param[in] pamh  PAM handle, NULL when pam_start() failed
 * @param[in] user  user whose password changes
 * @param[in] step  PAM function that failed
 * @param[in] err   its return code
 */
static void pwsrv_log_pam(pam_handle_t *pamh, const char *user,
                          const char *step, int err)
{
    int saved_errno = errno;
    uam_log_pam_failure(pamh == NULL ? log_error : log_info, "password change",
                        user, step, pam_strerror(pamh, err), err, saved_errno);
}

/*!
 * @brief Whether PAM_USER still maps to the session's user
 *
 * A module may change PAM_USER as it authenticates.
 *
 * @param[in] pamh  PAM handle
 * @param[in] uid   the session's user
 * @returns true when PAM_USER maps to uid
 */
static bool pwsrv_same_user(pam_handle_t *pamh, uid_t uid)
{
    const void *item = NULL;
    const struct passwd *pw;
    return pam_get_item(pamh, PAM_USER, (void *)&item) == PAM_SUCCESS
           && item != NULL && (pw = getpwnam(item)) != NULL
           && pw->pw_uid == uid;
}

/*!
 * @brief Start PAM for a user and the client's host
 *
 * @param[in]  user   user whose password changes
 * @param[in]  rhost  the client's name or address, or NULL
 * @param[in]  conv   conversation that answers PAM's prompts
 * @param[out] pamh   receives the PAM handle, undefined after a failure
 * @returns the result of pam_start(), whose failure is logged
 */
static int pwsrv_pam_start(const char *user, const char *rhost,
                           const struct pam_conv *conv, pam_handle_t **pamh)
{
    const int err = pam_start("netatalk", user, conv, pamh);

    if (err != PAM_SUCCESS) {
        pwsrv_log_pam(NULL, user, "pam_start", err);
        return err;
    }

    pam_set_item(*pamh, PAM_TTY, "afpd");

    if (rhost) {
        pam_set_item(*pamh, PAM_RHOST, rhost);
    }

    return PAM_SUCCESS;
}

/*!
 * @brief Whether PAM accepts a password and does not report it as expired
 *
 * PAM starts anew, as a module may keep what an earlier check found. A step
 * that fails is logged.
 *
 * @param[in] user   the password's user
 * @param[in] rhost  the client's name or address, or NULL
 * @param[in] conv   conversation that gives the password
 * @returns true when the password can open a session
 */
static bool pwsrv_pam_accepts(const char *user, const char *rhost,
                              const struct pam_conv *conv)
{
    pam_handle_t *pamh;
    const char *step = "pam_authenticate";
    int err;

    if (pwsrv_pam_start(user, rhost, conv, &pamh) != PAM_SUCCESS) {
        return false;
    }

    if ((err = pam_authenticate(pamh, 0)) == PAM_SUCCESS) {
        step = "pam_acct_mgmt";
        err = pam_acct_mgmt(pamh, 0);
    }

    if (err != PAM_SUCCESS) {
        pwsrv_log_pam(pamh, user, step, err);
    }

    pam_end(pamh, err);
    return err == PAM_SUCCESS;
}

/*!
 * @brief Change a password with PAM
 *
 * PAM checks the old password at pam_authenticate(). pam_chauthtok() runs as
 * root, so pam_unix asks it for the new password alone. An expired password is
 * no reason to refuse its change, but the new one then has to work: the
 * session gets all commands after it.
 *
 * @param[in] user   user whose password changes
 * @param[in] uid    that user's uid
 * @param[in] rhost  the client's name or address, or NULL
 * @param[in] oldpw  current password
 * @param[in] newpw  new password
 * @returns AFP_OK, AFPERR_NOTAUTH or AFPERR_ACCESS for a refusal, or
 *          AFPERR_PARAM when PAM does not start
 */
static int32_t pwsrv_pam_change(const char *user, uid_t uid, const char *rhost,
                                const char *oldpw, const char *newpw)
{
    struct pwsrv_answers answers = { user, oldpw, oldpw, 0 };
    struct pam_conv conv = { pwsrv_conv, &answers };
    pam_handle_t *pamh;
    const char *step = NULL;
    bool expired = false;
    int32_t ret = AFP_OK;
    int err;
    /* 'unix charset = LOCALE' takes PAM's texts from the locale too */
    (void)setlocale(LC_MESSAGES, "C");

    if (pwsrv_pam_start(user, rhost, &conv, &pamh) != PAM_SUCCESS) {
        return AFPERR_PARAM;
    }

    if ((err = pam_authenticate(pamh, 0)) != PAM_SUCCESS) {
        step = "pam_authenticate";
        ret = AFPERR_NOTAUTH;
    } else if ((err = pam_acct_mgmt(pamh, 0)) != PAM_SUCCESS
               && err != PAM_NEW_AUTHTOK_REQD) {
        step = "pam_acct_mgmt";
        ret = AFPERR_NOTAUTH;
    } else if (!pwsrv_same_user(pamh, uid)) {
        LOG(log_warning, logtype_afpd,
            "password change for uid %u: refused, PAM names another account",
            (unsigned int)uid);
        ret = AFPERR_ACCESS;
    } else {
        expired = err == PAM_NEW_AUTHTOK_REQD;
        answers.password = newpw;

        if ((err = pam_chauthtok(pamh, 0)) != PAM_SUCCESS) {
            step = "pam_chauthtok";
            ret = AFPERR_ACCESS;
        }
    }

    if (step) {
        pwsrv_log_pam(pamh, user, step, err);
    }

    pam_end(pamh, err);

    /* a password line that stores nothing, as pam_permit's, succeeds too */
    if (expired && ret == AFP_OK && !pwsrv_pam_accepts(user, rhost, &conv)) {
        LOG(log_error, logtype_afpd,
            "password change for %s: PAM reported it as done, but refuses the "
            "new password or still calls it expired: change it on the server, "
            "and check the password line of the netatalk PAM service", user);
        ret = AFPERR_ACCESS;
    }

    return ret;
}
#endif /* HAVE_PAM */

/*!
 * @brief Handler of the server's signals that lets the helper finish a change
 *        that runs
 *
 * @param[in] sig  unused
 */
static void pwsrv_finish_change(int sig _U_)
{
    /* a program that a PAM module runs would inherit SIG_IGN */
}

/*!
 * @brief Serve one password change as root, then exit
 *
 * The signal reset drops the main process's handlers and lets a PAM module
 * wait for a program it runs. As a session does, the helper leaves the main
 * process's terminal and process group. One without a request ends with its
 * socket.
 *
 * @param[in] fd     request socket
 * @param[in] uid    the session's user, from its login report
 * @param[in] rhost  the client's name or address, from its login report
 */
static void pwsrv_helper(int fd, uid_t uid, const char *rhost)
{
    struct pwsrv_request req;
    struct sigaction finish;
    sigset_t none;
    int32_t result;
    (void)setsid();
    server_reset_signal();
    memset(&finish, 0, sizeof(finish));
    finish.sa_handler = pwsrv_finish_change;
    sigemptyset(&finish.sa_mask);
    finish.sa_flags = SA_RESTART;
    (void)sigaction(SIGTERM, &finish, NULL);
    (void)sigaction(SIGHUP, &finish, NULL);
    (void)sigaction(SIGUSR1, &finish, NULL);
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, NULL);
    /* a PAM module's file takes no mode from the main process's umask */
    (void)umask(077);
    log_closeall_but_files(3, fd);
    const ssize_t got = readt(fd, &req, sizeof(req), 1, 0);

    if (got != (ssize_t)sizeof(req)) {
        if (got > 0) {
            LOG(log_error, logtype_afpd,
                "password change for uid %u: a request cut short",
                (unsigned int)uid);
        }

        explicit_bzero(&req, sizeof(req));
        _exit(1);
    }

    if ((result = pwsrv_check_request(&req, uid)) != AFP_OK) {
        LOG(log_warning, logtype_afpd,
            "password change for uid %u: refused, %s", (unsigned int)uid,
            result == AFPERR_PARAM ? "a malformed request"
            : "not the session's account");
    } else if (req.uam[0] != '\0') {
        result = pwsrv_run_uam(&req);
    } else {
#ifdef HAVE_PAM
        result = pwsrv_pam_change(req.user, uid, rhost, req.oldpw, req.newpw);
#else
        (void)rhost;
        LOG(log_warning, logtype_afpd,
            "password change for uid %u: refused, built without PAM",
            (unsigned int)uid);
        result = AFPERR_BADUAM;
#endif /* HAVE_PAM */
    }

    explicit_bzero(&req, sizeof(req));
    (void)writet(fd, &result, sizeof(result), 1, 0);
    _exit(0);
}

/*!
 * @brief Fork a password helper and pass the session its socket
 *
 * @param[in,out] child  the session, which records its helper
 */
void pwsrv_start(afp_child_t *child)
{
    int sv[2] = { -1, -1 };
    pid_t pid = -1;
    bool passed = false;

    if (!child->afpch_valid || child->afpch_pwhelper != 0) {
        LOG(log_warning, logtype_afpd,
            "password change for child[%u]: refused, %s", child->afpch_pid,
            child->afpch_valid ? "a change is running" : "no login");
    } else if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        LOG(log_error, logtype_afpd,
            "password change for child[%u]: socketpair: %s", child->afpch_pid,
            strerror(errno));
    } else {
        sigset_t all;
        sigset_t old;
        int err;
        /* PAM's programs get no copy */
        (void)fcntl(sv[0], F_SETFD, FD_CLOEXEC);
        /* blocked until the helper drops the main process's handlers */
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &old);

        if ((pid = fork()) == 0) {
            pwsrv_helper(sv[0], child->afpch_uid, child->afpch_hostname);
        }

        err = errno;
        pthread_sigmask(SIG_SETMASK, &old, NULL);

        if (pid == -1) {
            LOG(log_error, logtype_afpd,
                "password change for child[%u]: fork: %s", child->afpch_pid,
                strerror(err));
        }
    }

    if (pid > 0) {
        child->afpch_pwhelper = pid;
        passed = ipc_pass(child->afpch_pass_fd, IPC_PASS_CHANGEPW, 0, sv[1])
                 == 0;

        if (passed) {
            /* kept until the helper ends: XNU's collector shuts a socket
             * that only a message in flight holds */
            child->afpch_pwfd = sv[1];
            sv[1] = -1;
        } else {
            LOG(log_error, logtype_afpd,
                "password change for child[%u]: cannot pass the helper's socket "
                "to the session: %s", child->afpch_pid, strerror(errno));
        }
    }

    /* a session that gets no end hears of the refusal at once */
    if (!passed && ipc_pass(child->afpch_pass_fd, IPC_PASS_CHANGEPW, 0, -1) != 0) {
        LOG(log_error, logtype_afpd,
            "password change for child[%u]: cannot send the session a refusal: "
            "%s", child->afpch_pid, strerror(errno));
    }

    for (int i = 0; i < 2; i++) {
        if (sv[i] >= 0) {
            close(sv[i]);
        }
    }
}

/*!
 * @brief Offer sessions the password service when 'set password' is on
 *
 * @param[in,out] children  child table
 * @param[in]     obj       the main process's server object, kept for the
 *                          helpers
 */
void pwsrv_offer(server_child_t *children, AFPObj *obj)
{
    pwsrv_obj = obj;
    children->servch_changepw = (obj->options.passwdbits & PASSWD_SET)
                                ? pwsrv_start : NULL;
}
