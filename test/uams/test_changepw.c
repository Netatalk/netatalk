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
 * @brief Tests of the UAMs' password changes and of DHX2's login with an expired
 *        password, the test playing the client and PAM
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <locale.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <atalk/afp.h>
#include <atalk/compat.h>
#include <atalk/uam.h>

/* the password that the server has, and the one that it gets */
#define OLDPW "oldpass1"
#define NEWPW "newpass1"

#ifdef TEST_CHANGEPW_RANDNUM
/* no PAM */
#define REFUSED ""
#define CHANGED ""
#else
#define FAKE_PAM
#include "../../etc/uams/pam_common.h"
#define REFUSED "start afpd client auth:other end "
#define CHECKED "start afpd client auth:old acct "
#define CHANGED CHECKED "chauthtok:old,old,old,new,new,new, end "
#define CHECKED_NEW "start afpd client auth:new "
#define LOGGED_IN CHECKED "cred open close end "
#endif

/* 64 times the e with an acute accent, 2 bytes each in UTF-8 */
#define E_ACUTE_8 "\216\216\216\216\216\216\216\216"
#define E_ACUTE_64 E_ACUTE_8 E_ACUTE_8 E_ACUTE_8 E_ACUTE_8 \
                   E_ACUTE_8 E_ACUTE_8 E_ACUTE_8 E_ACUTE_8

/*! A change or a login, the UAM's answer, and PAM's part in it */
static const struct change_case {
    const char *what;
    int want;
    const char *steps;    /*!< what PAM gets to do */
    const char *oldpw;    /*!< the client's, if not OLDPW */
    const char *newpw;    /*!< the client's, if not NEWPW */
    size_t cut;           /*!< bytes that the last request lacks */
    int start;
    int authenticate[2];  /*!< for the right password, old and new */
    int acct_mgmt[2];     /*!< with the old and the new password */
    int chauthtok;
    const char *pam[2];   /*!< both as PAM has them, if not as the client */
    bool login;           /*!< a login with oldpw and a logout, not a change */
    bool unchangeable;    /*!< 'set password' is off */
    int open_session;
} cases[] = {
    { "a change", AFP_OK, CHANGED },
    { "a wrong old password", AFPERR_NOTAUTH, REFUSED, .oldpw = "oldpass2" },
    { "equal passwords", AFPERR_PWDSAME, "", .newpw = OLDPW },
    { "a request one byte short", AFPERR_PARAM, "", .cut = 1 },
#ifdef FAKE_PAM
    {
        "an expired password", AFP_OK, CHANGED CHECKED_NEW "acct end ",
        .acct_mgmt = { PAM_NEW_AUTHTOK_REQD }
    },
    {
        "an expired password that PAM does not store", AFPERR_ACCESS,
        CHANGED CHECKED_NEW "end ", .acct_mgmt = { PAM_NEW_AUTHTOK_REQD },
        .authenticate = { PAM_SUCCESS, PAM_AUTH_ERR }
    },
    {
        "an expired password that stays expired", AFPERR_ACCESS,
        CHANGED CHECKED_NEW "acct end ",
        .acct_mgmt = { PAM_NEW_AUTHTOK_REQD, PAM_NEW_AUTHTOK_REQD }
    },
    {
        "a new password that PAM refuses", AFPERR_ACCESS, CHANGED,
        .acct_mgmt = { PAM_NEW_AUTHTOK_REQD }, .chauthtok = PAM_AUTHTOK_ERR
    },
    {
        "a password called expired before its check", AFPERR_NOTAUTH,
        "start afpd client auth:old end ",
        .authenticate = { PAM_NEW_AUTHTOK_REQD }
    },
    {
        "an account that may not log in", AFPERR_NOTAUTH, CHECKED "end ",
        .acct_mgmt = { PAM_ACCT_EXPIRED }
    },
    {
        "a PAM that asks without end", AFPERR_ACCESS, CHECKED "chauthtok:end ",
        .chauthtok = PAM_TRY_AGAIN
    },
    {
        "a PAM that does not start", AFPERR_PARAM, "start ",
        .start = PAM_SERVICE_ERR
    },
#endif
#ifdef TEST_CHANGEPW_PAM
    {
        "a printer login", AFP_OK,
        "start papd client auth:old acct open close end ", .login = true
    },
#endif
#ifdef TEST_CHANGEPW_DHX2
    {
        "characters outside ASCII", AFP_OK, CHANGED, .oldpw = "p\212ss",
        .newpw = "n\216w", .pam = { "p\303\244ss", "n\303\251w" }
    },
    /* Mac Greek has no character for 0xff */
    { "an old one that does not convert", AFPERR_NOTAUTH, "", .oldpw = "o\377" },
    { "a new one that does not convert", AFPERR_PWDPOLCY, "", .newpw = "n\377" },
    {
        "a new one of 256 bytes in UTF-8", AFPERR_PWDPOLCY, "",
        .newpw = E_ACUTE_64 E_ACUTE_64
    },
    { "a login", AFP_OK, LOGGED_IN, .login = true },
    {
        "an expired login", AFPERR_PWDEXPR, LOGGED_IN, .login = true,
        .acct_mgmt = { PAM_NEW_AUTHTOK_REQD }
    },
    {
        "an expired login without 'set password'", AFPERR_PWDEXPR,
        CHECKED "end ", .login = true, .unchangeable = true,
        .acct_mgmt = { PAM_NEW_AUTHTOK_REQD }
    },
    {
        "a login with a wrong password", AFPERR_NOTAUTH, REFUSED,
        .login = true, .oldpw = "oldpass2"
    },
    {
        "an expired login without a PAM session", AFPERR_PWDEXPR,
        CHECKED "cred open end ", .login = true,
        .acct_mgmt = { PAM_NEW_AUTHTOK_REQD }, .open_session = PAM_SESSION_ERR
    },
    {
        "a login to an account that may not log in", AFPERR_NOTAUTH,
        CHECKED "end ", .login = true, .acct_mgmt = { PAM_ACCT_EXPIRED }
    },
#endif
};

