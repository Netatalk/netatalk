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
 * @brief The afpd master's password service: a root helper per change
 *
 * A local account's password is root's to store. Per change the master forks
 * a helper, which runs PAM as passwd(1) does for the session's own account.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_PR_SET_NO_NEW_PRIVS
#include <sys/prctl.h>
#endif
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef HAVE_SECURITY_PAM_APPL_H
#include <security/pam_appl.h>
#endif
#ifdef HAVE_PAM_PAM_APPL_H
#include <pam/pam_appl.h>
#endif

#include <atalk/afp.h>
#include <atalk/compat.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/server_child.h>
#include <atalk/server_ipc.h>
#include <atalk/uam.h>
#include <atalk/util.h>

#include "passwd_service.h"

/* what the helper's PAM prompts get */
struct pwsrv_answers {
    const char *user;
    const char *password;
    const char *first;      /*!< the first password prompt's answer, or NULL */
};

/*!
 * @brief Change the session user's password through the master's service
 *
 * The master passes a socket whose other end the helper holds. The wait for
 * the pass ends with it, the master's end or the session's; the wait for the
 * answer ends with the answer, the socket's close, or the session's end.
 *
 * @param[in] private  session object
 * @param[in] user     the login's user name
 * @param[in] oldpw    current password
 * @param[in] newpw    new password
 * @returns the helper's AFP result, AFPERR_PARAM for a field too long, or
 *          AFPERR_MISC when the master refuses or no answer comes
 */
int uam_change_password(void *private, const char *user, const char *oldpw,
                        const char *newpw)
{
    AFPObj *obj = private;
    struct pwsrv_request req;
    int32_t result = AFPERR_MISC;
    int fd;
    memset(&req, 0, sizeof(req));

    if (strlcpy(req.user, user, sizeof(req.user)) >= sizeof(req.user)
            || strlcpy(req.oldpw, oldpw, sizeof(req.oldpw)) >= sizeof(req.oldpw)
            || strlcpy(req.newpw, newpw, sizeof(req.newpw)) >= sizeof(req.newpw)) {
        explicit_bzero(&req, sizeof(req));
        return AFPERR_PARAM;
    }

    if (ipc_child_write(obj, IPC_CHANGEPW, 0, "") != 0
            || (fd = ipc_passed(obj, IPC_PASS_CHANGEPW, NULL, true)) == -1) {
        LOG(log_error, logtype_afpd, "password change for %s: %s", user,
            obj->ending != NULL && *obj->ending ? "the session ends"
            : "refused by the afpd master, whose log gives the reason");
        explicit_bzero(&req, sizeof(req));
        return AFPERR_MISC;
    }

    if (writet(fd, &req, sizeof(req), 1, 0) != (ssize_t)sizeof(req)
            || atalk_sigpipe_wait(fd, obj->ending) != 0
            || readt(fd, &result, sizeof(result), 1, 0)
            != (ssize_t)sizeof(result)) {
        LOG(log_error, logtype_afpd, "password change for %s: %s", user,
            obj->ending != NULL && *obj->ending
            ? "the session ends before the helper's answer came"
            : "the helper gave no answer");
        result = AFPERR_MISC;
    } else {
        /* the helper's close as it exits frees the session's next change */
        (void)atalk_sigpipe_wait(fd, obj->ending);
    }

    explicit_bzero(&req, sizeof(req));
    close(fd);
    return result;
}

/*!
 * @brief Check that a password change names the session's own account
 *
 * The uid comes from the login report: under force user, the forced user's.
 *
 * @param[in] req  the request as the helper read it
 * @param[in] uid  the session's user
 * @returns AFP_OK, AFPERR_PARAM for a field without its NUL, or AFPERR_ACCESS
 *          for a name that is not the session's user
 */
int pwsrv_check_request(const struct pwsrv_request *req, uid_t uid)
{
    const struct passwd *pw;

    if (memchr(req->user, '\0', sizeof(req->user)) == NULL
            || memchr(req->oldpw, '\0', sizeof(req->oldpw)) == NULL
            || memchr(req->newpw, '\0', sizeof(req->newpw)) == NULL) {
        return AFPERR_PARAM;
    }

    if ((pw = getpwnam(req->user)) == NULL || pw->pw_uid != uid) {
        return AFPERR_ACCESS;
    }

    return AFP_OK;
}

/*!
 * @brief Answer the helper's PAM prompts with the user name and a password
 *
 * @param[in]  num_msg      number of messages
 * @param[in]  msg          PAM messages
 * @param[out] resp         receives the responses
 * @param[in]  appdata_ptr  the struct pwsrv_answers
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

    if (num_msg < 1 || (reply = calloc(num_msg, sizeof(*reply))) == NULL) {
        return PAM_CONV_ERR;
    }

    for (int i = 0; i < num_msg; i++) {
        const char *answer;

        switch (msg[i]->msg_style) {
        case PAM_PROMPT_ECHO_ON:
            answer = answers->user;
            break;

        case PAM_PROMPT_ECHO_OFF:
            answer = answers->first ? answers->first : answers->password;
            answers->first = NULL;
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
    uam_log_pam_failure(log_info, "password change", user, step,
                        pam_strerror(pamh, err), err, saved_errno);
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
 * @brief Change a password with PAM, as passwd(1) does
 *
 * chauthtok runs with the user's real uid, which PAM modules take for a user
 * running passwd(1): they ask for the current password and apply the rules.
 *
 * @param[in] user   user whose password changes
 * @param[in] uid    that user's uid
 * @param[in] rhost  the client's address, or NULL
 * @param[in] oldpw  current password
 * @param[in] newpw  new password
 * @returns AFP_OK, AFPERR_NOTAUTH or AFPERR_ACCESS for a refusal, AFPERR_MISC
 *          for a failed setreuid, or AFPERR_PARAM when PAM does not start
 */
