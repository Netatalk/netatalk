/*
 * Copyright (C) 2026 Daniel Markstedt <daniel@mindani.net>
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
 *
 * The permission notice below remains in effect for the material to which
 * it applies. It does not separately license the work of later contributors.
 *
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
 * @brief AFP user password utility
 *
 * Manages one SRP verifier file per numeric UID for use with the SRP UAM.
 * Format: username:hex_salt(32):hex_verifier(384)
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <gcrypt.h>

#include <atalk/compat.h>
#include <atalk/constant_time.h>
#include <atalk/srp.h>
#include <atalk/uam.h>

#include "afppasswd_migrate.h"

#ifdef USE_CRACKLIB
#include <crack.h>
#endif /* USE_CRACKLIB */

#define OPT_ISROOT  (1 << 0)
#define OPT_CREATE  (1 << 1)
#define OPT_FORCE   (1 << 2)
#define OPT_ADDUSER (1 << 3)
#define OPT_NOCRACK (1 << 4)
#define OPT_MIGRATE (1 << 6)
#define OPT_DISABLE (1 << 7)

#define SRP_PASSWDLEN     255

#define UID_START 100

#define AFPPASSWD_OPTSTRING "cd:fmna:p:u:w:"

/*!
 * @brief Return the value of a hex digit, without checking that it is one
 *
 * @param[in] x  hex digit
 * @returns 0 to 15 for a hex digit
 */
static int unhex(unsigned char x)
{
    return isdigit(x) ? x - '0' : toupper(x) + 10 - 'A';
}

static char buf[MAXPATHLEN + 1];
static const unsigned char hextable[] = "0123456789ABCDEF";

/*!
 * @brief Initialize libgcrypt with the system random number generator and check
 * its version
 *
 * Libgcrypt needs gcry_check_version() before any other call. The unit test
 * of the SRP helpers calls this as well, since it does not run main.
 *
 * @returns 0, or -1 after a message for a libgcrypt older than
 *          UAM_NEED_LIBGCRYPT_VERSION
 */
static int initialize_libgcrypt(void)
{
    gcry_control(GCRYCTL_SET_PREFERRED_RNG_TYPE, GCRY_RNG_TYPE_SYSTEM);

    if (!gcry_check_version(UAM_NEED_LIBGCRYPT_VERSION)) {
        fprintf(stderr, "afppasswd: libgcrypt %s or later is required.\n",
                UAM_NEED_LIBGCRYPT_VERSION);
        return -1;
    }

    return 0;
}

/*!
 * @brief Parse the decimal minimum UID of the -u option
 *
 * The value has to be a plain decimal number that fits uid_t, without a sign,
 * leading space, or trailing characters.
 *
 * @param[in]  value  option value
 * @param[out] uid    receives the UID
 * @returns 0, or -1 for a value that does not parse
 */
static int parse_minimum_uid(const char *value, uid_t *uid)
{
    char *end;
    uintmax_t parsed;

    if (*value == '\0' || *value == '-' ||
            isspace((unsigned char) * value)) {
        return -1;
    }

    errno = 0;
    parsed = strtoumax(value, &end, 10);

    if (errno == ERANGE || end == value || *end != '\0' ||
            (uintmax_t)(uid_t)parsed != parsed) {
        return -1;
    }

    *uid = (uid_t)parsed;
    return 0;
}

/* -------------------- SRP verifier functions -------------------- */

/*!
 * @brief Compute the SRP verifier of a user name and password with a salt
 *
 * The call computes `x = SHA1(salt | SHA1(username | ":" | password))` and
 * `v = g^x mod N`, with the group of srp.h. The verifier goes out as
 * SRP_NBYTES big-endian bytes with leading zeros.
 *
 * @param[in]  username  user name of up to SRP_USERNAME_MAX_LEN bytes
 * @param[in]  password  password of up to 255 bytes
 * @param[in]  salt      SRP_SALT_LEN bytes of salt
 * @param[out] v_out     receives the SRP_NBYTES verifier
 * @returns 0, or -1 for a name or password that is too long, or a failed hash
 */
static int srp_compute_verifier(const char *username, const char *password,
                                const unsigned char *salt,
                                unsigned char *v_out)
{
    gcry_md_hd_t hd;
    unsigned char inner_hash[SRP_SHA1_LEN];
    unsigned char x_hash[SRP_SHA1_LEN];
    gcry_mpi_t x = NULL, v = NULL, g = NULL, N = NULL;
    size_t nwritten;
    size_t username_len;
    size_t password_len;
    username_len = strnlen(username, SRP_USERNAME_MAX_LEN + 1);

    if (username_len > SRP_USERNAME_MAX_LEN) {
        return -1;
    }

    password_len = strnlen(password, SRP_PASSWDLEN + 1);

    if (password_len > SRP_PASSWDLEN) {
        return -1;
    }

    /* inner = SHA1(username | ":" | password) */
    if (gcry_md_open(&hd, GCRY_MD_SHA1, 0) != 0) {
        return -1;
    }

    gcry_md_write(hd, username, username_len);
    gcry_md_write(hd, ":", 1);
    gcry_md_write(hd, password, password_len);
    memcpy(inner_hash, gcry_md_read(hd, GCRY_MD_SHA1), SRP_SHA1_LEN);
    gcry_md_close(hd);

    /* x = SHA1(salt | inner) */
    if (gcry_md_open(&hd, GCRY_MD_SHA1, 0) != 0) {
        return -1;
    }

    gcry_md_write(hd, salt, SRP_SALT_LEN);
    gcry_md_write(hd, inner_hash, SRP_SHA1_LEN);
    memcpy(x_hash, gcry_md_read(hd, GCRY_MD_SHA1), SRP_SHA1_LEN);
    gcry_md_close(hd);
    /* v = g^x mod N */
    gcry_mpi_scan(&x, GCRYMPI_FMT_USG, x_hash, SRP_SHA1_LEN, NULL);
    gcry_mpi_scan(&N, GCRYMPI_FMT_USG, srp_N_bytes, SRP_NBYTES, NULL);
    g = gcry_mpi_set_ui(NULL, srp_g_byte);
    v = gcry_mpi_new(0);
    gcry_mpi_powm(v, g, x, N);
    /* Write v as SRP_NBYTES big-endian, zero-padded */
    memset(v_out, 0, SRP_NBYTES);
    gcry_mpi_print(GCRYMPI_FMT_USG, v_out, SRP_NBYTES, &nwritten, v);

    if (nwritten < SRP_NBYTES) {
        memmove(v_out + SRP_NBYTES - nwritten, v_out, nwritten);
        memset(v_out, 0, SRP_NBYTES - nwritten);
    }

    explicit_bzero(inner_hash, sizeof(inner_hash));
    explicit_bzero(x_hash, sizeof(x_hash));
    gcry_mpi_release(x);
    gcry_mpi_release(v);
    gcry_mpi_release(g);
    gcry_mpi_release(N);
    return 0;
}

