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
 * @brief Tests of the UAMs' FPLogin, FPLoginExt and FPLoginCont requests
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#ifdef MAP_ANON
#define MAP_ANONYMOUS MAP_ANON
#endif
#endif

#define append login_request_append
#define uam_afpserver_option login_request_uam_afpserver_option
#define uam_change_password login_request_uam_change_password
#define uam_checkuser login_request_uam_checkuser
#define uam_getname login_request_uam_getname
#define uam_register login_request_uam_register
#define uam_unregister login_request_uam_unregister
#if defined(TEST_LOGIN_PASSWD)
#ifdef SHADOWPW
#include <shadow.h>
static struct spwd *login_request_getspnam(const char *name);
#define getspnam login_request_getspnam
#endif
#ifdef HAVE_CRYPT_CHECKPASS
static int login_request_crypt_checkpass(const char *password,
                                         const char *hash);
#define crypt_checkpass login_request_crypt_checkpass
#else
static char *login_request_crypt(const char *password, const char *hash);
#define crypt login_request_crypt
#endif
#include "../../etc/uams/uams_passwd.c"
#undef crypt
#undef crypt_checkpass
#undef getspnam
#define FPLOGIN passwd_login
#define FPLOGIN_EXT passwd_login_ext
#define CLEARTEXT
#define FINDS_USER
#elif defined(TEST_LOGIN_PAM) || defined(TEST_LOGIN_DHX2_PAM)
#define FAKE_PAM
/* Load the system declarations before the PAM calls are renamed */
#ifdef HAVE_PAM_PAM_APPL_H
#include <pam/pam_appl.h>
#endif
#ifdef HAVE_SECURITY_PAM_APPL_H
#include <security/pam_appl.h>
#endif
int login_request_pam_acct_mgmt(pam_handle_t *handle, int flags);
int login_request_pam_authenticate(pam_handle_t *handle, int flags);
int login_request_pam_close_session(pam_handle_t *handle, int flags);
int login_request_pam_end(pam_handle_t *handle, int status);
int login_request_pam_open_session(pam_handle_t *handle, int flags);
int login_request_pam_set_item(pam_handle_t *handle, int type,
                               const void *item);
int login_request_pam_setcred(pam_handle_t *handle, int flags);
int login_request_pam_start(const char *service, const char *user,
                            const struct pam_conv *conversation,
                            pam_handle_t **handle);
const char *login_request_pam_strerror(pam_handle_t *handle, int error);
#define pam_acct_mgmt login_request_pam_acct_mgmt
#define pam_authenticate login_request_pam_authenticate
#define pam_close_session login_request_pam_close_session
#define pam_end login_request_pam_end
#define pam_open_session login_request_pam_open_session
#define pam_set_item login_request_pam_set_item
#define pam_setcred login_request_pam_setcred
#define pam_start login_request_pam_start
#define pam_strerror login_request_pam_strerror
#ifdef TEST_LOGIN_PAM
#include "../../etc/uams/uams_pam.c"
#define FPLOGIN_EXT pam_login_ext
#define CLEARTEXT
#define FINDS_USER
#else
#include "../../etc/uams/uams_dhx2_pam.c"
#endif
#undef pam_acct_mgmt
#undef pam_authenticate
#undef pam_close_session
#undef pam_end
#undef pam_open_session
#undef pam_set_item
#undef pam_setcred
#undef pam_start
#undef pam_strerror
#define FPLOGIN pam_login
#elif defined(TEST_LOGIN_DHX_PASSWD)
/* Load libgcrypt's declarations before gcry_mpi_new() is renamed */
#include <gcrypt.h>
gcry_mpi_t login_request_gcry_mpi_new(unsigned int nbits);
#define gcry_mpi_new login_request_gcry_mpi_new
#include "../../etc/uams/uams_dhx_passwd.c"
#undef gcry_mpi_new
#define FPLOGIN passwd_login
#define DHX_KEY
#elif defined(TEST_LOGIN_DHX_PAM)
#include "../../etc/uams/uams_dhx_pam.c"
#define FPLOGIN pam_login
#define DHX_KEY
#define FINDS_USER
#elif defined(TEST_LOGIN_DHX2_PASSWD)
#include "../../etc/uams/uams_dhx2_passwd.c"
#define FPLOGIN passwd_login
#else
#error "define one TEST_LOGIN_ variant"
#endif
#undef append
#undef uam_afpserver_option
#undef uam_change_password
#undef uam_checkuser
#undef uam_getname
#undef uam_register
#undef uam_unregister

