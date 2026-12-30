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
 * @brief Tests of the UAMs' password changes, the test playing the client
 *
 * The PAM UAMs hand the passwords they decrypt to uam_change_password();
 * Randnum changes its password file itself.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(TEST_CHANGEPW_RANDNUM) && defined(USE_CRACKLIB)
#include <crack.h>
static const char *changepw_FascistCheck(const char *password,
                                         const char *dictionary);
#define FascistCheck changepw_FascistCheck
#endif

#define append changepw_append
#define uam_afpserver_option changepw_uam_afpserver_option
#define uam_change_password changepw_uam_change_password
#define uam_checkuser changepw_uam_checkuser
#define uam_getname changepw_uam_getname
#define uam_register changepw_uam_register
#define uam_unregister changepw_uam_unregister
#if defined(TEST_CHANGEPW_PAM)
#include "../../etc/uams/uams_pam.c"
#elif defined(TEST_CHANGEPW_DHX)
#include "../../etc/uams/uams_dhx_pam.c"
#elif defined(TEST_CHANGEPW_DHX2)
#include "../../etc/uams/uams_dhx2_pam.c"
#elif defined(TEST_CHANGEPW_RANDNUM)
#include "../../etc/uams/uams_randnum.c"
#else
#error "define one TEST_CHANGEPW_ variant"
#endif
#undef append
#undef uam_afpserver_option
#undef uam_change_password
#undef uam_checkuser
#undef uam_getname
#undef uam_register
#undef uam_unregister

/* what the UAM asked the password service for */
static int asked;
static char asked_user[64];
static char asked_oldpw[256];
static char asked_newpw[256];

/* Stand-ins for the helpers the server gives a UAM */
int changepw_uam_register(const int type, const char *path, const char *name,
                          ...)
{
    (void)type;
    (void)path;
    (void)name;
    return 0;
}

void changepw_uam_unregister(const int type, const char *name)
{
    (void)type;
    (void)name;
}

struct passwd *changepw_uam_getname(void *private, char *name, const int len)
{
    (void)private;
    (void)name;
    (void)len;
    return NULL;
}

int changepw_uam_checkuser(void *private, const struct passwd *pwd)
{
    (void)private;
    (void)pwd;
    return 0;
}

/*!
 * @brief The password service, refusing equal passwords and recording any
 *        other request
 */
int changepw_uam_change_password(void *obj, const char *user,
                                 const char *oldpw, const char *newpw)
{
    (void)obj;

    if (strcmp(oldpw, newpw) == 0) {
        return AFPERR_PWDSAME;
    }

    asked++;
    snprintf(asked_user, sizeof(asked_user), "%s", user);
    snprintf(asked_oldpw, sizeof(asked_oldpw), "%s", oldpw);
    snprintf(asked_newpw, sizeof(asked_newpw), "%s", newpw);
    return AFP_OK;
}

#ifdef TEST_CHANGEPW_PAM
void changepw_append(struct papfile *pf, const char *data, int len)
{
    (void)pf;
    (void)data;
    (void)len;
}
#endif

#ifdef TEST_CHANGEPW_RANDNUM
/* the password file and its key file, in the working directory */
static char pwfile[] = "changepw_XXXXXX";
static char keyfile[sizeof(pwfile) + 4];
static unsigned char file_key[DES_KEY_SZ] = {
    0x13, 0x34, 0x57, 0x79, 0x9b, 0xbc, 0xdf, 0xf1
};
#endif

/*!
 * @brief uam_afpserver_option(), giving DHX a fixed challenge and Randnum the
 *        test's password file
 */
int changepw_uam_afpserver_option(void *private, const int what, void *option,
                                  size_t *len)
{
    (void)private;
#if defined(TEST_CHANGEPW_DHX)

    if (what == UAM_OPTION_RANDNUM) {
        memset(option, 0x21, *len);
        return 0;
    }

#elif defined(TEST_CHANGEPW_RANDNUM)

    if (what == UAM_OPTION_PASSWDOPT && *len == UAM_PASSWD_FILENAME) {
        *(char **)option = pwfile;
        *len = sizeof(pwfile) - 1;
        return 0;
    }

#endif
    (void)what;
    (void)option;
    (void)len;
    return -1;
}

