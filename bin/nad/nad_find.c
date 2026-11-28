/*
 * Copyright (C) 2010 Frank Lahm <franklahm@gmail.com>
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
 * @brief The nad find command: search a volume for entries by name
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <dirent.h>

#include <bstrlib.h>

#include <atalk/adouble.h>
#include <atalk/cnid.h>
#include <atalk/directory.h>
#include <atalk/sl_names.h>
#include <atalk/util.h>

#include "nad.h"



/*!
 * @brief Print the usage of nad find to stdout
 */
static void usage_find(void)
{
    printf(
        "Usage: nad find [-v VOLUME_PATH] NAME\n\n"
        "The find utility searches for files and directories by name\n"
        "in an AFP volume's CNID database.\n\n"
        "The options are as follows:\n\n"
        "   -v   Use VOLUME_PATH as the volume to search rather than\n"
        "        the current working directory.\n"
    );
}

/*!
 * @brief Search a directory tree outside a volume for names a query matches
 *
 * The call prints each path whose last component the query matches, and it
 * descends into directories without following symbolic links.
 *
 * @param[in]  path   path to search from
 * @param[in]  query  the name comparison, as a volume's search reads it
 * @param[out] found  receives 1 after a match
 * @returns 0, or -1 for an error, which ends the search
 */
static int filesystem_find(const char *path, const struct sl_name_query *query,
                           int *found)
{
    struct stat st;
    const char *base;

    if (lstat(path, &st) != 0) {
        NAD_INFO("%s: %s", path, strerror(errno));
        return -1;
    }

    base = strrchr(path, '/');
    base = base ? base + 1 : path;

    if (sl_name_query_match(query, base, strlen(base))) {
        printf("%s\n", path);
        *found = 1;
    }

    if (!S_ISDIR(st.st_mode)) {
        return 0;
    }

    DIR *dir = opendir(path);

    if (dir == NULL) {
        NAD_INFO("%s: %s", path, strerror(errno));
        return -1;
    }

    struct dirent *ent;

    while ((ent = readdir(dir)) != NULL) {
        char child[MAXPATHLEN + 1];

        if (DIR_DOT_OR_DOTDOT(ent->d_name)) {
            continue;
        }

        if (snprintf(child, sizeof(child), "%s/%s", path, ent->d_name)
                >= (int)sizeof(child)) {
            NAD_INFO("%s/%s: name too long", path, ent->d_name);
            closedir(dir);
            return -1;
        }

        if (filesystem_find(child, query, found) != 0) {
            closedir(dir);
            return -1;
        }
    }

    closedir(dir);
    return 0;
}

/*!
 * @brief Append a bstring to a list and grow the list when it is full
 *
 * @param[in,out] sl  list
 * @param[in]     bs  string, which the list takes over
 * @returns BSTR_OK, or BSTR_ERR when the list does not grow
 */
int bstr_list_push(struct bstrList *sl, bstring bs)
{
    if (sl->qty == sl->mlen && bstrListAlloc(sl, sl->qty + 1) != BSTR_OK) {
        return BSTR_ERR;
    }

    sl->entry[sl->qty] = bs;
    sl->qty++;
    return BSTR_OK;
}

/*!
 * @brief Create an empty list with room for at least @p min entries
 *
 * @param[in] min  number of entries to allocate
 * @returns the list, or NULL when memory runs out
 */
struct bstrList *bstr_list_create_min(int min)
{
    struct bstrList *sl = NULL;

    if ((sl = bstrListCreate()) == NULL) {
        return NULL;
    }

    if ((bstrListAlloc(sl, min)) != BSTR_OK) {
        bstrListDestroy(sl);
        return NULL;
    }

    return sl;
}

/*!
 * @brief Join the strings of a list in reverse order, with an optional
 * separator between them
 *
 * The nad find command collects the path components from the entry up to the
 * volume root. The reverse order then gives the path from the root.
 *
 * @param[in] bl   list of strings
 * @param[in] sep  separator, or NULL for none
 * @returns the joined string, or NULL for an invalid list or when memory runs
 *          out
 */
bstring bjoin_inv(const struct bstrList *bl, const bstring sep)
{
    bstring b;
    int i, j, c, v;

    if (bl == NULL || bl->qty < 0) {
        return NULL;
    }

    if (sep != NULL && (sep->slen < 0 || sep->data == NULL)) {
        return NULL;
    }

    for (i = 0, c = 1; i < bl->qty; i++) {
        v = bl->entry[i]->slen;

        if (v < 0) {
            /* Invalid input */
            return NULL;
        }

        c += v;

        if (c < 0) {
            /* Wrap around ?? */
            return NULL;
        }
    }

    if (sep != NULL) {
        c += (bl->qty - 1) * sep->slen;
    }

    b = (bstring) malloc(sizeof(struct tagbstring));

    if (NULL == b) {
        return NULL;    /* Out of memory */
    }

    b->data = (unsigned char *) malloc(c);

    if (b->data == NULL) {
        free(b);
        return NULL;
    }

    b->mlen = c;
    b->slen = c - 1;

    for (i = bl->qty - 1, c = 0, j = 0; i >= 0; i--, j++) {
        if (j > 0 && sep != NULL) {
            memcpy(b->data + c, sep->data, sep->slen);
            c += sep->slen;
        }

        v = bl->entry[i]->slen;
        memcpy(b->data + c, bl->entry[i]->data, v);
        c += v;
    }

    b->data[c] = (unsigned char) '\0';
    return b;
}