/* DHX2 reads nothing after the name: a missing pad reaches the lookup */
#if defined(TEST_LOGIN_DHX2_PASSWD) || defined(TEST_LOGIN_DHX2_PAM)
#define AFTER_PAD AFPERR_NOTAUTH
#else
#define AFTER_PAD AFPERR_PARAM
#endif

/*! A login request to make, and the answer it needs */
struct login_case {
    const char *what;
    const char *data;
    size_t len;
    size_t gap;
    int want;
};

/* UAM data, each placed gap readable bytes before an unreadable page */
static const struct login_case cases[] = {
#ifdef CLEARTEXT
    { "an 8-byte password", "\001u" "password", 10, 0, AFP_OK },
    { "a wrong 8-byte password", "\001u" "passwore", 10, 0, AFPERR_NOTAUTH },
#ifdef TEST_LOGIN_PAM
    { "an expired password", "\001e" "password", 10, 0, AFPERR_PWDEXPR },
#endif
    {
        "a 7-byte password after a pad byte", "\002uv" "\0" "passwor", 11, 1,
        AFPERR_PARAM
    },
#endif
    { "an empty request", "", 0, 0, AFPERR_PARAM },
    { "a name longer than the request", "\002a", 2, 0, AFPERR_PARAM },
    { "a name that ends the request", "\001a", 2, 1, AFTER_PAD },
#ifdef DHX_KEY
    {
        "a 4-byte Ma after a 13-byte name", "\015abcdefghijklm" "\0\0\0\0",
        18, 0, AFPERR_PARAM
    },
    {
        "a 15-byte Ma after a pad byte",
        "\002ab" "\0" "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 19, 1, AFPERR_PARAM
    },
#endif
#ifdef TEST_LOGIN_DHX_PASSWD
    {
        "a 16-byte Ma for a user the lookup does not find",
        "\002ab" "\0" "\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0", 20, 0, AFPERR_NOTAUTH
    },
#endif
};

static char username[UAM_USERNAMELEN + 1];
#ifdef FINDS_USER
/* The user the lookup finds, whose password is "password": passwd and PAM
 * check it, and DHX PAM reads Ma only for a user the lookup finds */
static struct passwd known = { .pw_name = "u", .pw_passwd = "x" };
#endif
#ifdef CLEARTEXT
/* The same user's name as an FPLoginExt gives it, in UTF-8 */
static char ext_name[] = "\003\000\001u";
/* An FPLoginExt hands the UAM the password field alone */
static const struct login_case ext_case = {
    "an 8-byte FPLoginExt password", "password", PASSWDLEN, 0, AFP_OK
};
#endif
#ifdef TEST_LOGIN_PASSWD
/* The request's password after a login that matches it */
static const char wiped[PASSWDLEN];
#endif
#ifdef FAKE_PAM
static const struct pam_conv *login_conversation;
static char fake_handle;
static int pam_closes;
static int pam_ends;
#endif
#ifdef TEST_LOGIN_DHX_PAM
static int randnum_asked;
#endif
#ifdef TEST_LOGIN_DHX_PASSWD
static int mpis_made;
#endif

/* Stand-ins for the helpers the server gives a UAM */
int login_request_uam_register(const int type, const char *path,
                               const char *name, ...)
{
    (void)type;
    (void)path;
    (void)name;
    return 0;
}

void login_request_uam_unregister(const int type, const char *name)
{
    (void)type;
    (void)name;
}

