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
 * @brief Tests of the PAP printer logins of the passwd, PAM and guest UAMs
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

#define append printer_login_append
#define uam_afpserver_option printer_login_uam_afpserver_option
#define uam_change_password printer_login_uam_change_password
#define uam_checkuser printer_login_uam_checkuser
#define uam_getname printer_login_uam_getname
#define uam_register printer_login_uam_register
#define uam_unregister printer_login_uam_unregister
#if defined(TEST_PRINTER_PASSWD)
#include "../../etc/uams/uams_passwd.c"
#define PRINTER_LOGIN passwd_printer
#define LOGIN_LINE "(u) (p)"
#elif defined(TEST_PRINTER_PAM)
#include "../../etc/uams/uams_pam.c"
#define PRINTER_LOGIN pam_printer
#define LOGIN_LINE "(u) (p)"
#elif defined(TEST_PRINTER_GUEST)
#include "../../etc/uams/uams_guest.c"
#define PRINTER_LOGIN noauth_printer
#define LOGIN_LINE "(u)"
#else
#error "define TEST_PRINTER_PASSWD, TEST_PRINTER_PAM or TEST_PRINTER_GUEST"
#endif
#undef append
#undef uam_afpserver_option
#undef uam_change_password
#undef uam_checkuser
#undef uam_getname
#undef uam_register
#undef uam_unregister

static char looked_up[UAM_USERNAMELEN + 1];

/* Stand-ins for the helpers the server gives a UAM */
int printer_login_uam_register(const int type, const char *path,
                               const char *name, ...)
{
    (void)type;
    (void)path;
    (void)name;
    return 0;
}

void printer_login_uam_unregister(const int type, const char *name)
{
    (void)type;
    (void)name;
}

struct passwd *printer_login_uam_getname(void *private, char *name,
                                         const int len)
{
    (void)private;
    snprintf(looked_up, sizeof(looked_up), "%.*s", len, name);
    return NULL;
}

int printer_login_uam_checkuser(void *private, const struct passwd *pwd)
{
    (void)private;
    (void)pwd;
    return -1;
}

int printer_login_uam_afpserver_option(void *private, const int what,
                                       void *option, size_t *len)
{
    (void)private;
    (void)what;
    (void)option;
    (void)len;
    return -1;
}

int printer_login_uam_change_password(void *obj, const char *user,
                                      const char *oldpw, const char *newpw)
{
    (void)obj;
    (void)user;
    (void)oldpw;
    (void)newpw;
    return AFPERR_MISC;
}

void printer_login_append(struct papfile *pf, const char *data, int len)
{
    (void)pf;
    (void)data;
    (void)len;
}

/*!
 * @brief Log in with a line that ends at the last byte of a readable page
 *
 * @returns EXIT_SUCCESS when the UAM takes the name u from the line, else
 *          EXIT_FAILURE
 */
int main(void)
{
    const long page_size = sysconf(_SC_PAGESIZE);
    const size_t line_len = sizeof(LOGIN_LINE) - 1;
    char username[UAM_USERNAMELEN + 1] = "";
    char *mapping;
    char *line;
    int result;
    int passed;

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

    line = mapping + page_size - line_len;
    memcpy(line, LOGIN_LINE, line_len);
    result = PRINTER_LOGIN(line, line + line_len, username, NULL);
    munmap(mapping, (size_t)page_size * 2);
    passed = strcmp(username, "u") == 0;
#ifndef TEST_PRINTER_GUEST
    passed = passed && strcmp(looked_up, "u") == 0;
#endif

    if (!passed) {
        fprintf(stderr, "login answered %d, name \"%s\", lookup \"%s\"\n",
                result, username, looked_up);
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