/*!
 * @brief Run the nad find command, which searches a volume for entries by name
 *
 * The -v option names the volume, and the current directory is the default.
 * In a volume the call asks the CNID database for matches and prints the
 * full path of each. Outside a volume it searches the directory tree for
 * the names that the same search in a volume matches.
 *
 * @param[in] argc  argument count, starting one word before find
 * @param[in] argv  argument vector, starting one word before find
 * @param[in] obj   AFP configuration with the volumes
 * @returns 0 when a match turns up, or 1, while usage errors exit with 1
 */
int nad_find(int argc, char **argv, AFPObj *obj)
{
    int c, ret;
    afpvol_t vol;
    char *srchvol = strdup(getcwdpath());

    while ((c = getopt(argc - 1, &argv[1], ":v:")) != -1) {
        switch (c) {
        case 'v':
            free((void *)srchvol);
            srchvol = strdup(optarg);
            break;

        default:
            usage_find();
            free((void *)srchvol);
            exit(1);
        }
    }

    optind++;

    if ((argc - optind) != 1) {
        usage_find();
        free((void *)srchvol);
        exit(1);
    }

    set_signal();
    cnid_init();

    if (openvol_optional(obj, srchvol, &vol) != 0) {
        free((void *)srchvol);
        return 1;
    }

    if (argv[optind][0] == '\0') {
        NAD_FATAL("empty search term");
    }

    if (vol.vol->v_path == NULL) {
        const char *term = argv[optind];
        /* the term and the names on disk come in the unix charset */
        struct sl_name_query *query = sl_name_query_term_in(term, strlen(term),
                                                            false,
                                                            SL_NAMES_CASE,
                                                            CH_UNIX);
        int found = 0;

        if (query == NULL) {
            NAD_FATAL("invalid search term");
        }

        ret = filesystem_find(srchvol, query, &found) == 0 && found ? 0 : 1;
        sl_name_query_free(query);
        closevol(&vol);
        free((void *)srchvol);
        return ret;
    }

    free((void *)srchvol);
    int count;
    /* Must be >= CNID_FIND_MIN_BUFLEN; see libatalk/cnid/cnid.c. */
    char resbuf[CNID_FIND_MIN_BUFLEN];
    /* the database holds names in the volume's charset */
    char term[MAXPATHLEN + 1];
    size_t termlen = convert_string(CH_UNIX, vol.vol->v_volcharset,
                                    argv[optind], strlen(argv[optind]), term,
                                    sizeof(term));

    if (termlen == (size_t) -1) {
        NAD_FATAL("the search term does not convert to the volume's charset");
    }

    if ((count = cnid_find(vol.vol->v_cdb,
                           term,
                           termlen,
                           resbuf,
                           sizeof(resbuf),
                           NULL)) < 1) {
        ret = 1;
    } else {
        ret = 0;
        cnid_t cnid;
        const char *bufp = resbuf;
        bstring sep = bfromcstr("/");

        while (count--) {
            memcpy(&cnid, bufp, sizeof(cnid_t));
            bufp += sizeof(cnid_t);
            bstring path = NULL;
            bstring volpath = bfromcstr(vol.vol->v_path);
            BSTRING_STRIP_SLASH(volpath)
            char buffer[12 + MAXPATHLEN + 1];
            int buflen = 12 + MAXPATHLEN + 1;
            char *name;
            cnid_t did = cnid;
            struct bstrList *pathlist = bstr_list_create_min(32);

            while (did != DIRDID_ROOT) {
                if ((name = cnid_resolve(vol.vol->v_cdb, &did, buffer, buflen)) == NULL) {
                    goto next;
                }

                if (bstr_list_push(pathlist, bfromcstr(name)) < 0) {
                    NAD_FATAL("bstr_list_push failed for \"%s\"", name);
                    bstrListDestroy(pathlist);
                    bdestroy(volpath);
                    return 1;
                }
            }

            if (bstr_list_push(pathlist, volpath) < 0) {
                NAD_FATAL("bstr_list_push failed for volume path");
                bstrListDestroy(pathlist);
                bdestroy(volpath);
                return 1;
            }

            path = bjoin_inv(pathlist, sep);
            printf("%s\n", cfrombstr(path));
next:
            bstrListDestroy(pathlist);
            bdestroy(path);
        }

        bdestroy(sep);
    }

    closevol(&vol);
    return ret;
}