/*!
 * @brief uam_getname(), finding the test's user for any name, or no user
 *        where the UAM needs none to read the request
 */
struct passwd *login_request_uam_getname(void *private, char *name,
                                         const int len)
{
    (void)private;
    (void)name;
    (void)len;
#ifdef FINDS_USER
    return &known;
#else
    return NULL;
#endif
}

int login_request_uam_checkuser(void *private, const struct passwd *pwd)
{
    (void)private;
    (void)pwd;
    return 0;
}

int login_request_uam_change_password(void *obj, const char *user,
                                      const char *oldpw, const char *newpw)
{
    (void)obj;
    (void)user;
    (void)oldpw;
    (void)newpw;
    return AFPERR_MISC;
}

#ifdef TEST_LOGIN_PASSWD
#ifdef SHADOWPW
/*!
 * @brief getspnam(), giving every user the lookup's user's hash
 */
static struct spwd *login_request_getspnam(const char *name)
{
    static struct spwd entry;
    (void)name;
    entry.sp_pwdp = known.pw_passwd;
    return &entry;
}
#endif

#ifdef HAVE_CRYPT_CHECKPASS
/*!
 * @brief crypt_checkpass(), matching the password "password" alone
 */
static int login_request_crypt_checkpass(const char *password,
                                         const char *hash)
{
    (void)hash;
    return strcmp(password, "password") == 0 ? 0 : -1;
}
#else
/*!
 * @brief crypt(), giving back the hash for the password "password" alone
 */
static char *login_request_crypt(const char *password, const char *hash)
{
    return strcmp(password, "password") == 0 ? (char *)hash : "*";
}
#endif
#endif

#ifdef FAKE_PAM
/*!
 * @brief pam_start(), keeping the conversation for pam_authenticate()
 */
int login_request_pam_start(const char *service, const char *user,
                            const struct pam_conv *conversation,
                            pam_handle_t **handle)
{
    (void)service;
    (void)user;
    login_conversation = conversation;
    *handle = (pam_handle_t *)&fake_handle;
    return PAM_SUCCESS;
}

/*!
 * @brief pam_authenticate(), asking the conversation for the password and
 *        taking "password" alone, and none of a user whose name starts with m
 */
int login_request_pam_authenticate(pam_handle_t *handle, int flags)
{
    struct pam_message message = { PAM_PROMPT_ECHO_OFF, "Password:" };
#ifdef HAVE_PAM_CONV_CONST_PAM_MESSAGE
    const struct pam_message *message_ptr = &message;
#else
    struct pam_message *message_ptr = &message;
#endif
    struct pam_response *response = NULL;
    int taken;
    (void)handle;
    (void)flags;
    taken = login_conversation->conv(1, &message_ptr, &response,
                                     login_conversation->appdata_ptr)
            == PAM_SUCCESS && response != NULL && response->resp != NULL
            && strcmp(response->resp, "password") == 0;

    if (response != NULL) {
        free(response->resp);
        free(response);
    }

    if (PAM_username[0] == 'm') {
        return PAM_MAXTRIES;
    }

    return taken ? PAM_SUCCESS : PAM_AUTH_ERR;
}

/*!
 * @brief pam_close_session(), counting its calls
 */
int login_request_pam_close_session(pam_handle_t *handle, int flags)
{
    (void)handle;
    (void)flags;
    pam_closes++;
    return PAM_SUCCESS;
}

/*!
 * @brief pam_end(), counting its calls
 */
int login_request_pam_end(pam_handle_t *handle, int status)
{
    (void)handle;
    (void)status;
    pam_ends++;
    return PAM_SUCCESS;
}

/*!
 * @brief pam_acct_mgmt(), asking a user whose name starts with e for a new
 *        password and refusing one whose name starts with d
 */
int login_request_pam_acct_mgmt(pam_handle_t *handle, int flags)
{
    (void)handle;
    (void)flags;

    if (PAM_username[0] == 'd') {
        return PAM_ACCT_EXPIRED;
    }

    return PAM_username[0] == 'e' ? PAM_NEW_AUTHTOK_REQD : PAM_SUCCESS;
}