static const struct change_case *now;
static char username[] = "u";
static char steps[128];
static int starts;

#ifdef FAKE_PAM
static const struct pam_conv *conversation;

#define NOTE(...) \
    snprintf(steps + strlen(steps), sizeof(steps) - strlen(steps), __VA_ARGS__)

/*!
 * @brief Ask the UAM's conversation for a password, after a text and a prompt
 *        for the name
 *
 * @param[in] prompt  PAM's text, which some systems declare without const
 * @returns "old", "new", "other", or "none"
 */
static const char *ask(char *prompt)
{
    struct pam_message messages[] = {
        { PAM_TEXT_INFO, "Welcome" }, { PAM_PROMPT_ECHO_ON, "login: " },
        { PAM_PROMPT_ECHO_OFF, prompt }
    };
    uams_pam_message *ptrs[] = { &messages[0], &messages[1], &messages[2] };
    struct pam_response *reply = NULL;
    const char *which = "none";

    if (conversation->conv(3, ptrs, &reply, conversation->appdata_ptr)
            == PAM_SUCCESS) {
        which = reply[0].resp != NULL || strcmp(reply[1].resp, username) != 0
                ? "other" : strcmp(reply[2].resp, now->pam[0]) == 0 ? "old"
                : strcmp(reply[2].resp, now->pam[1]) == 0 ? "new" : "other";
        free(reply[1].resp);
        free(reply[2].resp);
        free(reply);
    }

    return which;
}

static int fake_pam_start(const char *service _U_, const char *user _U_,
                          const struct pam_conv *conv, pam_handle_t **handle)
{
    static char pam;
    conversation = conv;
    *handle = (pam_handle_t *)&pam;
    starts++;
    NOTE("start ");
    return now->start;
}

static int fake_pam_set_item(pam_handle_t *handle _U_, int type,
                             const void *item)
{
    if (type == PAM_TTY || type == PAM_RHOST) {
        NOTE("%s ", (const char *)item);
    }

    return PAM_SUCCESS;
}

static int fake_pam_authenticate(pam_handle_t *handle _U_, int flags _U_)
{
    const char *which = ask("Password: ");
    NOTE("auth:%s ", which);
    return strcmp(which, starts == 1 ? "old" : "new") == 0
           ? now->authenticate[starts - 1] : PAM_AUTH_ERR;
}

static int fake_pam_acct_mgmt(pam_handle_t *handle _U_, int flags _U_)
{
    NOTE("acct ");
    return now->acct_mgmt[starts - 1];
}

