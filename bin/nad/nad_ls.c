/*
 * Copyright (C) 2009 Frank Lahm <franklahm@gmail.com>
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
 * @brief The nad ls command: list entries with their Mac metadata
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <limits.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include <atalk/adouble.h>
#include <atalk/cnid.h>
#include <atalk/directory.h>

#include "nad.h"

#define ADv2_DIRNAME ".AppleDouble"

#define DIR_DOT_OR_DOTDOT(a) \
        ((strcmp(a, ".") == 0) || (strcmp(a, "..") == 0))


/* ls options */
static int ls_a;
static int ls_l;
static int ls_R;
static int ls_d;
static int ls_u;

/* Used for pretty printing */
static int first = 1;
static int recursion;

/*!
 * @brief Order two directory entries by name with strcmp, for scandir
 *
 * @param[in] a  first entry
 * @param[in] b  second entry
 * @returns a negative value, 0, or a positive value
 */
static int compare_names(const struct dirent **a, const struct dirent **b)
{
    return strcmp((*a)->d_name, (*b)->d_name);
}

static char           *netatalk_dirs[] = {
    ADv2_DIRNAME,
    ".AppleDB",
    ".AppleDesktop",
    NULL
};

static char *labels[] = {
    "---",
    "gry",
    "gre",
    "vio",
    "blu",
    "yel",
    "red",
    "ora"
};

/*!
 * @brief Tell whether a name is one of the netatalk folders .AppleDouble,
 * .AppleDB, and .AppleDesktop
 *
 * @param[in] name  directory entry name
 * @returns the matching table entry, or NULL
 */
static const char *check_netatalk_dirs(const char *name)
{
    for (int c = 0; netatalk_dirs[c]; c++) {
        if ((strcmp(name, netatalk_dirs[c])) == 0) {
            return netatalk_dirs[c];
        }
    }

    return NULL;
}


/*!
 * @brief Print the usage of nad ls and the meaning of its flag letters to
 * stdout
 */
static void usage_ls(void)
{
    printf(
        "Usage: nad ls [-adRl[u]] [file|dir, ...]\n\n"
        "The ls utility lists files and directories in an AFP volume.\n"
        "AppleDouble metadata and CNIDs are displayed in long output mode.\n\n"
        "  -a   Include . and .. entries.\n"
        "  -d   Directories are listed as plain files.\n"
        "  -R   List subdirectories recursively.\n"
        "  -l   Long output [-u: unix info]:\n"
        "     <unixinfo ...> <FinderFlags> <AFPAttributes> <Color> <Type> <Creator> <CNID from AppleDouble> <name>\n\n"
        "     FinderFlags (valid for (f)ile and/or (d)irectory):\n"
        "       d = On Desktop (f/d)\n"
        "       e = Hidden extension (f/d)\n"
        "       m = Shared (can run multiple times) (f)\n"
        "       n = No INIT resources (f)\n"
        "       i = Inited (f/d)\n"
        "       c = Custom icon (f/d)\n"
        "       t = Stationery (f)\n"
        "       s = Name locked (f/d)\n"
        "       b = Bundle (f/d)\n"
        "       v = Invisible (f/d)\n"
        "       a = Alias file (f/d)\n\n"
        "     AFPAttributes:\n"
        "       y = System (f/d)\n"
        "       w = No write (f)\n"
        "       p = Needs backup (f/d)\n"
        "       r = No rename (f/d)\n"
        "       l = No delete (f/d)\n"
        "       o = No copy (f)\n\n"
        "     Note: any letter appearing in uppercase means the flag is set\n"
        "           but it's a directory for which the flag is not allowed.\n"
    );
}

/*!
 * @brief Print the link count of an entry, five characters wide
 *
 * @param[in] statp  stat result of the entry
 */
static void print_numlinks(const struct stat *statp)
{
    printf("%5ld", (long)statp->st_nlink);
}

/*!
 * @brief Print the owner name of an entry, or the UID when the name is unknown
 *
 * @param[in] statp  stat result of the entry
 */
static void print_owner(const struct stat *statp)
{
    struct passwd *pwd = getpwuid(statp->st_uid);

    if (pwd == NULL) {
        printf(" %-8ld", (long)statp->st_uid);
    } else {
        printf(" %-8s", pwd->pw_name);
    }
}