/*!
 * @brief pam_open_session(), refusing a user whose name ends in x
 */
int login_request_pam_open_session(pam_handle_t *handle, int flags)
{
    (void)handle;
    (void)flags;
    return PAM_username[strlen(PAM_username) - 1] == 'x' ? PAM_SESSION_ERR
           : PAM_SUCCESS;
}

/* The other PAM steps of a login succeed */
int login_request_pam_set_item(pam_handle_t *handle, int type,
                               const void *item)
{
    (void)handle;
    (void)type;
    (void)item;
    return PAM_SUCCESS;
}

int login_request_pam_setcred(pam_handle_t *handle, int flags)
{
    (void)handle;
    (void)flags;
    return PAM_SUCCESS;
}

const char *login_request_pam_strerror(pam_handle_t *handle, int error)
{
    (void)handle;
    (void)error;
    return "refused";
}
#endif

#ifdef TEST_LOGIN_DHX_PASSWD
/*!
 * @brief gcry_mpi_new(), counting the MPIs it makes
 */
gcry_mpi_t login_request_gcry_mpi_new(unsigned int nbits)
{
    mpis_made++;
    return gcry_mpi_new(nbits);
}
#endif

/*!
 * @brief uam_afpserver_option(), answering for the user name buffer alone,
 *        and for DHX PAM noting a request for the random number
 */
int login_request_uam_afpserver_option(void *private, const int what,
                                       void *option, size_t *len)
{
    (void)private;
#ifdef TEST_LOGIN_DHX_PAM

    if (what == UAM_OPTION_RANDNUM) {
        randnum_asked = 1;
    }

#endif

    if (what != UAM_OPTION_USERNAME) {
        return -1;
    }

    *(char **)option = username;
    *len = sizeof(username) - 1;
    return 0;
}

#ifdef CLEARTEXT
void login_request_append(struct papfile *pf, const char *data, int len)
{
    (void)pf;
    (void)data;
    (void)len;
}
#endif

/*!
 * @brief Log in with UAM data that end gap bytes before the last byte of a
 *        readable page, with an unreadable page after it
 *
 * @param[in] mapping    the two pages
 * @param[in] page_size  size of a page
 * @param[in] name       the user name of an FPLoginExt, or NULL for an
 *                       FPLogin, whose data hold the name
 * @param[in] c          the request
 * @returns the UAM's answer
 */
static int login_at_page_end(char *mapping, long page_size, char *name,
                             const struct login_case *c)
{
    struct passwd *pwd = NULL;
    char rbuf[1024];
    size_t rbuflen = sizeof(rbuf);
    char *ibuf = mapping + page_size - c->gap - c->len;
    memcpy(ibuf, c->data, c->len);
#ifdef CLEARTEXT

    if (name != NULL) {
        return FPLOGIN_EXT(NULL, name, &pwd, ibuf, c->len, rbuf, &rbuflen);
    }

#else
    (void)name;
#endif
    return FPLOGIN(NULL, &pwd, (void *)ibuf, c->len, (void *)rbuf, &rbuflen);
}

/*!
 * @brief Check a login's answer, and what the UAM leaves behind
 *
 * @param[in] what    the request, for the messages
 * @param[in] result  the UAM's answer
 * @param[in] want    the answer the request needs
 * @param[in] end     the byte after the request
 * @returns the number of checks that failed
 */