/*!
 * @brief pam_chauthtok(), asking for the old password as SSSD, winbind, and
 *        OpenPAM do
 */
static int fake_pam_chauthtok(pam_handle_t *handle _U_, int flags _U_)
{
    static char *const prompts[] = {
        "Current Password: ", "(current) NT password: ", "Old Password:",
        "New password: ", "Retype new password: ", NULL
    };
    NOTE("%s", strcmp(setlocale(LC_MESSAGES, NULL), "C") == 0 ? "chauthtok:"
         : "translated:");

    if (now->chauthtok == PAM_TRY_AGAIN) {
        int asked = 0;

        while (asked < 1000 && strcmp(ask("New password: "), "new") == 0) {
            asked++;
        }

        return asked < 1000 ? PAM_CONV_ERR : PAM_SUCCESS;
    }

    for (size_t i = 0; i < sizeof(prompts) / sizeof(prompts[0]); i++) {
        NOTE("%s,", ask(prompts[i]));
    }

    NOTE(" ");
    return now->chauthtok;
}

static int fake_pam_setcred(pam_handle_t *handle _U_, int flags _U_)
{
    NOTE("cred ");
    return PAM_SUCCESS;
}

static int fake_pam_open_session(pam_handle_t *handle _U_, int flags _U_)
{
    NOTE("open ");
    return now->open_session;
}

static int fake_pam_close_session(pam_handle_t *handle _U_, int flags _U_)
{
    NOTE("close ");
    return PAM_SUCCESS;
}

static int fake_pam_end(pam_handle_t *handle _U_, int status _U_)
{
    NOTE("end ");
    return PAM_SUCCESS;
}

static const char *fake_pam_strerror(const pam_handle_t *handle _U_,
                                     int error _U_)
{
    return "refused";
}

#define pam_start fake_pam_start
#define pam_set_item fake_pam_set_item
#define pam_authenticate fake_pam_authenticate
#define pam_acct_mgmt fake_pam_acct_mgmt
#define pam_chauthtok fake_pam_chauthtok
#define pam_setcred fake_pam_setcred
#define pam_open_session fake_pam_open_session
#define pam_close_session fake_pam_close_session
#define pam_end fake_pam_end
#define pam_strerror fake_pam_strerror
#include "../../etc/uams/pam_common.c"
#endif

#if defined(TEST_CHANGEPW_PAM)
#include "../../etc/uams/uams_pam.c"
#elif defined(TEST_CHANGEPW_DHX)
#include "../../etc/uams/uams_dhx_pam.c"
#elif defined(TEST_CHANGEPW_DHX2)
#include "../../etc/uams/uams_dhx2_pam.c"
#elif defined(TEST_CHANGEPW_RANDNUM)
#ifdef USE_CRACKLIB
#include <crack.h>
/* cracklib ends a process that finds no dictionary */
#define FascistCheck(password, dictionary) NULL
#endif
#include "../../etc/uams/uams_randnum.c"
#endif

/* Randnum's password file */
static char pwfile[64];

int uam_register(const int type _U_, const char *path _U_,
                 const char *name _U_, ...)
{
    return 0;
}

void uam_unregister(const int type _U_, const char *name _U_)
{
    /* Test stub: no UAM registration state is maintained. */
}

struct passwd *uam_getname(void *private _U_, char *name _U_,
                           const int len _U_)
{
    static struct passwd user = { .pw_name = username };
    return &user;
}

int uam_checkuser(void *private _U_, const struct passwd *pwd _U_)
{
    return 0;
}

int uam_afpserver_option(void *private _U_, const int what, void *option,
                         size_t *len)
{
    static char name[8];

    switch (what) {
    case UAM_OPTION_USERNAME:
        *(char **)option = name;
        *len = sizeof(name) - 1;
        return 0;

    case UAM_OPTION_CLIENTNAME:
        *(const char **)option = "client";
        return 0;

    case UAM_OPTION_RANDNUM:
        memset(option, 0x21, *len);
        return 0;

    case UAM_OPTION_PASSWDOPT:
        *(char **)option = pwfile;
        *len = strlen(pwfile);
        return 0;

    default:
        return -1;
    }
}