/*!
 * @brief Print the group name of an entry, or the GID when the name is unknown
 *
 * @param[in] statp  stat result of the entry
 */
static void print_group(const struct stat *statp)
{
    struct group *grp = getgrgid(statp->st_gid);

    if (grp == NULL) {
        printf(" %-8ld", (long)statp->st_gid);
    } else {
        printf(" %-8s", grp->gr_name);
    }
}

/*!
 * @brief Print the size of an entry, or the major and minor numbers of a device
 *
 * The device numbers come from bits 15 to 8 and bits 7 to 0 of st_rdev.
 *
 * @param[in] statp  stat result of the entry
 */
static void print_size(const struct stat *statp)
{
    switch (statp->st_mode & S_IFMT) {
    case S_IFCHR:
    case S_IFBLK:
        printf("%4u,%4u", (unsigned)(statp->st_rdev >> 8),
               (unsigned)(statp->st_rdev & 0xFF));
        break;

    default:
        printf("%9lu", (unsigned long)statp->st_size);
    }
}

/*!
 * @brief Print the modification time of an entry as ls shows it
 *
 * Times within the last half year show the hour and the minute, and older or
 * future times show the year.
 *
 * @param[in] statp  stat result of the entry
 */
static void print_date(const struct stat *statp)
{
    time_t now;
    double diff;
    char buf[100];
    const char *fmt;

    if (time(&now) == -1) {
        printf(" ????????????");
        return;
    }

    diff = difftime(now, statp->st_mtime);

    if (diff < 0 || diff > 60 * 60 * 24 * 182.5) {
        fmt = "%b %e  %Y";
    } else {
        fmt = "%b %e %H:%M";
    }

    strftime(buf, sizeof(buf), fmt, localtime(&statp->st_mtime));
    printf(" %s", buf);
}

/*!
 * @brief Print the Mac metadata columns of an entry for nad ls -l
 *
 * The columns hold the Finder flags, the AFP attributes, the color label,
 * the type, the creator, and the CNID from the AppleDouble metadata. A
 * lowercase letter marks a set flag, and an uppercase one a flag that a
 * directory should not carry. Without metadata the columns hold dashes.
 * Outside a volume the CNID column shows `!NO-CNID`, and a missing CNID
 * shows `!ADVOL_CACHE`.
 *
 * @param[in] path  entry path
 * @param[in] vol   volume of the entry
 * @param[in] st    stat result of the entry
 */