#ifdef TEST_CHANGEPW_RANDNUM
#ifdef USE_CRACKLIB
/*! @brief FascistCheck(), refusing the password "tooweak" alone */
static const char *changepw_FascistCheck(const char *password,
                                         const char *dictionary)
{
    (void)dictionary;
    return strcmp(password, "tooweak") == 0 ? "it is too weak" : NULL;
}
#endif

/*! A change to ask for, its length, and the answer it needs; only AFP_OK
 * changes the file */
struct change_case {
    const char *what;
    const char *user;
    const char *oldpw;
    const char *newpw;
    size_t len;
    int want;
};

/* the file gives the user "u" the password "oldpass1" */
static const struct change_case cases[] = {
    { "a wrong old password", "u", "oldpass2", "newpass1", 16, AFPERR_NOTAUTH },
    { "equal passwords", "u", "oldpass1", "oldpass1", 16, AFPERR_PWDSAME },
    { "a request of 15 bytes", "u", "oldpass1", "newpass1", 15, AFPERR_PARAM },
    { "a user without a line", "x", "oldpass1", "newpass1", 16, AFPERR_PARAM },
#ifdef USE_CRACKLIB
    { "a weak password", "u", "oldpass1", "tooweak", 16, AFPERR_PWDPOLCY },
#endif
    { "a change", "u", "oldpass1", "newpass1", 16, AFP_OK },
};

/*!
 * @brief Encrypt a password of up to 8 bytes with DES under another
 *
 * @returns 0, or -1 when libgcrypt fails
 */
static int des_encrypt(const void *key, const char *password,
                       unsigned char out[DES_KEY_SZ])
{
    gcry_cipher_hd_t ctx;
    char in[DES_KEY_SZ] = { 0 };
    int ret = -1;
    memcpy(in, password, strnlen(password, sizeof(in)));

    if (gcry_cipher_open(&ctx, GCRY_CIPHER_DES, GCRY_CIPHER_MODE_ECB, 0) != 0) {
        return -1;
    }

    if (gcry_cipher_setkey(ctx, key, DES_KEY_SZ) == 0
            && gcry_cipher_encrypt(ctx, out, DES_KEY_SZ, in, sizeof(in)) == 0) {
        ret = 0;
    }

    gcry_cipher_close(ctx);
    return ret;
}

/*!
 * @brief The password file's content with password as the user's
 *
 * @returns 0, or -1 when libgcrypt fails
 */
static int file_text(const char *password, char *text, size_t size)
{
    unsigned char out[DES_KEY_SZ];
    char hex[HEXPASSWDLEN + 1];

    if (des_encrypt(file_key, password, out) != 0) {
        return -1;
    }

    for (int i = 0; i < DES_KEY_SZ; i++) {
        snprintf(hex + 2 * i, 3, "%02X", out[i]);
    }

    snprintf(text, size, "a:0123456789ABCDEF:****************:********\n"
                         "u:%s:****************:********\n"
                         "z:FEDCBA9876543210:****************:********\n", hex);
    return 0;
}

/*!
 * @brief Write text to a new file or over an old one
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
 * @brief Ask for a change of the password file, and compare the file with
 *        what it has to hold after it
 *
 * @returns the number of checks that failed
 */