#ifdef TEST_CHANGEPW_PAM
void append(struct papfile *pf _U_, const char *data _U_, int len _U_)
{
    /* Test stub: a printer login's answer goes nowhere. */
}

/*!
 * @brief Send ClearTxt a change between two passwords of 8 bytes, or a printer
 *        login
 *
 * @returns the UAM's answer
 */
static int change(const struct change_case *c)
{
    char ibuf[2 * PASSWDLEN];

    if (c->login) {
        char line[] = "(u) (" OLDPW ")";
        char name[UAM_USERNAMELEN + 1] = "";
        hostname = "client";
        return pam_printer(line, line + sizeof(line) - 1, name, NULL);
    }

    memcpy(ibuf, c->oldpw, PASSWDLEN);
    memcpy(ibuf + PASSWDLEN, c->newpw, PASSWDLEN);
    return pam_changepw(NULL, username, NULL, ibuf, sizeof(ibuf) - c->cut,
                        NULL, NULL);
}
#endif

#ifdef TEST_CHANGEPW_RANDNUM
/*!
 * @brief Write text to a file
 *
 * @returns 0, or -1
 */
static int put_file(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");

    if (fp == NULL) {
        return -1;
    }

    const int put = fputs(text, fp);
    return fclose(fp) == 0 && put >= 0 ? 0 : -1;
}

/*!
 * @brief Encrypt a password with DES under another
 *
 * @returns 0, or -1 when libgcrypt fails
 */
static int des(const char *key, const char *password, char *out)
{
    gcry_cipher_hd_t ctx;
    int ret;

    if (gcry_cipher_open(&ctx, GCRY_CIPHER_DES, GCRY_CIPHER_MODE_ECB, 0) != 0) {
        return -1;
    }

    ret = gcry_cipher_setkey(ctx, key, DES_KEY_SZ) == 0
          && gcry_cipher_encrypt(ctx, out, PASSWDLEN, password, PASSWDLEN) == 0
          ? 0 : -1;
    gcry_cipher_close(ctx);
    return ret;
}

/*!
 * @brief Send Randnum a change, with OLDPW in its password file
 *
 * @returns the UAM's answer, or 1 when the file does not have the new password
 *          after AFP_OK, and OLDPW after the others
 */
static int change(const struct change_case *c)
{
    struct passwd pwd = { .pw_name = username };
    const int len = snprintf(pwfile, sizeof(pwfile), "changepw_randnum.%ld",
                             (long)getpid());
    char keyfile[sizeof(pwfile) + 4];
    unsigned char stored[PASSWDLEN + 1] = OLDPW;
    /* with a byte for the NUL that the UAM sets */
    char block[2 * PASSWDLEN + 1];
    int result = 1;
    snprintf(keyfile, sizeof(keyfile), "%s.key", pwfile);

    if (put_file(pwfile, "u:0000000000000000\n") == 0
            && put_file(keyfile, "133457799BBCDFF1") == 0
            && des(c->newpw, c->oldpw, block) == 0
            && des(c->oldpw, c->newpw, block + PASSWDLEN) == 0
            && afppasswd(&pwd, pwfile, len, stored, PASSWDLEN, 1) == 0) {
        result = randnum_changepw(NULL, username, &pwd, block,
                                  2 * PASSWDLEN - c->cut, NULL, NULL);

        if (afppasswd(&pwd, pwfile, len, stored, PASSWDLEN, 0) != 0
                || memcmp(stored, result == AFP_OK ? c->newpw : OLDPW,
                          PASSWDLEN) != 0) {
            result = 1;
        }
    }

    unlink(pwfile);
    unlink(keyfile);
    return result;
}
#endif

#if defined(TEST_CHANGEPW_DHX) || defined(TEST_CHANGEPW_DHX2)
/*!
 * @brief Encrypt or decrypt a buffer in place with CAST5-CBC
 *
 * @returns 0, or -1 when libgcrypt fails
 */
static int cast5(bool encrypt, const void *key, const void *iv, void *buf,
                 size_t len)
{
    gcry_cipher_hd_t ctx;
    int ret;

    if (gcry_cipher_open(&ctx, GCRY_CIPHER_CAST5, GCRY_CIPHER_MODE_CBC, 0)
            != 0) {
        return -1;
    }

    ret = gcry_cipher_setkey(ctx, key, 16) == 0
          && gcry_cipher_setiv(ctx, iv, 8) == 0
          && (encrypt ? gcry_cipher_encrypt(ctx, buf, len, NULL, 0)
              : gcry_cipher_decrypt(ctx, buf, len, NULL, 0)) == 0 ? 0 : -1;
    gcry_cipher_close(ctx);
    return ret;
}