static void print_flags(char *path, afpvol_t *vol, const struct stat *st)
{
    int adflags = 0;
    struct adouble ad;
    static const char no_finder_info[ADEDLEN_FINDERI];
    const char *FinderInfo;
    uint16_t FinderFlags;
    uint16_t AFPattributes;
    char type[5] = "----";
    char creator[5] = "----";
    int i;
    uint32_t cnid;

    if (S_ISDIR(st->st_mode)) {
        adflags = ADFLAGS_DIR;
    }

    if (vol->vol == NULL) {
        printf(" ----------- ------ --- ---- ----   !NO-CNID ");
        return;
    }

    ad_init(&ad, vol->vol);

    if (ad_metadata(path, adflags, &ad) < 0) {
        /* Print placeholder columns to maintain alignment */
        printf(" ----------- ------ --- ---- ----");

        /*
         * ad_metadata succeeds for .. in non-root dirs, so this
         * fallback only triggers for the volume root's parent,
         * which is the virtual DIRDID_ROOT_PARENT node (CNID 1).
         */
        if (vol->vol->v_path == NULL) {
            printf("   !NO-CNID ");
        } else if (strcmp(path, "..") == 0) {
            printf("  %10u ", ntohl(DIRDID_ROOT_PARENT));
        } else {
            printf("  !ADVOL_CACHE ");
        }

        return;
    }

    FinderInfo = ad_entry(&ad, ADEID_FINDERI);

    if (FinderInfo == NULL) {
        FinderInfo = no_finder_info;
    }

    memcpy(&FinderFlags, FinderInfo + 8, 2);
    FinderFlags = ntohs(FinderFlags);
    memcpy(type, FinderInfo, 4);
    memcpy(creator, FinderInfo + 4, 4);
    ad_getattr(&ad, &AFPattributes);
    AFPattributes = ntohs(AFPattributes);
    /*
      Finder flags. Lowercase means valid, uppercase means invalid because
      object is a dir and flag is only valid for files.
    */
    putchar(' ');

    if (FinderFlags & FINDERINFO_ISONDESK) {
        putchar('d');
    } else {
        putchar('-');
    }

    if (FinderFlags & FINDERINFO_HIDEEXT) {
        putchar('e');
    } else {
        putchar('-');
    }

    if (FinderFlags & FINDERINFO_ISHARED) {
        if (adflags & ADFLAGS_DIR) {
            putchar('M');
        } else {
            putchar('m');
        }
    } else {
        putchar('-');
    }

    if (FinderFlags & FINDERINFO_HASNOINITS) {
        if (adflags & ADFLAGS_DIR) {
            putchar('N');
        } else {
            putchar('n');
        }
    } else {
        putchar('-');
    }

    if (FinderFlags & FINDERINFO_HASBEENINITED) {
        putchar('i');
    } else {
        putchar('-');
    }

    if (FinderFlags & FINDERINFO_HASCUSTOMICON) {
        putchar('c');
    } else {
        putchar('-');
    }

    if (FinderFlags & FINDERINFO_ISSTATIONNERY) {
        if (adflags & ADFLAGS_DIR) {
            putchar('T');
        } else {
            putchar('t');
        }
    } else {
        putchar('-');
    }

    if (FinderFlags & FINDERINFO_NAMELOCKED) {
        putchar('s');
    } else {
        putchar('-');
    }

    if (FinderFlags & FINDERINFO_HASBUNDLE) {
        putchar('b');
    } else {
        putchar('-');
    }

    if (FinderFlags & FINDERINFO_INVISIBLE) {
        putchar('v');
    } else {
        putchar('-');
    }

    if (FinderFlags & FINDERINFO_ISALIAS) {
        putchar('a');
    } else {
        putchar('-');
    }

    putchar(' ');

    /* AFP attributes */
    if (AFPattributes & ATTRBIT_SYSTEM) {
        putchar('y');
    } else {
        putchar('-');
    }

    if (AFPattributes & ATTRBIT_NOWRITE) {
        if (adflags & ADFLAGS_DIR) {
            putchar('W');
        } else {
            putchar('w');
        }
    } else {
        putchar('-');
    }

    if (AFPattributes & ATTRBIT_BACKUP) {
        putchar('p');
    } else {
        putchar('-');
    }

    if (AFPattributes & ATTRBIT_NORENAME) {
        putchar('r');
    } else {
        putchar('-');
    }

    if (AFPattributes & ATTRBIT_NODELETE) {
        putchar('l');
    } else {
        putchar('-');
    }

    if (AFPattributes & ATTRBIT_NOCOPY) {
        if (adflags & ADFLAGS_DIR) {
            putchar('O');
        } else {
            putchar('o');
        }
    } else {
        putchar('-');
    }

    /* Color */
    printf(" %s ", labels[(FinderFlags & FINDERINFO_COLOR) >> 1]);

    /* Type & Creator */
    for (i = 0; i < 4; i++) {
        if (isalnum((unsigned char)type[i])) {
            putchar(type[i]);
        } else {
            putchar('-');
        }
    }

    putchar(' ');

    for (i = 0; i < 4; i++) {
        if (isalnum((unsigned char)creator[i])) {
            putchar(creator[i]);
        } else {
            putchar('-');
        }
    }

    putchar(' ');

    /* CNID */
    if (vol->vol->v_path == NULL) {
        printf("   !NO-CNID ");
    } else {
        cnid = ad_forcegetid(&ad);

        if (cnid) {
            printf(" %10u ", ntohl(cnid));
        } else {
            printf(" !ADVOL_CACHE ");
        }
    }

    ad_close(&ad, ADFLAGS_HF);
}

#define TYPE(b) ((st->st_mode & (S_IFMT)) == (b))
#define MODE(b) ((st->st_mode & (b)) == (b))

/*!
 * @brief Print the type letter and the permission bits of an entry as ls shows
 * them
 *
 * @param[in] st  stat result of the entry
 */