/*!
 * @brief Write the salt and the verifier as upper-case hex, separated by a
 * colon
 *
 * The call writes no NUL, so out_hex needs SRP_HEX_SALT_LEN + 1 +
 * SRP_HEX_V_LEN bytes.
 *
 * @param[out] out_hex   receives the text
 * @param[in]  salt      SRP_SALT_LEN bytes of salt
 * @param[in]  verifier  SRP_NBYTES verifier
 */
static void srp_encode_hex(char *out_hex, const unsigned char *salt,
                           const unsigned char *verifier)
{
    for (int i = 0; i < SRP_SALT_LEN; i++) {
        out_hex[i * 2]     = hextable[(salt[i] >> 4) & 0x0F];
        out_hex[i * 2 + 1] = hextable[salt[i] & 0x0F];
    }

    out_hex[SRP_HEX_SALT_LEN] = ':';

    for (int i = 0; i < SRP_NBYTES; i++) {
        out_hex[SRP_HEX_SALT_LEN + 1 + i * 2] =
            hextable[(verifier[i] >> 4) & 0x0F];
        out_hex[SRP_HEX_SALT_LEN + 1 + i * 2 + 1] =
            hextable[verifier[i] & 0x0F];
    }
}

/*!
 * @brief Open the SRP verifier directory and check its owner and mode
 *
 * The directory has to be owned by root, or by the calling user when that
 * user is not root and runs a private server. It must not be writable by
 * group or other. A regular file at the path is a legacy flat verifier file,
 * and the message points to afppasswd -m.
 *
 * @param[in] path  directory path
 * @returns the directory descriptor, or -1 after a message
 */
static int open_srp_verifier_directory(const char *path)
{
    struct stat st;
    uid_t uid = getuid();
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);

    if (fd < 0) {
        if (lstat(path, &st) == 0 && S_ISREG(st.st_mode)) {
            fprintf(stderr,
                    "afppasswd: %s is a legacy flat SRP verifier file; stop afpd and run 'afppasswd -m'.\n",
                    path);
        } else {
            fprintf(stderr,
                    "afppasswd: can't open SRP verifier directory %s: %s\n",
                    path, strerror(errno));
        }

        return -1;
    }

    /* A non-root caller may also use the private directory it owns for its
     * own single-user server; root still requires a root-owned store. */
    if (fstat(fd, &st) < 0 || !S_ISDIR(st.st_mode) ||
            (st.st_uid != 0 && (uid == 0 || st.st_uid != uid)) ||
            (st.st_mode & (S_IWGRP | S_IWOTH))) {
        if (uid == 0) {
            fprintf(stderr,
                    "afppasswd: SRP verifier directory %s must be root-owned and not writable by group or other.\n",
                    path);
        } else {
            fprintf(stderr,
                    "afppasswd: SRP verifier directory %s must be owned by root or by uid %ju and not writable by group or other.\n",
                    path, (uintmax_t)uid);
        }

        close(fd);
        return -1;
    }

    return fd;
}

/*!
 * @brief Write the decimal UID that names the verifier file of a user
 *
 * @param[in]  uid   user ID
 * @param[out] name  receives the file name
 * @param[in]  size  size of name
 * @returns 0, or -1 when the name does not fit
 */
static int srp_uid_filename(uid_t uid, char *name, size_t size)
{
    int len = snprintf(name, size, "%ju", (uintmax_t)uid);
    return len < 0 || (size_t)len >= size ? -1 : 0;
}

/*!
 * @brief Check the type, owner, link count, and mode of an open verifier file
 *
 * The file has to be a regular file with one link, owned by uid. An
 * administrative caller also accepts root as the owner and skips the mode
 * check, since it sets the mode afterwards. Any other caller needs a mode that
 * srp_verifier_mode_is_safe accepts.
 *
 * @param[in] fd              open verifier file
 * @param[in] uid             expected owner
 * @param[in] path            verifier directory for the message
 * @param[in] administrative  nonzero for root's add, disable, or initialization
 * @returns 0, or -1 after a message
 */
static int validate_srp_verifier_file(int fd, uid_t uid, const char *path,
                                      int administrative)
{
    struct stat st;

    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
            (st.st_uid != uid && !(administrative && st.st_uid == 0)) ||
            (!administrative && !srp_verifier_mode_is_safe(st.st_mode)) ||
            st.st_nlink != 1) {
        fprintf(stderr,
                "afppasswd: verifier in %s must be a single-link regular file owned by uid %ju%s.\n",
                path, (uintmax_t)uid,
                administrative ? " or root" : " and accessible only by its owner");
        return -1;
    }

    return 0;
}

/*!
 * @brief Open the verifier file of a user in the verifier directory, or create
 * it for an administrative caller
 *
 * The file name is the decimal UID, and the call does not follow a symbolic
 * link. With create, a new file starts root-owned, and every file gets mode
 * 0600 after the checks. Without create, a file that the user cannot open is a
 * root-owned placeholder, and the message sends the user to the administrator.
 *
 * @param[in] dirfd   open verifier directory
 * @param[in] path    verifier directory for the messages
 * @param[in] uid     user ID
 * @param[in] create  nonzero for root's add, disable, or initialization
 * @returns the descriptor, or -1 after a message
 */