/*! @brief Add 1 to a 16-byte number, the highest byte first */
static void add_one(unsigned char number[16])
{
    for (int i = 15; i >= 0 && ++number[i] == 0; i--) {
        /* the carry goes on to the next byte */
    }
}
#endif

#ifdef TEST_CHANGEPW_DHX
/*!
 * @brief Take DHX through a password change
 *
 * With 1 as the client's private number, its public one is the generator 7 and
 * the session key the server's public number.
 *
 * @returns the UAM's last answer, or 1 when the exchange went wrong
 */
static int change(const struct change_case *c)
{
    /* its hash is the session ID, where 0 starts an exchange */
    void *const obj = (void *)1;
    unsigned char ibuf[sizeof(uint16_t) + CHANGEPWBUFLEN] = { 0 };
    unsigned char rbuf[sizeof(uint16_t) + KEYSIZE + CRYPTBUFLEN];
    unsigned char *const part = ibuf + sizeof(uint16_t);
    unsigned char *const challenge = rbuf + sizeof(uint16_t) + KEYSIZE;
    unsigned char key[KEYSIZE];
    size_t rbuflen = 0;
    part[KEYSIZE - 1] = 7;

    if (pam_changepw(obj, (unsigned char *)username, NULL, ibuf,
                     sizeof(uint16_t) + KEYSIZE, rbuf, &rbuflen)
            != AFPERR_AUTHCONT || rbuflen != sizeof(rbuf)) {
        return 1;
    }

    memcpy(key, rbuf + sizeof(uint16_t), KEYSIZE);

    if (cast5(false, key, "CJalbert", challenge, CRYPTBUFLEN) != 0) {
        return 1;
    }

    add_one(challenge);
    memset(ibuf, 0, sizeof(ibuf));
    memcpy(ibuf, rbuf, sizeof(uint16_t));
    memcpy(part, challenge, KEYSIZE);
    memcpy(part + KEYSIZE, c->newpw, strlen(c->newpw));
    memcpy(part + KEYSIZE + PASSWDLEN, c->oldpw, strlen(c->oldpw));

    if (cast5(true, key, "LWallace", part, CHANGEPWBUFLEN) != 0) {
        return 1;
    }

    return pam_changepw(obj, (unsigned char *)username, NULL, ibuf,
                        sizeof(ibuf) - c->cut, rbuf, &rbuflen);
}
#endif

#ifdef TEST_CHANGEPW_DHX2
/*!
 * @brief Send DHX2 the next request of a change or a login, and log out once a
 *        login has its user
 *
 * @returns the UAM's answer
 */
static int ask_dhx2(const struct change_case *c, char *ibuf, size_t ibuflen,
                    char *rbuf, size_t *rbuflen)
{
    static AFPObj obj;
    struct passwd *pwd = NULL;
    int result;
    obj.options.passwdbits = c->unchangeable ? PASSWD_NOSAVE : PASSWD_SET;

    if (!c->login) {
        result = dhx2_changepw(&obj, username, NULL, ibuf, ibuflen, rbuf,
                               rbuflen);
    } else if (dhx2_state == DHX2_STATE_IDLE) {
        result = pam_login(&obj, &pwd, ibuf, ibuflen, rbuf, rbuflen);
    } else {
        result = pam_logincont(&obj, &pwd, ibuf, ibuflen, rbuf, rbuflen);
    }

    if (pwd != NULL) {
        pam_logout();
    }

    return result;
}

/*!
 * @brief Take DHX2 through a password change or a login
 *
 * With 1 as the client's private number, its public one is the generator 5 and
 * the session key the MD5 hash of the server's public number.
 *
 * @returns the UAM's last answer, or 1 when the exchange went wrong
 */