static void print_mode(const struct stat *st)
{
    if (TYPE(S_IFBLK)) {
        putchar('b');
    } else if (TYPE(S_IFCHR)) {
        putchar('c');
    } else if (TYPE(S_IFDIR)) {
        putchar('d');
    } else if (TYPE(S_IFIFO)) {
        putchar('p');
    } else if (TYPE(S_IFREG)) {
        putchar('-');
    } else if (TYPE(S_IFLNK)) {
        putchar('l');
    } else if (TYPE(S_IFSOCK)) {
        putchar('s');
    } else {
        putchar('?');
    }

    putchar(MODE(S_IRUSR) ? 'r' : '-');
    putchar(MODE(S_IWUSR) ? 'w' : '-');

    if (MODE(S_ISUID)) {
        if (MODE(S_IXUSR)) {
            putchar('s');
        } else {
            putchar('S');
        }
    } else if (MODE(S_IXUSR)) {
        putchar('x');
    } else {
        putchar('-');
    }

    putchar(MODE(S_IRGRP) ? 'r' : '-');
    putchar(MODE(S_IWGRP) ? 'w' : '-');

    if (MODE(S_ISGID)) {
        if (MODE(S_IXGRP)) {
            putchar('s');
        } else {
            putchar('S');
        }
    } else if (MODE(S_IXGRP)) {
        putchar('x');
    } else {
        putchar('-');
    }

    putchar(MODE(S_IROTH) ? 'r' : '-');
    putchar(MODE(S_IWOTH) ? 'w' : '-');

    if (MODE(S_IFDIR) && MODE(S_ISVTX)) {
        if (MODE(S_IXOTH)) {
            putchar('t');
        } else {
            putchar('T');
        }
    } else if (MODE(S_IXOTH)) {
        putchar('x');
    } else {
        putchar('-');
    }
}
#undef TYPE
#undef MODE

/*!
 * @brief Return the width of the terminal for column output
 *
 * The width comes from the window size of stdout, then from COLUMNS, and
 * the default is 80.
 *
 * @returns the width in characters
 */
static int get_terminal_width(void)
{
    struct winsize ws;
    const char *cols = getenv("COLUMNS");

    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        return ws.ws_col;
    }

    if (cols) {
        int w = atoi(cols);

        if (w > 0) {
            return w;
        }
    }

    return 80;
}

/*!
 * @brief Print a file name with a question mark for each character that does
 * not print
 *
 * @param[in] name  file name
 * @returns the number of characters printed
 */
static unsigned int print_name_sanitized(const char *name)
{
    unsigned int len = 0;

    for (const char *p = name; *p; p++) {
        if (isprint((unsigned char) * p)) {
            putchar(*p);
        } else {
            putchar('?');
        }

        len++;
    }

    return len;
}

/*!
 * @brief Print names in columns that fit the terminal width, filling each
 * column first
 *
 * Each column is two characters wider than the longest name.
 *
 * @param[in] names  names to print
 * @param[in] count  number of names
 */
static void print_columns(char **names, unsigned int count)
{
    if (count == 0) {
        return;
    }

    unsigned int term_width = get_terminal_width();
    /* Find max name length */
    unsigned int maxlen = 0;

    for (unsigned int i = 0; i < count; i++) {
        unsigned int len = (unsigned int)strnlen(names[i], MAXPATHLEN);

        if (len > maxlen) {
            maxlen = len;
        }
    }

    unsigned int col_width = maxlen + 2;
    unsigned int num_cols = term_width / col_width;

    if (num_cols < 1) {
        num_cols = 1;
    }

    unsigned int num_rows = (count + num_cols - 1) / num_cols;

    for (unsigned int row = 0; row < num_rows; row++) {
        for (unsigned int col = 0; col < num_cols; col++) {
            unsigned int idx = col * num_rows + row;

            if (idx >= count) {
                break;
            }

            unsigned int printed = print_name_sanitized(names[idx]);

            if (col < num_cols - 1
                    && (col + 1) * num_rows + row < count) {
                /* Pad to column width */
                for (unsigned int pad = printed; pad < col_width; pad++) {
                    putchar(' ');
                }
            }
        }

        printf("\n");
    }
}

/*!
 * @brief Print one entry, as a plain name or as a long line under -l
 *
 * The long line starts with the Unix columns under -u, followed by the Mac
 * metadata columns and the name.
 *
 * @param[in] path  entry path
 * @param[in] st    stat result of the entry
 * @param[in] vol   volume of the entry
 * @returns 0
 */