static int check_login(const char *what, int result, int want,
                       const char *end)
{
    int failures = 0;

    if (result != want) {
        fprintf(stderr, "%s: login answered %d, not %d\n", what, result, want);
        failures++;
    }

#ifdef TEST_LOGIN_PASSWD

    if (result == AFP_OK && memcmp(end - PASSWDLEN, wiped, PASSWDLEN) != 0) {
        fprintf(stderr, "%s: the request still holds the password\n", what);
        failures++;
    }

#else
    (void)end;
#endif
#ifdef TEST_LOGIN_PAM

    if (PAM_password != NULL) {
        fprintf(stderr, "%s: PAM_password still names the copy\n", what);
        failures++;
    }

    /* A refused login ends its PAM handle; one that succeeds keeps it */
    if (pam_ends != (result == AFPERR_NOTAUTH) || pam_closes != 0) {
        fprintf(stderr, "%s: pam_end() ran %d times, pam_close_session() %d\n",
                what, pam_ends, pam_closes);
        failures++;
    }

    pam_ends = 0;
#endif
#ifdef TEST_LOGIN_DHX_PAM

    if (randnum_asked) {
        fprintf(stderr, "%s: the UAM went on to the random number\n", what);
        failures++;
    }

    randnum_asked = 0;
#endif
#ifdef TEST_LOGIN_DHX_PASSWD

    /* A refused login makes neither Mb nor K; this build's are all refused */
    if (mpis_made != 0) {
        fprintf(stderr, "%s: gcry_mpi_new() ran %d times\n", what, mpis_made);
        failures++;
    }

    mpis_made = 0;
#endif
    return failures;
}

#ifdef TEST_LOGIN_DHX2_PAM
/*!
 * @brief Send an FPLoginCont that continues no exchange, its session ID
 *        ending at an unreadable page
 *
 * @param[in] mapping    the two pages
 * @param[in] page_size  size of a page
 * @returns the number of checks that failed
 */
static int check_logincont(char *mapping, long page_size)
{
    struct passwd *pwd = NULL;
    char rbuf[1024];
    /* afpd hands FPLoginCont the whole reply buffer as its length */
    size_t rbuflen = sizeof(rbuf);
    char *ibuf = mapping + page_size - sizeof(uint16_t);
    int result;
    memset(ibuf, 0, sizeof(uint16_t));
    result = pam_logincont(NULL, &pwd, ibuf, sizeof(uint16_t), rbuf, &rbuflen);

    if (result != AFPERR_PARAM || rbuflen != 0) {
        fprintf(stderr, "FPLoginCont of no exchange answered %d, %zu bytes\n",
                result, rbuflen);
        return 1;
    }

    return 0;
}

/*! The last request of a DHX2 login, and what it needs */
struct last_step {
    const char *what;
    char *user;            /*!< picks the PAM stand-ins' answers */
    const char *password;
    unsigned char passwdbits;
    int want;
    bool served;           /*!< the login opens a session */
};

static const struct last_step last_steps[] = {
    { "a login", "u", "password", PASSWD_SET, AFP_OK, true },
    { "a wrong password", "u", "passwore", PASSWD_SET, AFPERR_NOTAUTH, false },
    {
        "an account that may not log in", "d", "password", PASSWD_SET,
        AFPERR_NOTAUTH, false
    },
    {
        "an expired password", "e", "password", PASSWD_SET, AFPERR_PWDEXPR,
        true
    },
    {
        "an expired password without 'set password'", "e", "password",
        PASSWD_NOSAVE, AFPERR_PWDEXPR, false
    },
    {
        "a wrong password of an expired account", "e", "passwore", PASSWD_SET,
        AFPERR_NOTAUTH, false
    },
    {
        "an expired password that gets no PAM session", "ex", "password",
        PASSWD_SET, AFPERR_PWDEXPR, false
    },
    {
        "a password after too many tries", "m", "password", PASSWD_SET,
        AFPERR_PWDEXPR, false
    },
};

/*!
 * @brief End a DHX2 login's exchange with a key and a server nonce of zeros,
 *        and log out of a session that it opens
 *
 * @param[in] c  the request
 * @returns the number of checks that failed
 */