static int check_change(const struct change_case *c)
{
    char name[] = "?";
    struct passwd pwd = { .pw_name = name };
    char block[2 * PASSWDLEN + 1] = { 0 };
    char oldkey[DES_KEY_SZ] = { 0 };
    char newkey[DES_KEY_SZ] = { 0 };
    char text[256];
    char got[256];
    size_t n;
    FILE *fp;
    int failures = 0;
    name[0] = c->user[0];
    memcpy(oldkey, c->oldpw, strnlen(c->oldpw, sizeof(oldkey)));
    memcpy(newkey, c->newpw, strnlen(c->newpw, sizeof(newkey)));

    /* the old password under the new one, then the new under the old */
    if (file_text("oldpass1", text, sizeof(text)) != 0
            || put_file(pwfile, text) != 0
            || des_encrypt(newkey, c->oldpw, (unsigned char *)block) != 0
            || des_encrypt(oldkey, c->newpw,
                           (unsigned char *)block + PASSWDLEN) != 0) {
        fprintf(stderr, "%s: setup failed\n", c->what);
        return 1;
    }

    const int result = randnum_changepw(NULL, name, &pwd, block, c->len, NULL,
                                        NULL);

    if (result != c->want || asked != 0) {
        fprintf(stderr, "%s: answered %d, not %d, and asked %d times\n",
                c->what, result, c->want, asked);
        failures++;
    }

    if (c->want == AFP_OK && file_text(c->newpw, text, sizeof(text)) != 0) {
        return failures + 1;
    }

    if ((fp = fopen(pwfile, "r")) == NULL) {
        return failures + 1;
    }

    n = fread(got, 1, sizeof(got) - 1, fp);
    fclose(fp);
    got[n] = '\0';

    if (strcmp(got, text) != 0) {
        fprintf(stderr, "%s: the file holds\n%snot\n%s", c->what, got, text);
        failures++;
    }

    return failures;
}

/*!
 * @brief Make each change of a password file of the test's own
 *
 * @returns the number of checks that failed
 */
static int check_changes(void)
{
    int failures = 0;
    const int fd = mkstemp(pwfile);
    char hex[HEXPASSWDLEN + 1];

    if (fd == -1) {
        perror("mkstemp");
        return 1;
    }

    close(fd);
    snprintf(keyfile, sizeof(keyfile), "%s.key", pwfile);

    for (int i = 0; i < DES_KEY_SZ; i++) {
        snprintf(hex + 2 * i, 3, "%02X", file_key[i]);
    }

    if (put_file(keyfile, hex) != 0) {
        perror(keyfile);
        failures++;
    } else {
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            failures += check_change(&cases[i]);
        }
    }

    unlink(pwfile);
    unlink(keyfile);
    return failures;
}
#else
static char username[] = "u";

/*!
 * @brief Check what a change handed the password service
 *
 * @param[in] what    the change, for the messages
 * @param[in] result  the UAM's answer
 * @param[in] want    the answer it needs, AFP_OK for a change passed on
 * @param[in] oldpw   the old password that a change passed on needs
 * @param[in] newpw   the new one
 * @returns the number of checks that failed
 */
static int check_asked(const char *what, int result, int want,
                       const char *oldpw, const char *newpw)
{
    const int calls = want == AFP_OK ? 1 : 0;
    int failures = 0;

    if (result != want || asked != calls) {
        fprintf(stderr, "%s: answered %d, not %d, and asked %d times\n", what,
                result, want, asked);
        failures++;
    }

    if (asked == 1 && (strcmp(asked_user, username) != 0
                       || strcmp(asked_oldpw, oldpw) != 0
                       || strcmp(asked_newpw, newpw) != 0)) {
        fprintf(stderr, "%s: asked for %s, \"%s\" to \"%s\"\n", what,
                asked_user, asked_oldpw, asked_newpw);
        failures++;
    }

    asked = 0;
    return failures;
}
#endif

#ifdef TEST_CHANGEPW_PAM
/*!
 * @brief Send ClearTxt a change between two passwords of 8 bytes
 *
 * @returns the UAM's answer
 */