static int ad_print(char *path, const struct stat *st, afpvol_t *vol)
{
    if (! ls_l) {
        printf("%s\n", path);
        return 0;
    }

    /* Long output */
    if (ls_u) {
        print_mode(st);
        print_numlinks(st);
        print_owner(st);
        print_group(st);
        print_size(st);
        print_date(st);
    }

    print_flags(path, vol, st);
    printf("  ");
    print_name_sanitized(path);
    printf("\n");
    return 0;
}

/*!
 * @brief List a file, or the entries of a directory, and descend under -R
 *
 * For a regular file, or under -d, the call prints the entry itself. It
 * lists a directory from inside, sorted by name, in columns or long lines.
 * Dot files need -a, and the netatalk folders of a volume never show. Under
 * -R the call descends into each subdirectory with a header line, and at the
 * end it returns to the starting directory.
 *
 * @param[in] path  entry path
 * @param[in] vol   volume of the entry
 * @returns 0, or -1 for an error or a signal
 */
static int ad_ls_r(char *path, afpvol_t *vol)
{
    int ret = 0, cwd, dirprinted = 0, dirempty;
    char *tmp;
    static char cwdpath[MAXPATHLEN + 1];
    struct dirent **namelist = NULL;
    int n, i;
    struct dirent *ep;
    static struct stat st;      /* Save some stack space */

    if (first) {
        cwdpath[0] = 0;
    } else {
        strlcat(cwdpath, "/", sizeof(cwdpath));
    }

    strlcat(cwdpath, path, sizeof(cwdpath));
    first = 0;

    if (lstat(path, &st) < 0) {
        perror("Can't stat");
        return -1;
    }

    /* If its a file or a dir with -d option call ad_print and return */
    if (S_ISREG(st.st_mode) || ls_d) {
        return ad_print(path, &st, vol);
    }

    /* Its a dir: chdir to it remembering where we started */
    if ((cwd = open(".", O_RDONLY)) == -1) {
        perror("Can't open .");
        return -1;
    }

    if (chdir(path) != 0) {
        perror("Can't chdir");
        close(cwd);
        return -1;
    }

    n = scandir(".", &namelist, NULL, compare_names);

    if (n < 0) {
        perror("scandir");

        if (fchdir(cwd) < 0) {
            fprintf(stderr, "can't chdir to %i (%s)\n", cwd, strerror(errno));
        }

        close(cwd);
        return -1;
    }

    /* First run: print everything */
    dirempty = 1;
    /* For non-long mode, collect names for column output */
    char **col_names = NULL;
    unsigned int col_count = 0;

    if (! ls_l) {
        col_names = malloc((n + 2) * sizeof(char *));

        if (col_names == NULL) {
            perror("malloc");
            ret = -1;
            goto exit;
        }
    }

    /* Print . and .. first when -a is set */
    if (ls_a) {
        dirempty = 0;

        if (recursion && ! dirprinted) {
            printf("\n%s:\n", cwdpath);
            dirprinted = 1;
        }

        if (ls_l) {
            if (lstat(".", &st) >= 0) {
                ad_print(".", &st, vol);
            }

            if (lstat("..", &st) >= 0) {
                ad_print("..", &st, vol);
            }
        } else if (col_names != NULL) {
            col_names[col_count++] = ".";
            col_names[col_count++] = "..";
        }
    }

    for (i = 0; i < n; i++) {
        ep = namelist[i];

        if (alarmed) {
            ret = -1;
            goto exit;
        }

        /* Skip . and .. (handled above when -a is set) */
        if (DIR_DOT_OR_DOTDOT(ep->d_name)) {
            continue;
        }

        /* Check for netatalk special folders e.g. ".AppleDB" or ".AppleDesktop" */
        if (vol->vol->v_path && check_netatalk_dirs(ep->d_name) != NULL) {
            continue;
        }

        if ((ep->d_name[0] == '.') && ! ls_a) {
            continue;
        }

        dirempty = 0;

        if (recursion && ! dirprinted) {
            printf("\n%s:\n", cwdpath);
            dirprinted = 1;
        }

        if (ls_l) {
            if (lstat(ep->d_name, &st) < 0) {
                perror("Can't stat");
                ret = -1;
                goto exit;
            }

            ret = ad_print(ep->d_name, &st, vol);

            if (ret != 0) {
                goto exit;
            }
        } else if (col_names != NULL) {
            col_names[col_count++] = ep->d_name;
        }
    }

    if (! ls_l && ! dirempty) {
        print_columns(col_names, col_count);
    }

    /* Second run: recurse to dirs */
    if (ls_R) {
        for (i = 0; i < n; i++) {
            ep = namelist[i];

            if (alarmed) {
                ret = -1;
                goto exit;
            }

            /* Check if its "." or ".." */
            if (DIR_DOT_OR_DOTDOT(ep->d_name)) {
                continue;
            }

            /* Check for netatalk special folders e.g. ".AppleDB" or ".AppleDesktop" */
            if (vol->vol->v_path && check_netatalk_dirs(ep->d_name) != NULL) {
                continue;
            }

            if ((ret = lstat(ep->d_name, &st)) < 0) {
                perror("Can't stat");
                goto exit;
            }

            /* Recursion */
            if (S_ISDIR(st.st_mode)) {
                recursion = 1;
                ret = ad_ls_r(ep->d_name, vol);
            }

            if (ret != 0) {
                goto exit;
            }
        }
    }

exit:
    free(col_names);

    if (namelist) {
        for (i = 0; i < n; i++) {
            free(namelist[i]);
        }

        free(namelist);
    }

    if (fchdir(cwd) < 0) {
        fprintf(stderr, "can't chdir to %i (%s)\n", cwd, strerror(errno));
        ret = -1;
    }

    close(cwd);
    tmp = strrchr(cwdpath, '/');

    if (tmp) {
        *tmp = 0;
    }

    return ret;
}