static int change(const struct change_case *c)
{
    /* a login starts with the name */
    char ibuf[2 + 16 + 2 * PASSWDBUFLEN] = "\001u";
    char rbuf[2 + 4 + 2 + 2 * (PRIMEBITS / 8)];
    const char *const first = c->login ? c->oldpw : c->newpw;
    const size_t len = 2 + 16 + (c->login ? 1 : 2) * PASSWDBUFLEN - c->cut;
    unsigned char key[16];
    size_t rbuflen = 0;

    if (ask_dhx2(c, ibuf, 2, rbuf, &rbuflen) != AFPERR_AUTHCONT
            || rbuflen != sizeof(rbuf)) {
        return 1;
    }

    gcry_md_hash_buffer(GCRY_MD_MD5, key, rbuf + 8 + PRIMEBITS / 8,
                        PRIMEBITS / 8);
    /* the client's nonce is 0 */
    memcpy(ibuf, rbuf, 2);
    ibuf[2 + PRIMEBITS / 8 - 1] = 5;

    if (cast5(true, key, "LWallace", ibuf + 2 + PRIMEBITS / 8, 16) != 0
            || ask_dhx2(c, ibuf, 2 + PRIMEBITS / 8 + 16, rbuf, &rbuflen)
            != AFPERR_AUTHCONT || rbuflen != 2 + 32
            || cast5(false, key, "CJalbert", rbuf + 2, 32) != 0) {
        return 1;
    }

    memset(ibuf, 0, sizeof(ibuf));
    memcpy(ibuf, rbuf, 2);
    memcpy(ibuf + 2, rbuf + 2 + 16, 16);
    add_one((unsigned char *)ibuf + 2);
    memcpy(ibuf + 2 + 16, first, strlen(first));
    memcpy(ibuf + 2 + 16 + PASSWDBUFLEN, c->oldpw, strlen(c->oldpw));

    if (cast5(true, key, "LWallace", ibuf + 2, sizeof(ibuf) - 2) != 0) {
        return 1;
    }

    return ask_dhx2(c, ibuf, len, rbuf, &rbuflen);
}
#endif

/*!
 * @brief Ask the build's UAM for each change
 *
 * @returns EXIT_SUCCESS when every check passes, else EXIT_FAILURE
 */
int main(void)
{
    int failures = 0;

    /* musl takes any name, and glibc has the second */
    if (setlocale(LC_MESSAGES, "de_DE.UTF-8") == NULL) {
        (void)setlocale(LC_MESSAGES, "C.UTF-8");
    }

#ifndef TEST_CHANGEPW_PAM

    /* valgrind reports the default generator's use of struct rusage */
    if (gcry_control(GCRYCTL_SET_PREFERRED_RNG_TYPE, GCRY_RNG_TYPE_SYSTEM) != 0
            || !gcry_check_version(UAM_NEED_LIBGCRYPT_VERSION)) {
        fprintf(stderr, "libgcrypt does not start\n");
        return EXIT_FAILURE;
    }

#endif
#ifdef TEST_CHANGEPW_DHX2
    p = gcry_mpi_set_ui(NULL, 23);
    g = gcry_mpi_set_ui(NULL, 5);
    set_charset_name(CH_UNIX, "UTF8");
    set_charset_name(CH_MAC, "MAC_GREEK");
#endif
    char *const language = strdup(setlocale(LC_MESSAGES, NULL));

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct change_case c = cases[i];
        c.oldpw = c.oldpw != NULL ? c.oldpw : OLDPW;
        c.newpw = c.newpw != NULL ? c.newpw : NEWPW;
        c.pam[0] = c.pam[0] != NULL ? c.pam[0] : OLDPW;
        c.pam[1] = c.pam[1] != NULL ? c.pam[1] : c.newpw;
        now = &c;
        starts = 0;
        steps[0] = '\0';
        const int result = change(&c);

        if (result != c.want || strcmp(steps, c.steps) != 0) {
            fprintf(stderr, "%s: answered %d, not %d, after \"%s\", not "
                            "\"%s\"\n", c.what, result, c.want, steps, c.steps);
            failures++;
        }
    }

    if (strcmp(setlocale(LC_MESSAGES, NULL), language) != 0) {
        fprintf(stderr, "a change leaves another language\n");
        failures++;
    }

    free(language);
#ifdef TEST_CHANGEPW_DHX2
    gcry_mpi_release(p);
    gcry_mpi_release(g);
#endif
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