static int check_last_step(const struct last_step *c)
{
    static const char iv[] = "LWallace";
    static AFPObj obj;
    static struct passwd user;
    unsigned char key[16] = { 0 };
    char ibuf[2 + 16 + PASSWDBUFLEN] = { 0 };
    char rbuf[1];
    size_t rbuflen = sizeof(rbuf);
    struct passwd *pwd = NULL;
    gcry_cipher_hd_t ctx;
    int failures = 0;
    int result;
    obj.options.passwdbits = c->passwdbits;
    user.pw_name = c->user;
    dhxpwd = &user;
    PAM_username = c->user;
    K_hash_len = sizeof(key);
    K_MD5hash = calloc(1, sizeof(key));
    serverNonce = gcry_mpi_new(0);
    dhx2_state = DHX2_STATE_EXPECT_CONT2;
    /* the server's nonce plus 1, and the password */
    ibuf[2 + 15] = 1;
    memcpy(ibuf + 2 + 16, c->password, strlen(c->password));

    if (gcry_cipher_open(&ctx, GCRY_CIPHER_CAST5, GCRY_CIPHER_MODE_CBC, 0) != 0
            || gcry_cipher_setkey(ctx, key, sizeof(key)) != 0
            || gcry_cipher_setiv(ctx, iv, 8) != 0
            || gcry_cipher_encrypt(ctx, ibuf + 2, sizeof(ibuf) - 2, NULL, 0)
            != 0) {
        fprintf(stderr, "%s: libgcrypt failed\n", c->what);
        return 1;
    }

    gcry_cipher_close(ctx);
    result = logincont2(&obj, &pwd, ibuf, sizeof(ibuf), rbuf, &rbuflen);

    if (result != c->want || pwd != (c->served ? &user : NULL)
            || pam_ends != !c->served) {
        fprintf(stderr, "%s: login answered %d, not %d, with %s user, and "
                        "pam_end() ran %d times\n", c->what, result, c->want,
                pwd != NULL ? "a" : "no", pam_ends);
        failures++;
    }

    if (pwd != NULL) {
        pam_logout();
    }

    if (pam_closes != (pwd != NULL) || pam_ends != 1) {
        fprintf(stderr, "%s: after the logout pam_close_session() had run %d "
                        "times, pam_end() %d\n", c->what, pam_closes, pam_ends);
        failures++;
    }

    pam_closes = pam_ends = 0;
    return failures;
}
#endif

/*!
 * @brief Make the build's login requests before an unreadable page
 *
 * @returns EXIT_SUCCESS when every check passes, else EXIT_FAILURE
 */
int main(void)
{
    const long page_size = sysconf(_SC_PAGESIZE);
    char *mapping;
    int failures = 0;

    if (page_size <= 0) {
        fprintf(stderr, "invalid page size\n");
        return EXIT_FAILURE;
    }

    mapping = mmap(NULL, (size_t)page_size * 2, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    if (mapping == MAP_FAILED) {
        perror("mmap");
        return EXIT_FAILURE;
    }

    if (mprotect(mapping + page_size, (size_t)page_size, PROT_NONE) != 0) {
        perror("mprotect");
        munmap(mapping, (size_t)page_size * 2);
        return EXIT_FAILURE;
    }

#ifdef CLEARTEXT
    failures += check_login(ext_case.what,
                            login_at_page_end(mapping, page_size, ext_name,
                                              &ext_case),
                            ext_case.want, mapping + page_size);
#endif

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct login_case *c = &cases[i];
        failures += check_login(c->what,
                                login_at_page_end(mapping, page_size, NULL, c),
                                c->want, mapping + page_size - c->gap);
    }

#ifdef TEST_LOGIN_DHX2_PAM
    failures += check_logincont(mapping, page_size);
    set_charset_name(CH_UNIX, "UTF8");
    set_charset_name(CH_MAC, "MAC_ROMAN");

    if (!gcry_check_version(UAM_NEED_LIBGCRYPT_VERSION)) {
        fprintf(stderr, "libgcrypt is too old\n");
        failures++;
    } else {
        for (size_t i = 0; i < sizeof(last_steps) / sizeof(last_steps[0]); i++) {
            failures += check_last_step(&last_steps[i]);
        }
    }

#endif
    munmap(mapping, (size_t)page_size * 2);
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