/*!
 * @brief Run the nad ls command
 *
 * The options are -a, -d, -l, -R, and -u. Without a path the call lists the
 * current directory. Otherwise it lists the file arguments first and then
 * each directory with a header. The call skips paths that do not stat
 * without a message, and listing errors leave the exit status at 0.
 *
 * @param[in] argc  argument count, from the ls command on
 * @param[in] argv  argument vector, from the ls command on
 * @param[in] obj   AFP configuration with the volumes
 * @returns 0, 1 when a volume does not open, or -1 for an unknown option
 */
int nad_ls(int argc, char **argv, AFPObj *obj)
{
    int c, firstarg;
    afpvol_t vol;
    struct stat st;

    while ((c = getopt(argc, argv, ":adlRu")) != -1) {
        switch (c) {
        case 'a':
            ls_a = 1;
            break;

        case 'd':
            ls_d = 1;
            break;

        case 'l':
            ls_l = 1;
            break;

        case 'R':
            ls_R = 1;
            break;

        case 'u':
            ls_u = 1;
            break;

        default:
            usage_ls();
            return -1;
        }
    }

    set_signal();
    cnid_init();

    if ((argc - optind) == 0) {
        if (openvol_optional(obj, ".", &vol) != 0) {
            return 1;
        }

        ad_ls_r(".", &vol);
        closevol(&vol);
    } else {
        int havefile = 0;
        int rval = 0;
        firstarg = optind;

        /* First run: only print files from argv paths */
        while (optind < argc) {
            if (stat(argv[optind], &st) != 0) {
                goto next;
            }

            if (S_ISDIR(st.st_mode)) {
                goto next;
            }

            havefile = 1;
            first = 1;
            recursion = 0;

            if (openvol_optional(obj, argv[optind], &vol) != 0) {
                rval = 1;
                goto next;
            }

            ad_ls_r(argv[optind], &vol);
            closevol(&vol);
next:
            optind++;
        }

        if (havefile && (! ls_l)) {
            printf("\n");  /* Blank line between files and dirs */
        }

        /* Second run: print dirs */
        optind = firstarg;

        while (optind < argc) {
            if (stat(argv[optind], &st) != 0) {
                goto next2;
            }

            if (! S_ISDIR(st.st_mode)) {
                goto next2;
            }

            if ((optind > firstarg) || havefile) {
                printf("\n%s:\n", argv[optind]);
            }

            first = 1;
            recursion = 0;

            if (openvol_optional(obj, argv[optind], &vol) != 0) {
                rval = 1;
                goto next2;
            }

            ad_ls_r(argv[optind], &vol);
            closevol(&vol);
next2:
            optind++;
        }

        return rval;
    }

    return 0;
}