static int32_t pwsrv_pam_change(const char *user, uid_t uid, const char *rhost,
                                const char *oldpw, const char *newpw)
{
    struct pwsrv_answers answers = { user, oldpw, NULL };
    struct pam_conv conv = { pwsrv_conv, &answers };
    pam_handle_t *pamh;
    const char *step = NULL;
    int32_t ret = AFP_OK;
    int err;

    if ((err = pam_start("netatalk", user, &conv, &pamh)) != PAM_SUCCESS) {
        pwsrv_log_pam(NULL, user, "pam_start", err);
        return AFPERR_PARAM;
    }

    pam_set_item(pamh, PAM_TTY, "afpd");

    if (rhost) {
        pam_set_item(pamh, PAM_RHOST, rhost);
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
    } else if (geteuid() == 0 && setreuid(uid, 0) != 0) {
        LOG(log_error, logtype_afpd, "password change for uid %u: setreuid: %s",
            (unsigned int)uid, strerror(errno));
        ret = AFPERR_MISC;
    } else {
        const int flags = err == PAM_NEW_AUTHTOK_REQD
                          ? PAM_CHANGE_EXPIRED_AUTHTOK : 0;
        answers.password = newpw;
        answers.first = oldpw;

        if ((err = pam_chauthtok(pamh, flags)) != PAM_SUCCESS) {
            step = "pam_chauthtok";
            ret = AFPERR_ACCESS;
        }
    }

    if (step) {
        pwsrv_log_pam(pamh, user, step, err);
    }

    pam_end(pamh, err);
    return ret;
}

/*!
 * @brief Serve one password change as root, then exit
 *
 * @param[in] fd     request socket
 * @param[in] uid    the session's user, from its login report
 * @param[in] rhost  the client's address, from its login report
 */
static void pwsrv_helper(int fd, uid_t uid, const char *rhost)
{
    const struct rlimit nocore = { 0, 0 };
    struct pwsrv_request req;
    sigset_t none;
    int32_t result;
    server_reset_signal();
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, NULL);
    /* a PAM module's file takes no mode from the master's umask of 0 */
    (void)umask(077); //NOSONAR c:S5849: the mask narrows the helper's files to their owner

    /* no core: it would hold the master's memory */
    if (setrlimit(RLIMIT_CORE, &nocore) != 0
#ifdef HAVE_PR_SET_NO_NEW_PRIVS
            || prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0
#endif
       ) {
        LOG(log_error, logtype_afpd,
            "password change for uid %u: the helper cannot turn off its core "
            "dumps: %s", (unsigned int)uid, strerror(errno));
        _exit(1);
    }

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

    if ((result = pwsrv_check_request(&req, uid)) == AFP_OK) {
        result = pwsrv_pam_change(req.user, uid, rhost, req.oldpw, req.newpw);
    } else {
        LOG(log_warning, logtype_afpd,
            "password change for uid %u: refused, %s", (unsigned int)uid,
            result == AFPERR_PARAM ? "an unterminated field"
            : "not the session's account");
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

    /* a helper whose end closed may exit before its SIGCHLD is handled */
    if (child->afpch_pwhelper != 0
            && waitpid(child->afpch_pwhelper, NULL, WNOHANG)
            == child->afpch_pwhelper) {
        server_child_helper_clear(child);
    }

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
        /* PAM's programs get no copy */
        (void)fcntl(sv[0], F_SETFD, FD_CLOEXEC);
        /* blocked until the helper drops the master's handlers */
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &old);

        if ((pid = fork()) == 0) {
            pwsrv_helper(sv[0], child->afpch_uid, child->afpch_hostname);
        }

        pthread_sigmask(SIG_SETMASK, &old, NULL);

        if (pid == -1) {
            LOG(log_error, logtype_afpd,
                "password change for child[%u]: fork: %s", child->afpch_pid,
                strerror(errno));
        } else {
            child->afpch_pwhelper = pid;
        }
    }

    if (pid > 0) {
        passed = ipc_pass(child->afpch_pass_fd, IPC_PASS_CHANGEPW, 0, sv[1])
                 == 0;

        if (passed) {
            /* kept until the helper ends: XNU's collector shuts a socket
             * that only a message in flight holds */
            child->afpch_pwfd = sv[1];
            sv[1] = -1;
        } else {
            LOG(log_error, logtype_afpd,
                "password change for child[%u]: no end to the session: %s",
                child->afpch_pid, strerror(errno));
        }
    }

    /* a session that gets no end hears of the refusal at once */
    if (!passed && ipc_pass(child->afpch_pass_fd, IPC_PASS_CHANGEPW, 0, -1) != 0) {
        LOG(log_error, logtype_afpd,
            "password change for child[%u]: no answer to the session: %s",
            child->afpch_pid, strerror(errno));
    }

    for (int i = 0; i < 2; i++) {
        if (sv[i] >= 0) {
            close(sv[i]);
        }
    }
}
