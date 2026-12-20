/*!
 * @file
 * @brief What the CNID backends share and libatalk does not install
 */

#ifndef _ATALK_CNID_PRIVATE_H
#define _ATALK_CNID_PRIVATE_H 1

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>

#include <atalk/cnid.h>

/* Folder verdicts a folder search keeps; a collision costs another walk */
#define CNID_FIND_SCOPE_CACHE 16384

/*! A folder search's folder and the verdicts its walks keep */
struct cnid_find_scope {
    cnid_t scope;   /*!< the search's folder, in network order */
    struct {
        cnid_t did;
        bool under;
    } seen[CNID_FIND_SCOPE_CACHE];  /*!< by CNID, modulo the size */
};

/*! What a name search keeps between the calls of cnid_find_next() */
struct cnid_find_cursor {
    cnid_t after;                 /*!< the last CNID returned, network order */
    struct cnid_find_scope *sc;   /*!< cnid_find_under()'s verdicts, or NULL */
    uint32_t *dirs;               /*!< MySQL: the folders, in Id order */
    size_t ndirs;
};

/* The most lines a table's column or key description holds */
#define CNID_SCHEMA_LINES 64

int cnid_find_under(struct _cnid_db *cdb, struct cnid_find_scope *sc,
                    cnid_t did);
bool cnid_find_range(cnid_t scope_did, cnid_t after, int pass, uint32_t *lo,
                     uint32_t *hi);
bool cnid_schema_differ(char **live, int nlive, char **want, int nwant,
                        char *what, size_t size);
void cnid_log_rebuild(const struct vol *vol, const char *what);
bool cnid_dir_rooted(int fd, const struct stat *st);
bool cnid_dir_closed(int fd, const struct stat *st);
bool cnid_dir_trust(int fd, const struct stat *st, bool *closed);
int cnid_move_aside(const struct vol *vol, int dirfd, const char *name,
                    const struct stat *st, const char *why);

#endif