static int change(const char *oldpw, const char *newpw)
{
    char ibuf[2 * PASSWDLEN];
    memcpy(ibuf, oldpw, PASSWDLEN);
    memcpy(ibuf + PASSWDLEN, newpw, PASSWDLEN);
    return pam_changepw(NULL, username, NULL, ibuf, sizeof(ibuf), NULL, NULL);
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
    int ret = -1;

    if (gcry_cipher_open(&ctx, GCRY_CIPHER_CAST5, GCRY_CIPHER_MODE_CBC, 0)
            != 0) {
        return -1;
    }

    if (gcry_cipher_setkey(ctx, key, 16) == 0
            && gcry_cipher_setiv(ctx, iv, 8) == 0
            && (encrypt ? gcry_cipher_encrypt(ctx, buf, len, NULL, 0)
                : gcry_cipher_decrypt(ctx, buf, len, NULL, 0)) == 0) {
        ret = 0;
    }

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
 * The client's private number is 1, so its public one is the generator 7 and
 * the session key the server's public number.
 *
 * @returns the UAM's last answer, or 1 when the exchange went wrong
 */
static int change(const char *oldpw, const char *newpw)
{
    /* the session ID is the pointer's hash, and 0 would start an exchange */
    void *const obj = (void *)1;
    unsigned char ibuf[sizeof(uint16_t) + CHANGEPWBUFLEN] = { 0 };
    unsigned char rbuf[sizeof(uint16_t) + KEYSIZE + CRYPTBUFLEN];
    unsigned char *const part = ibuf + sizeof(uint16_t);
    unsigned char key[KEYSIZE];
    size_t rbuflen = 0;
    part[KEYSIZE - 1] = 7;

    if (pam_changepw(obj, (unsigned char *)username, NULL, ibuf,
                     sizeof(uint16_t) + KEYSIZE, rbuf, &rbuflen)
            != AFPERR_AUTHCONT || rbuflen != sizeof(rbuf)) {
        return 1;
    }

    memcpy(key, rbuf + sizeof(uint16_t), KEYSIZE);
    unsigned char *const challenge = rbuf + sizeof(uint16_t) + KEYSIZE;

    if (cast5(false, key, "CJalbert", challenge, CRYPTBUFLEN) != 0) {
        return 1;
    }

    /* the challenge plus 1, the new password and the old one */
    add_one(challenge);
    memset(ibuf, 0, sizeof(ibuf));
    memcpy(ibuf, rbuf, sizeof(uint16_t));
    memcpy(part, challenge, KEYSIZE);
    memcpy(part + KEYSIZE, newpw, strlen(newpw));
    memcpy(part + KEYSIZE + PASSWDLEN, oldpw, strlen(oldpw));

    if (cast5(true, key, "LWallace", part, CHANGEPWBUFLEN) != 0) {
        return 1;
    }

    rbuflen = 0;
    return pam_changepw(obj, (unsigned char *)username, NULL, ibuf,
                        sizeof(ibuf), rbuf, &rbuflen);
}
#endif

#ifdef TEST_CHANGEPW_DHX2
/* the second group of RFC 2409, a prime of 1024 bits with the generator 2 */
static const char group_prime[] =
    "FFFFFFFFFFFFFFFFC90FDAA22168C234C4C6628B80DC1CD1"
    "29024E088A67CC74020BBEA63B139B22514A08798E3404DD"
    "EF9519B3CD3A431B302B0A6DF25F14374FE1356D6D51C245"
    "E485B576625E7EC6F44C42E9A637ED6B0BFF5CB6F406B7ED"
    "EE386BFB5A899FA5AE9F24117C4B1FE649286651ECE65381"
    "FFFFFFFFFFFFFFFF";

/*!
 * @brief Take DHX2 through a password change
 *
 * The client's private number is 1, so its public one is the generator 2 and
 * the session key the MD5 hash of the server's public number.
 *
 * @returns the UAM's last answer, or 1 when the exchange went wrong
 */
static int change(const char *oldpw, const char *newpw)
{
    static char obj;
    char ibuf[2 + 16 + 2 * PASSWDBUFLEN] = { 0 };
    char rbuf[2 + 4 + 2 + 2 * (PRIMEBITS / 8)];
    unsigned char key[16];
    size_t rbuflen = 0;

    if (dhx2_changepw(&obj, username, NULL, ibuf, 0, rbuf, &rbuflen)
            != AFPERR_AUTHCONT || rbuflen != sizeof(rbuf)) {
        return 1;
    }

    gcry_md_hash_buffer(GCRY_MD_MD5, key, rbuf + 8 + PRIMEBITS / 8,
                        PRIMEBITS / 8);
    /* the client's public number and its nonce, 0 */
    memcpy(ibuf, rbuf, 2);
    ibuf[2 + PRIMEBITS / 8 - 1] = 2;

    if (cast5(true, key, "LWallace", ibuf + 2 + PRIMEBITS / 8, 16) != 0
            || dhx2_changepw(&obj, username, NULL, ibuf,
                             2 + PRIMEBITS / 8 + 16, rbuf, &rbuflen)
            != AFPERR_AUTHCONT || rbuflen != 2 + 32
            || cast5(false, key, "CJalbert", rbuf + 2, 32) != 0) {
        return 1;
    }

    /* the server's nonce plus 1, the new password and the old one */
    memset(ibuf, 0, sizeof(ibuf));
    memcpy(ibuf, rbuf, 2);
    memcpy(ibuf + 2, rbuf + 2 + 16, 16);
    add_one((unsigned char *)ibuf + 2);
    memcpy(ibuf + 2 + 16, newpw, strlen(newpw));
    memcpy(ibuf + 2 + 16 + PASSWDBUFLEN, oldpw, strlen(oldpw));

    if (cast5(true, key, "LWallace", ibuf + 2, sizeof(ibuf) - 2) != 0) {
        return 1;
    }

    return dhx2_changepw(&obj, username, NULL, ibuf, sizeof(ibuf), rbuf,
                         &rbuflen);
}
#endif

/*!
 * @brief Make the build's password changes
 *
 * @returns EXIT_SUCCESS when every check passes, else EXIT_FAILURE
 */
int main(void)
{
    int failures = 0;
#ifdef TEST_CHANGEPW_DHX2
    char toolong[128 + 1] = { 0 };
#endif
#ifndef TEST_CHANGEPW_PAM
#if GCRYPT_VERSION_NUMBER >= 0x010600

    /* valgrind reports the default generator's use of struct rusage */
    if (gcry_control(GCRYCTL_SET_PREFERRED_RNG_TYPE, GCRY_RNG_TYPE_SYSTEM)
            != 0) {
        fprintf(stderr, "no system random generator\n");
        return EXIT_FAILURE;
    }

#endif

    if (!gcry_check_version(UAM_NEED_LIBGCRYPT_VERSION)) {
        fprintf(stderr, "libgcrypt is too old\n");
        return EXIT_FAILURE;
    }

#endif
#ifdef TEST_CHANGEPW_DHX2

    if (gcry_mpi_scan(&p, GCRYMPI_FMT_HEX, group_prime, 0, NULL) != 0) {
        fprintf(stderr, "no group\n");
        return EXIT_FAILURE;
    }

    g = gcry_mpi_set_ui(NULL, 2);
    set_charset_name(CH_UNIX, "UTF8");
    set_charset_name(CH_MAC, "MAC_GREEK");
#endif
#ifdef TEST_CHANGEPW_RANDNUM
    failures = check_changes();
#else
    failures += check_asked("a change", change("oldpass1", "newpass1"), AFP_OK,
                            "oldpass1", "newpass1");
    /* the UAM passes the service's refusal on */
    failures += check_asked("equal passwords", change("oldpass1", "oldpass1"),
                            AFPERR_PWDSAME, "", "");
#endif
#ifdef TEST_CHANGEPW_DHX2
    /* Mac Greek has a and e with an accent, and no character for 0xff */
    failures += check_asked("characters outside ASCII",
                            change("p\212ss", "n\216w"), AFP_OK,
                            "p\303\244ss", "n\303\251w");
    failures += check_asked("an old password that does not convert",
                            change("old\377", "newpass1"), AFPERR_NOTAUTH,
                            "", "");
    failures += check_asked("a new password that does not convert",
                            change("oldpass1", "new\377"), AFPERR_PWDPOLCY,
                            "", "");
    /* 128 characters of 2 bytes, one byte more than the field takes */
    memset(toolong, '\216', sizeof(toolong) - 1);
    failures += check_asked("a new password too long in UTF-8",
                            change("oldpass1", toolong), AFPERR_PWDPOLCY,
                            "", "");
    gcry_mpi_release(p);
    gcry_mpi_release(g);
#endif
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