static int open_srp_verifier(int dirfd, const char *path, uid_t uid,
                             int create)
{
    char uid_name[3 * sizeof(uid_t) + 1];
    int fd;
    int created = 0;

    if (srp_uid_filename(uid, uid_name, sizeof(uid_name)) < 0) {
        return -1;
    }

    fd = openat(dirfd, uid_name, O_RDWR | O_CLOEXEC | O_NOFOLLOW |
                (create ? O_CREAT | O_EXCL : 0), 0600);

    if (fd < 0 && create && errno == EEXIST) {
        fd = openat(dirfd, uid_name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    } else if (fd >= 0) {
        created = create;
    }

    if (fd < 0) {
        if (!create && errno == EACCES) {
            /* A root-owned placeholder denotes a user who is not enrolled. */
            fprintf(stderr,
                    "Your password is disabled. Please see your administrator.\n");
        } else {
            fprintf(stderr, "afppasswd: can't open verifier %s/%s: %s\n",
                    path, uid_name, strerror(errno));
        }

        return -1;
    }

    /* Administrative callers may repair permissions, but must first validate
     * the file type, ownership, and link count without changing metadata. */
    if (validate_srp_verifier_file(fd, created ? 0 : uid, path,
                                   create) < 0) {
        close(fd);
        return -1;
    }

    /* Root's -a and -d, as well as initialization, normalize permissions before
     * reading or writing credentials. New files remain root-owned until -a. */
    if (create && fchmod(fd, 0600) < 0) {
        fprintf(stderr, "afppasswd: can't prepare verifier %s/%s: %s\n",
                path, uid_name, strerror(errno));
        close(fd);
        return -1;
    }

    return fd;
}

/*!
 * @brief Read and validate a new SRP password before anything is written
 *
 * From -w when given, else prompted for and confirmed. Applies the length
 * bound and, when built with cracklib, the dictionary check.
 *
 * @param[out] password       receives the accepted password
 * @param[in]  password_size  size of that buffer, SRP_PASSWDLEN + 1
 * @param[in]  pass           -w value, "" when not given
 * @param[in]  flags          OPT_* bits, for OPT_NOCRACK
 *
 * @returns 0 on success, -1 on any rejection (message already printed)
 */
static int collect_new_password(char *password, size_t password_size,
                                const char *pass, int flags)
{
    char *passwd;
    size_t pass_len = strnlen(pass, SRP_PASSWDLEN + 1);
#ifndef USE_CRACKLIB
    (void)flags;
#endif

    if (pass_len > SRP_PASSWDLEN) {
        fprintf(stderr, "afppasswd: max SRP password length is %d.\n",
                SRP_PASSWDLEN);
        return -1;
    }

    if (pass_len < 1) {
        passwd = getpass("Enter NEW AFP password: ");

        if (passwd == NULL || passwd[0] == '\0') {
            fprintf(stderr, "afppasswd: password input canceled.\n");
            return -1;
        }

        size_t passwd_len = strnlen(passwd, SRP_PASSWDLEN + 1);

        if (passwd_len > SRP_PASSWDLEN) {
            fprintf(stderr, "afppasswd: max SRP password length is %d.\n",
                    SRP_PASSWDLEN);
            explicit_bzero(passwd, passwd_len);
            return -1;
        }

        memcpy(password, passwd, passwd_len + 1);
        explicit_bzero(passwd, passwd_len);
    } else {
        strlcpy(password, pass, password_size);
    }

#ifdef USE_CRACKLIB

    if (!(flags & OPT_NOCRACK)) {
        const char *pwcheck = FascistCheck(password, _PATH_CRACKLIB);

        if (pwcheck) {
            fprintf(stderr, "Error: %s\n", pwcheck);
            explicit_bzero(password, password_size);
            return -1;
        }
    }

#endif /* USE_CRACKLIB */

    if (pass_len < 1) {
        int mismatch;
        passwd = getpass("Enter NEW AFP password again: ");
        mismatch = passwd == NULL || passwd[0] == '\0'
                   || strcmp(passwd, password) != 0;

        if (passwd != NULL) {
            explicit_bzero(passwd, strnlen(passwd, SRP_PASSWDLEN + 1));
        }

        if (mismatch) {
            fprintf(stderr, "afppasswd: passwords don't match!\n");
            explicit_bzero(password, password_size);
            return -1;
        }
    }

    return 0;
}

/*!
 * @brief Write one verifier record as the whole content of a store file
 *
 * Under the write lock: "name:hex_salt:hex_verifier\n" from offset 0,
 * truncate to that length, fsync, and hand the file to its owner when asked.
 *
 * @param[in] fd       the uid-named verifier file, open for writing
 * @param[in] path     the verifier directory, for messages
 * @param[in] name     the record's username, already validated
 * @param[in] hex_buf  SRP_HEX_SALT_LEN + 1 + SRP_HEX_V_LEN bytes from
 *                     srp_encode_hex(), not NUL-terminated
 * @param[in] owner    uid the durable record is handed to, root's
 *                     enrollment step; (uid_t) -1 leaves ownership alone
 *
 * @returns 0 on success, -1 on failure (message already printed)
 */
static int srp_write_record(int fd, const char *path, const char *name,
                            const char *hex_buf, uid_t owner)
{
    char line[SRP_USERNAME_MAX_LEN + SRP_FORMAT_LEN + 1];
    struct flock lock = {0};
    int len;
    int err = 0;
    len = snprintf(line, sizeof(line), "%s:%.*s\n", name,
                   SRP_HEX_SALT_LEN + 1 + SRP_HEX_V_LEN, hex_buf);

    if (len < 0 || (size_t)len >= sizeof(line)) {
        fprintf(stderr, "afppasswd: verifier record for %s is too long.\n",
                name);
        return -1;
    }

    lock.l_type = F_WRLCK;
    lock.l_start = 0;
    lock.l_len = 0;
    lock.l_whence = SEEK_SET;

    if (fcntl(fd, F_SETLK, &lock) < 0) {
        fprintf(stderr, "afppasswd: can't lock %s: %s\n", path,
                strerror(errno));
        explicit_bzero(line, sizeof(line));
        return -1;
    }

    if (pwrite(fd, line, (size_t)len, 0) != (ssize_t)len ||
            ftruncate(fd, len) < 0 || fsync(fd) < 0) {
        fprintf(stderr, "afppasswd: problem writing to %s: %s\n", path,
                strerror(errno));
        err = -1;
    }

    /* Ownership grants SRP enrollment, only after the verifier is durable. */
    if (err == 0 && owner != (uid_t) -1 &&
            (fchown(fd, owner, (gid_t) -1) < 0 || fsync(fd) < 0)) {
        fprintf(stderr, "afppasswd: can't enable verifier in %s: %s\n",
                path, strerror(errno));
        err = -1;
    }

    lock.l_type = F_UNLCK;

    if (fcntl(fd, F_SETLK, &lock) < 0) {
        fprintf(stderr, "afppasswd: can't unlock %s: %s\n", path,
                strerror(errno));
        err = -1;
    }

    explicit_bzero(line, sizeof(line));
    return err;
}

/*!
 * @brief Set the SRP password of a user, through root's -a or through the user
 *
 * The verifier file holds one record for the user. Root's -a also accepts an
 * empty file, or the record of an earlier user of the UID. A user has to give
 * the old password, which the call checks against the stored verifier in
 * constant time. A disabled record stops a user.
 *
 * The new password goes through collect_new_password and gets a fresh random
 * salt. Then srp_write_record replaces the record, and root's write hands the
 * file to the user, which enrolls the account.
 *
 * @param[in] path   verifier directory
 * @param[in] name   user name
 * @param[in] uid    UID of the user
 * @param[in] flags  option flags: OPT_ISROOT, OPT_ADDUSER, OPT_NOCRACK
 * @param[in] pass   -w value, or "" to prompt
 * @returns 0, or -1 after a message
 */
static int update_srp_passwd(const char *path, const char *name, uid_t uid,
                             int flags, const char *pass)
{
    char *passwd = NULL;
    char password[SRP_PASSWDLEN + 1] = {0};
    FILE *fp = NULL;
    int err = 0;
    int dirfd = -1, fd;
    const char *p = NULL;
    size_t name_len;
    unsigned char old_salt[SRP_SALT_LEN] = {0};
    unsigned char old_v[SRP_NBYTES] = {0};
    unsigned char check_v[SRP_NBYTES] = {0};
    unsigned char new_salt[SRP_SALT_LEN] = {0};
    unsigned char new_v[SRP_NBYTES] = {0};
    char hex_buf[SRP_HEX_SALT_LEN + 1 + SRP_HEX_V_LEN] = {0};
    /* line buffer: username + ":" + hex_salt + ":" + hex_verifier + "\n" + NUL */
    char line[SRP_USERNAME_MAX_LEN + SRP_FORMAT_LEN + 1] = {0};

    if ((flags & OPT_ADDUSER) && !(flags & OPT_ISROOT)) {
        fprintf(stderr, "afppasswd: only root can add a user.\n");
        return -1;
    }

    if (!srp_valid_username(name)) {
        fprintf(stderr, "afppasswd: invalid username.\n");
        return -1;
    }

    /* Checked again in collect_new_password(), but by then the store is open
     * and a missing verifier has been created. */
    if (strnlen(pass, SRP_PASSWDLEN + 1) > SRP_PASSWDLEN) {
        fprintf(stderr, "afppasswd: max SRP password length is %d.\n",
                SRP_PASSWDLEN);
        return -1;
    }

    name_len = strnlen(name, sizeof(line));
    dirfd = open_srp_verifier_directory(path);

    if (dirfd < 0) {
        return -1;
    }

    fd = open_srp_verifier(dirfd, path, uid,
                           (flags & OPT_ISROOT) && (flags & OPT_ADDUSER));

    if (fd < 0) {
        close(dirfd);
        return -1;
    }

    if ((fp = fdopen(fd, "r+")) == NULL) {
        fprintf(stderr, "afppasswd: can't open stream for %s: %s\n", path,
                strerror(errno));
        close(fd);
        close(dirfd);
        return -1;
    }

    /* A per-user verifier file contains at most one existing record. */
    if (fgets(line, sizeof(line), fp) != NULL && fgetc(fp) != EOF) {
        fprintf(stderr,
                "afppasswd: verifier file must contain exactly one record.\n");
        err = -1;
        goto done;
    }

    if (ferror(fp)) {
        fprintf(stderr, "afppasswd: can't read verifier in %s: %s\n", path,
                strerror(errno));
        err = -1;
        goto done;
    }

    p = strchr(line, ':');

    /* Root's add mode also permits empty files and stale usernames after uid
     * reuse. */
    if (p && name_len == (size_t)(p - line) && strncmp(line, name, name_len) == 0) {
        p++;

        if (!srp_valid_fields(p)) {
            fprintf(stderr, "afppasswd: corrupt verifier file.\n");
            err = -1;
            goto done;
        }

        if (!(flags & OPT_ISROOT) && (*p == SRP_DISABLED_CHAR)) {
            fprintf(stderr, "Your password is disabled. Please see your administrator.\n");
            err = -1;
            goto done;
        }
    } else if (!(flags & OPT_ADDUSER)) {
        fprintf(stderr, "afppasswd: can't find verifier for %s in %s\n", name,
                path);
        err = -1;
        goto done;
    }

    /* Verify old password for non-root users */
    if ((flags & OPT_ISROOT) == 0) {
        /* Recompute the verifier from the supplied old password. */
        passwd = getpass("Enter OLD AFP password: ");

        if (passwd == NULL || passwd[0] == '\0') {
            fprintf(stderr, "afppasswd: password input canceled.\n");
            err = -1;
            goto done;
        }

        if (*p == SRP_DISABLED_CHAR) {
            fprintf(stderr, "afppasswd: no existing password set.\n");
            err = -1;
            goto done;
        }

        for (int i = 0; i < SRP_SALT_LEN; i++) {
            if (!isxdigit(p[i * 2]) || !isxdigit(p[i * 2 + 1])) {
                fprintf(stderr, "afppasswd: corrupt verifier file.\n");
                err = -1;
                goto done;
            }

            old_salt[i] = (unsigned char)((unhex(p[i * 2]) << 4) | unhex(p[i * 2 + 1]));
        }

        /* Parse existing verifier */
        const char *vp = p + SRP_HEX_SALT_LEN + 1; /* skip salt + colon */

        for (int i = 0; i < SRP_NBYTES; i++) {
            if (!isxdigit(vp[i * 2]) || !isxdigit(vp[i * 2 + 1])) {
                fprintf(stderr, "afppasswd: corrupt verifier file.\n");
                err = -1;
                goto done;
            }

            old_v[i] = (unsigned char)((unhex(vp[i * 2]) << 4) | unhex(vp[i * 2 + 1]));
        }

        /* Recompute verifier from entered password and compare */
        if (srp_compute_verifier(name, passwd, old_salt, check_v) != 0) {
            fprintf(stderr, "afppasswd: internal error computing verifier.\n");
            err = -1;
            goto done;
        }

        if (atalk_ct_memcmp(check_v, old_v, SRP_NBYTES) != 0) {
            fprintf(stderr, "afppasswd: invalid password.\n");
            explicit_bzero(check_v, sizeof(check_v));
            err = -1;
            goto done;
        }

        explicit_bzero(check_v, sizeof(check_v));
    }

    /* Get new password */
    if (collect_new_password(password, sizeof(password), pass, flags) != 0) {
        err = -1;
        goto done;
    }

    /* Generate new salt and compute verifier */
    gcry_randomize(new_salt, SRP_SALT_LEN, GCRY_STRONG_RANDOM);

    if (srp_compute_verifier(name, password, new_salt, new_v) != 0) {
        fprintf(stderr, "afppasswd: failed to compute verifier.\n");
        err = -1;
        goto done;
    }

    /* Encode as hex */
    srp_encode_hex(hex_buf, new_salt, new_v);
    /* Replace the single record from the start of the file; root's write
     * also enrols the account by handing it the file. */
    err = srp_write_record(fd, path, name, hex_buf,
                           (flags & OPT_ISROOT) ? uid : (uid_t) -1);

    if (err == 0) {
        printf("afppasswd: updated SRP verifier.\n");
    }

done:

    if (passwd != NULL) {
        explicit_bzero(passwd, strnlen(passwd, SRP_PASSWDLEN + 1));
    }

    explicit_bzero(new_salt, sizeof(new_salt));
    explicit_bzero(new_v, sizeof(new_v));
    explicit_bzero(old_salt, sizeof(old_salt));
    explicit_bzero(old_v, sizeof(old_v));
    explicit_bzero(check_v, sizeof(check_v));
    explicit_bzero(hex_buf, sizeof(hex_buf));
    explicit_bzero(password, sizeof(password));
    explicit_bzero(line, sizeof(line));
    fclose(fp);
    close(dirfd);
    return err;
}

/*!
 * @brief Disable the SRP account of a user with a root-owned placeholder record
 *
 * The call creates the verifier file when needed and takes a write lock
 * without waiting. It revokes the enrollment first: the file becomes
 * root-owned with mode 0600 before the placeholder replaces the record. The
 * file and the directory reach the disk before the call returns.
 *
 * @param[in] path  verifier directory
 * @param[in] name  user name
 * @param[in] uid   UID of the user
 * @returns 0, or -1 after a message
 */
static int disable_srp_verifier(const char *path, const char *name, uid_t uid)
{
    char line[SRP_USERNAME_MAX_LEN + SRP_FORMAT_LEN + 1];
    struct flock lock = {0};
    int dirfd = -1, fd = -1;
    size_t name_len;
    int length;
    int err = -1;

    if (!srp_valid_username(name)) {
        fprintf(stderr, "afppasswd: invalid username.\n");
        return -1;
    }

    name_len = strnlen(name, SRP_USERNAME_MAX_LEN + 1);
    length = snprintf(line, sizeof(line), "%s:", name);

    if (length < 0 || (size_t)length != name_len + 1 ||
            (size_t)length + SRP_FIELDS_LEN >
            sizeof(line)) {
        fprintf(stderr, "afppasswd: username is too long.\n");
        return -1;
    }

    memset(line + length, SRP_DISABLED_CHAR, SRP_HEX_SALT_LEN);
    length += SRP_HEX_SALT_LEN;
    line[length++] = ':';
    memset(line + length, SRP_DISABLED_CHAR, SRP_HEX_V_LEN);
    length += SRP_HEX_V_LEN;
    line[length++] = '\n';

    if ((dirfd = open_srp_verifier_directory(path)) < 0) {
        return -1;
    }

    /* Creation makes disable idempotent and handles uid-reuse cleanup. */
    if ((fd = open_srp_verifier(dirfd, path, uid, 1)) < 0) {
        goto done;
    }

    lock.l_type = F_WRLCK;
    lock.l_start = 0;
    lock.l_len = 0;
    lock.l_whence = SEEK_SET;

    /* Do not let a user-held advisory lock block an administrator forever. */
    if (fcntl(fd, F_SETLK, &lock) < 0) {
        fprintf(stderr, "afppasswd: can't lock verifier in %s: %s\n", path,
                strerror(errno));
        goto done;
    }

    /* Revoke enrolment before replacing the record. */
    if (fchown(fd, 0, (gid_t) -1) < 0 || fchmod(fd, 0600) < 0 ||
            ftruncate(fd, 0) < 0 || lseek(fd, 0, SEEK_SET) < 0 ||
            write(fd, line, length) != length || fsync(fd) < 0 ||
            fsync(dirfd) < 0) {
        fprintf(stderr, "afppasswd: can't disable verifier in %s: %s\n", path,
                strerror(errno));
        goto unlock;
    }

    err = 0;
unlock:
    lock.l_type = F_UNLCK;

    if (fcntl(fd, F_SETLK, &lock) < 0) {
        fprintf(stderr, "afppasswd: can't unlock verifier in %s: %s\n", path,
                strerror(errno));
        err = -1;
    }

done:

    if (fd >= 0) {
        close(fd);
    }

    close(dirfd);
    explicit_bzero(line, sizeof(line));
    return err;
}

/*!
 * @brief Create the SRP verifier directory with a disabled placeholder record
 * for each account
 *
 * The directory gets mode 0755 and has to be new. Every account from minuid up
 * with a valid user name gets a root-owned placeholder file named after its
 * UID, which revokes any enrollment. The first failed file ends the run.
 *
 * @param[in] path    directory path
 * @param[in] minuid  lowest UID that gets a placeholder
 * @returns 0, or -1 after a message
 */
static int create_srp_directory(const char *path, uid_t minuid)
{
    struct passwd *pwd;
    int dirfd, err = 0;

    if (mkdir(path, 0755) < 0) { //NOSONAR: granting permissions to 'others' is intentional
        fprintf(stderr, "afppasswd: can't create SRP verifier directory %s: %s\n",
                path, strerror(errno));
        return -1;
    }

    if ((dirfd = open_srp_verifier_directory(path)) < 0) {
        return -1;
    }

    if (fchmod(dirfd, 0755) < 0) { //NOSONAR: granting permissions to 'others' is intentional
        fprintf(stderr,
                "afppasswd: can't set permissions on SRP verifier directory %s: %s\n",
                path, strerror(errno));
        close(dirfd);
        return -1;
    }

    setpwent();

    while ((pwd = getpwent())) {
        if (pwd->pw_uid < minuid) {
            continue;
        }

        int fd;
        /* username + ":" + placeholder salt + ":" + placeholder verifier + "\n" */
        size_t namelen = strnlen(pwd->pw_name, sizeof(buf));

        if (!srp_valid_username(pwd->pw_name) || namelen == sizeof(buf) ||
                namelen + SRP_FORMAT_LEN > sizeof(buf) - 1) {
            continue;
        }

        int n = snprintf(buf, sizeof(buf), "%s:", pwd->pw_name);

        /* Placeholder asterisks for salt */
        for (int i = 0; i < SRP_HEX_SALT_LEN; i++) {
            buf[n++] = SRP_DISABLED_CHAR;
        }

        buf[n++] = ':';

        /* Placeholder asterisks for verifier */
        for (int i = 0; i < SRP_HEX_V_LEN; i++) {
            buf[n++] = SRP_DISABLED_CHAR;
        }

        buf[n++] = '\n';
        fd = open_srp_verifier(dirfd, path, pwd->pw_uid, 1);

        if (fd < 0) {
            err = -1;
            break;
        }

        /* Reinitialization must revoke enrollment for existing files too. */
        if (fchown(fd, 0, (gid_t) -1) < 0 || ftruncate(fd, 0) < 0 ||
                lseek(fd, 0, SEEK_SET) < 0 || write(fd, buf, n) != n ||
                fsync(fd) < 0) {
            fprintf(stderr, "afppasswd: problem writing to %s: %s\n",
                    path, strerror(errno));
            err = -1;
            close(fd);
            break;
        }

        close(fd);
    }

    endpwent();
    close(dirfd);
    return err;
}

/*!
 * @brief Tell whether a stat result is a directory of the caller without group
 * or other permissions
 *
 * @param[in] st   stat result
 * @param[in] uid  UID of the caller
 * @returns nonzero for such a directory, or 0
 */
static int private_store_is_callers(const struct stat *st, uid_t uid)
{
    return S_ISDIR(st->st_mode) && st->st_uid == uid
           && (st->st_mode & (S_IRWXG | S_IRWXO)) == 0;
}

/*!
 * @brief Bootstrap a single-user server's private SRP verifier directory
 *
 * Only the calling user's own uid file is created. Refusals that need no
 * password come first, the password and record next, the store last, and a
 * create that fails after the file exists removes it again.
 *
 * @param[in] path   the verifier directory, created when absent
 * @param[in] uid    the calling user, owner of the directory and the record
 * @param[in] flags  OPT_FORCE replaces an existing verifier, OPT_NOCRACK
 *                   skips the dictionary check
 * @param[in] pass   -w value, "" to prompt
 *
 * @returns 0 on success, -1 on failure (message already printed)
 */
static int create_private_srp_verifier(const char *path, uid_t uid, int flags,
                                       const char *pass)
{
    const struct passwd *pwd;
    struct stat st;
    char uid_name[3 * sizeof(uid_t) + 1];
    char store[MAXPATHLEN + 1];
    char verifier[MAXPATHLEN + 1];
    char password[SRP_PASSWDLEN + 1] = {0};
    unsigned char salt[SRP_SALT_LEN] = {0};
    unsigned char v[SRP_NBYTES] = {0};
    char hex_buf[SRP_HEX_SALT_LEN + 1 + SRP_HEX_V_LEN] = {0};
    int dirfd = -1, fd = -1;
    int existed;
    int created = 0;
    int err = -1;
    size_t len = strlcpy(store, path, sizeof(store));

    if (len >= sizeof(store)) {
        fprintf(stderr, "afppasswd: SRP verifier directory path is too long.\n");
        return -1;
    }

    /* a trailing slash makes lstat() and an O_NOFOLLOW open follow a final
     * symbolic link, which the directory rule below is there to refuse */
    while (len > 1 && store[len - 1] == '/') {
        store[--len] = '\0';
    }

    path = store;

    if ((pwd = getpwuid(uid)) == NULL) {
        fprintf(stderr, "afppasswd: can't get password entry.\n");
        return -1;
    }

    if (!srp_valid_username(pwd->pw_name)) {
        fprintf(stderr, "afppasswd: invalid username.\n");
        return -1;
    }

    if (srp_uid_filename(uid, uid_name, sizeof(uid_name)) < 0) {
        return -1;
    }

    if (snprintf(verifier, sizeof(verifier), "%s/%s", path, uid_name)
            >= (int)sizeof(verifier)) {
        fprintf(stderr, "afppasswd: SRP verifier directory %s is too long.\n",
                path);
        return -1;
    }

    /* Refuse before prompting what needs no password; the descriptor checks
     * below remain the authoritative ones. */
    existed = lstat(verifier, &st) == 0;

    if (existed && !(flags & OPT_FORCE)) {
        fprintf(stderr,
                "afppasswd: verifier %s/%s already exists; use -f to replace it.\n",
                path, uid_name);
        return -1;
    }

    if (lstat(path, &st) == 0) {
        if (!private_store_is_callers(&st, uid)) {
            fprintf(stderr,
                    "afppasswd: SRP verifier directory %s must be a mode-0700 directory owned by uid %ju.\n",
                    path, (uintmax_t)uid);
            return -1;
        }
    } else if (errno != ENOENT) {
        fprintf(stderr, "afppasswd: can't open SRP verifier directory %s: %s\n",
                path, strerror(errno));
        return -1;
    }

    /* Everything a prompt can reject happens before the store is touched. */
    if (collect_new_password(password, sizeof(password), pass, flags) != 0) {
        return -1;
    }

    gcry_randomize(salt, SRP_SALT_LEN, GCRY_STRONG_RANDOM);

    if (srp_compute_verifier(pwd->pw_name, password, salt, v) != 0) {
        fprintf(stderr, "afppasswd: failed to compute verifier.\n");
        goto done;
    }

    srp_encode_hex(hex_buf, salt, v);

    if (mkdir(path, 0700) < 0 && errno != EEXIST) {
        fprintf(stderr, "afppasswd: can't create SRP verifier directory %s: %s\n",
                path, strerror(errno));
        goto done;
    }

    if ((dirfd = open_srp_verifier_directory(path)) < 0) {
        goto done;
    }

    /* An existing directory must already be the caller's private store. */
    if (fstat(dirfd, &st) < 0 || !private_store_is_callers(&st, uid)) {
        fprintf(stderr,
                "afppasswd: SRP verifier directory %s must be a mode-0700 directory owned by uid %ju.\n",
                path, (uintmax_t)uid);
        goto done;
    }

    if (fchmod(dirfd, 0700) < 0) {
        fprintf(stderr,
                "afppasswd: can't set permissions on SRP verifier directory %s: %s\n",
                path, strerror(errno));
        goto done;
    }

    /* O_EXCL tells this call's file from one another run created since the
     * prompt; only the former is removed on failure */
    fd = openat(dirfd, uid_name,
                O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);

    if (fd >= 0) {
        created = 1;
    } else if (errno == EEXIST && (flags & OPT_FORCE)) {
        fd = openat(dirfd, uid_name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    }

    if (fd < 0) {
        if (errno == EEXIST) {
            fprintf(stderr,
                    "afppasswd: verifier %s/%s already exists; use -f to replace it.\n",
                    path, uid_name);
        } else {
            fprintf(stderr, "afppasswd: can't create verifier %s/%s: %s\n",
                    path, uid_name, strerror(errno));
        }

        goto done;
    }

    if (validate_srp_verifier_file(fd, uid, path, 0) < 0) {
        goto done;
    }

    if (srp_write_record(fd, path, pwd->pw_name, hex_buf, (uid_t) -1) < 0) {
        goto done;
    }

    if (fsync(dirfd) < 0) {
        fprintf(stderr, "afppasswd: can't sync SRP verifier directory %s: %s\n",
                path, strerror(errno));
        goto done;
    }

    printf("afppasswd: created SRP verifier %s/%s.\n", path, uid_name);
    err = 0;
done:

    /* Remove a file this call created and could not finish, so the retry
     * needs no -f. An existing verifier is left as the write left it. */
    if (err != 0 && created) {
        unlinkat(dirfd, uid_name, 0);
    }

    if (fd >= 0) {
        close(fd);
    }

    if (dirfd >= 0) {
        close(dirfd);
    }

    explicit_bzero(password, sizeof(password));
    explicit_bzero(salt, sizeof(salt));
    explicit_bzero(v, sizeof(v));
    explicit_bzero(hex_buf, sizeof(hex_buf));
    return err;
}

/*!
 * @brief Print the usage of afppasswd for root and for users to stderr
 */
static void print_usage(void)
{
    fprintf(stderr, "afppasswd (Netatalk %s)\n", VERSION);
#ifdef USE_CRACKLIB
    fprintf(stderr,
            "Usage (root): afppasswd [-cmn] [-a username | -d username] [-p directory] [-u minuid] [-w string]\n");
#else
    fprintf(stderr,
            "Usage (root): afppasswd [-cm] [-a username | -d username] [-p directory] [-u minuid] [-w string]\n");
#endif
    fprintf(stderr,
            "Usage (user): afppasswd [-c -p directory] [-f] [-w string]\n");
    fprintf(stderr, "  -a user   add or reset password for the named user\n");
    fprintf(stderr,
            "  -d user   disable the named user's SRP verifier\n");
    fprintf(stderr,
            "  -c        create and initialize the credential store\n");
    fprintf(stderr,
            "  -f        replace your own verifier with -c -p\n");
    fprintf(stderr, "  -m        migrate a legacy flat SRP verifier file\n");
#ifdef USE_CRACKLIB
    fprintf(stderr, "  -n        disable password strength check\n");
#endif
    fprintf(stderr, "  -u uid    minimum uid to use, defaults to 100\n");
    fprintf(stderr,
            "  -p path   path to SRP verifier directory\n");
    fprintf(stderr, "  -w string use string as password\n");
}

/*!
 * @brief Manage the SRP verifiers of afpd
 *
 * A user can change the SRP password of the calling account, or create the
 * private verifier directory of a single-user server with -c -p. Root can add
 * or reset a user with -a and disable one with -d. Root can also create a
 * credential store with -c and migrate a flat verifier file with -m.
 *
 * @param[in] argc  argument count
 * @param[in] argv  argument vector
 * @returns 0, or -1 after a message
 */
int main(int argc, char **argv)
{
    struct stat st;
    int flags;
    uid_t uid_min = UID_START, uid;
    const char *path = NULL;
    int adduser_seen = 0, disable_seen = 0, path_seen = 0;
    int password_seen = 0, uid_seen = 0;
    const char *pass = "";
    const char *add_username = NULL;
    const char *disable_username = NULL;
    int i, err = 0;
    extern char *optarg;
    extern int optind;
    uid = getuid();

    /* Permanently discard an inherited setuid-root installation during an
     * upgrade before parsing even a path option. New installations are 0755. */
    if (uid != 0 && geteuid() != uid &&
            (setuid(uid) < 0 || geteuid() != uid)) {
        fprintf(stderr, "afppasswd: can't drop obsolete elevated privileges: %s\n",
                strerror(errno));
        return -1;
    }

    if (initialize_libgcrypt() != 0) {
        return -1;
    }

    flags = (uid == 0) ? OPT_ISROOT : 0;

    while ((i = getopt(argc, argv, AFPPASSWD_OPTSTRING)) != EOF) {
        switch (i) {
        case 'c': /* create and initialize the credential store */
            flags |= OPT_CREATE;
            break;

        case 'a': /* add a new user */
            flags |= OPT_ADDUSER;
            add_username = optarg;
            adduser_seen = 1;
            break;

        case 'd': /* disable an SRP verifier */
            flags |= OPT_DISABLE;
            disable_username = optarg;
            disable_seen = 1;
            break;

        case 'f': /* force an action */
            flags |= OPT_FORCE;
            break;

        case 'm': /* migrate the legacy flat SRP verifier file */
            flags |= OPT_MIGRATE;
            break;

        case 'u':  /* minimum uid to use. default is 100 */
            if (parse_minimum_uid(optarg, &uid_min) < 0) {
                fprintf(stderr, "afppasswd: invalid minimum uid: %s\n", optarg);
                err++;
            } else {
                uid_seen = 1;
            }

            break;
#ifdef USE_CRACKLIB

        case 'n': /* disable CRACKLIB check */
            flags |= OPT_NOCRACK;
            break;
#endif /* USE_CRACKLIB */

        case 'p': /* path to the SRP verifier directory */
            path = optarg;
            path_seen = 1;
            break;

        case 'w': /* password string */
            pass = optarg;
            password_seen = 1;
            break;

        default:
            err++;
            break;
        }
    }

    /* No positional arguments are accepted: the username, when needed,
     * comes from -a (root adding/updating a user), -d (root disabling a user),
     * or getuid() (a regular user changing their own password). */
    if (err || optind != argc) {
        print_usage();
        return -1;
    }

    /* A regular user may only update that user's own SRP verifier, or
     * bootstrap the private verifier directory of a single-user server with
     * -c -p, where -f and -w are also accepted. The path names no privilege
     * boundary now that inherited setuid privileges are discarded above; the
     * filesystem validates access to it. */
    if (!(flags & OPT_ISROOT) &&
            ((flags & (OPT_ADDUSER | OPT_NOCRACK | OPT_MIGRATE | OPT_DISABLE)) ||
             adduser_seen || disable_seen || uid_seen ||
             (!(flags & OPT_CREATE) && ((flags & OPT_FORCE) || password_seen)))) {
        fprintf(stderr,
                "ERROR: non-root users may update only their own SRP verifier.\n\n");
        print_usage();
        return -1;
    }

    if (!(flags & OPT_ISROOT) && (flags & OPT_CREATE) && !path_seen) {
        fprintf(stderr,
                "afppasswd: non-root -c requires -p with a private verifier directory; see afppasswd(1).\n");
        return -1;
    }

    if ((flags & OPT_MIGRATE) &&
            ((flags & ~(OPT_ISROOT | OPT_MIGRATE)) ||
             uid_seen || password_seen)) {
        fprintf(stderr,
                "afppasswd: -m accepts only -p; stop afpd before migration.\n");
        print_usage();
        return -1;
    }

    if ((flags & OPT_ADDUSER) && (flags & OPT_DISABLE)) {
        fprintf(stderr, "afppasswd: -a and -d cannot be combined.\n");
        print_usage();
        return -1;
    }

    /* A user's bootstrap keeps -w so that it can be scripted. */
    if ((flags & OPT_CREATE) &&
            ((flags & (OPT_ADDUSER | OPT_DISABLE)) ||
             (password_seen && (flags & OPT_ISROOT)))) {
        fprintf(stderr, "afppasswd: -c cannot be combined with -a, -d, or -w.\n");
        print_usage();
        return -1;
    }

    if (uid_seen && !(flags & OPT_CREATE)) {
        fprintf(stderr, "afppasswd: -u is valid only with -c.\n");
        print_usage();
        return -1;
    }

    if ((flags & OPT_FORCE) && (flags & OPT_ISROOT)) {
        fprintf(stderr, "afppasswd: -f is valid only for a user's own -c -p.\n");
        print_usage();
        return -1;
    }

    if (flags & OPT_DISABLE) {
        if ((flags & (OPT_CREATE | OPT_FORCE | OPT_MIGRATE | OPT_NOCRACK))
                || uid_seen || password_seen) {
            fprintf(stderr, "afppasswd: -d accepts only -p.\n");
            print_usage();
            return -1;
        }
    }

    /* Root running an update must specify the user via -a or -d. */
    if ((flags & OPT_ISROOT) && !(flags & OPT_CREATE) &&
            !(flags & OPT_ADDUSER) && !(flags & OPT_DISABLE) &&
            !(flags & OPT_MIGRATE)) {
        fprintf(stderr,
                "ERROR: root must specify a user with -a or -d username.\n");
        print_usage();
        return -1;
    }

    if (!path_seen) {
        path = _PATH_AFPSRPVERIFIERPATH;
    }

    if (flags & OPT_MIGRATE) {
        return afppasswd_migrate_srp(path, 0);
    }

    if (flags & OPT_CREATE) {
        if ((flags & OPT_ISROOT) == 0) {
            return create_private_srp_verifier(path, uid, flags, pass);
        }

        i = lstat(path, &st);

        if (!i) {
            if (S_ISREG(st.st_mode)) {
                fprintf(stderr,
                        "afppasswd: %s is a legacy flat SRP verifier file; stop afpd and run 'afppasswd -m -p %s'.\n",
                        path, path);
            } else {
                fprintf(stderr,
                        "afppasswd: credential path already exists.\n");
            }

            return -1;
        }

        return create_srp_directory(path, uid_min);
    } else {
        struct passwd *pwd = NULL;
        /* Root specifies the user with -a; non-root users operate on themselves. */
        pwd = (flags & OPT_ISROOT) ?
              getpwnam((flags & OPT_DISABLE) ? disable_username : add_username) :
              getpwuid(uid);

        if (pwd) {
            /* the password prompt's dictionary check looks up the caller's
             * own entry, which on musl shares the static buffer with this one */
            uid_t pw_uid = pwd->pw_uid;
            char *name = strdup(pwd->pw_name);
            int rc;

            if (name == NULL) {
                fprintf(stderr, "afppasswd: out of memory.\n");
                return -1;
            }

            if (flags & OPT_DISABLE) {
                rc = disable_srp_verifier(path, name, pw_uid);
            } else {
                rc = update_srp_passwd(path, name, pw_uid, flags, pass);
            }

            free(name);
            return rc;
        }

        fprintf(stderr, "afppasswd: can't get password entry.\n");
        return -1;
    }
}
