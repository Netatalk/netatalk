/*
 * Copyright (C) 2026 Andy Lemin (andylemin)
 * Copyright (C) 2026 Daniel Markstedt <daniel@mindani.net>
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

/*
 * Configuration and signature-file unit tests. Each test is self-contained:
 * it writes its own fixture, checks the resulting options or signature, and
 * tears down.
 */

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atalk/adouble.h>
#include <atalk/afp.h>
#include <atalk/dsi.h>
#include <atalk/ea.h>

#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/netatalk_conf.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#include "afp_config.h"
#include "dircache.h"
#include "peer_lock.h"
#include "status.h"
#include "subtests_conf.h"
#include "test.h"

/* Fixture files live in the working directory (the meson build dir, like
 * the harness's own test.conf), not /tmp: no world-writable-dir exposure,
 * and the build dir's filesystem reliably supports user xattrs where a
 * tmpfs /tmp may not.  The conf tests run before the harness chdirs. */

/* Write ini text to a fresh temp file; returns malloc'd path or NULL. */
static char *conf_write_tmp(const char *ini_text)
{
    static char path_template[] = "utest_conf_XXXXXX";
    char *path = strdup(path_template);

    if (path == NULL) {
        return NULL;
    }

    int fd = mkstemp(path);

    if (fd == -1) {
        free(path);
        return NULL;
    }

    size_t len = strlen(ini_text);

    if (write(fd, ini_text, len) != (ssize_t)len) {
        close(fd);
        unlink(path);
        free(path);
        return NULL;
    }

    close(fd);
    return path;
}

/* Read a whole (small) log file into a malloc'd NUL-terminated buffer.
 * Returns NULL if the file exceeds the buffer: a truncated log would make
 * negative assertions (needle must be absent) silently pass. */
#define CONF_SLURP_MAX 65536

static char *conf_slurp(const char *path)
{
    FILE *fp = fopen(path, "r");

    if (fp == NULL) {
        return NULL;
    }

    char *buf = calloc(1, CONF_SLURP_MAX);

    if (buf) {
        size_t got = fread(buf, 1, CONF_SLURP_MAX - 1, fp);
        buf[got] = '\0'; //NOSONAR csecurity:S9340: fread() returns at most CONF_SLURP_MAX - 1 and buf holds CONF_SLURP_MAX bytes

        if (got == CONF_SLURP_MAX - 1 && fgetc(fp) != EOF) {
            fprintf(test_stream(),
                    "# conf_slurp: log %s exceeds %d bytes\n", path,
                    CONF_SLURP_MAX);
            free(buf);
            buf = NULL;
        }
    }

    fclose(fp);
    return buf;
}

/* Parse a config built from ini_body (appended below a [Global] header that
 * routes logging to logpath) into obj.  Returns 0 on success.  Failures
 * here are deliberately RED, not skips: pre-test env probes (conf_mklog,
 * conf_mkvoldir) skip, but a failure after setup succeeded once is
 * either product behaviour or a mid-run host problem worth surfacing. */
static int conf_parse_fixture_proto(AFPObj *obj, const char *ini_body,
                                    const char *logpath, int cmdlineflags,
                                    int proto)
{
    char ini[8192];
    int inilen = snprintf(ini, sizeof(ini),
                          "[Global]\n"
                          "log level = default:note\n"
                          "log file = %s\n"
                          "%s",
                          logpath, ini_body);

    if (inilen < 0 || (size_t)inilen >= sizeof(ini)) {
        fprintf(test_stream(), "# conf_parse_fixture: ini truncated\n");
        return -1;
    }

    char *conf = conf_write_tmp(ini);

    if (conf == NULL) {
        return -1;
    }

    memset(obj, 0, sizeof(*obj));
    obj->cmdlineconfigfile = conf;
    obj->cmdlineflags = cmdlineflags;
    obj->proto = proto;
    obj->uid = getuid();
    /* A previous test that failed mid-body may not have reached teardown:
     * reset the volume-list statics defensively before parsing. */
    unload_volumes(obj);

    if (afp_config_parse(obj, NULL) != 0) {
        unlink(conf);
        free(conf);
        obj->cmdlineconfigfile = NULL;
        return -1;
    }

    return 0;
}

static int conf_parse_fixture_flags(AFPObj *obj, const char *ini_body,
                                    const char *logpath, int cmdlineflags)
{
    return conf_parse_fixture_proto(obj, ini_body, logpath, cmdlineflags, 0);
}

static int conf_parse_fixture(AFPObj *obj, const char *ini_body,
                              const char *logpath)
{
    return conf_parse_fixture_flags(obj, ini_body, logpath, 0);
}

static void conf_teardown(AFPObj *obj, const char *logpath)
{
    unload_volumes(obj);
    afp_config_free(obj);

    if (obj->cmdlineconfigfile) {
        unlink(obj->cmdlineconfigfile);
        free(obj->cmdlineconfigfile);
        obj->cmdlineconfigfile = NULL;
    }

    if (logpath) {
        unlink(logpath);
    }

    /* Restore the harness's log routing (the fixture's afp_config_parse()
     * re-routed process logging to the temp log file). */
    setuplog("default:note", "/dev/stderr", true);
}

/* Truncate the log file between sub-cases so greps see only the current
 * case's messages. */
void conf_log_truncate(const char *logpath)
{
    int fd = open(logpath, O_WRONLY | O_TRUNC);

    if (fd != -1) {
        close(fd);
    }
}

/* 1 = needle present, 0 = definitely absent, -1 = log unreadable or
 * overflowed.  Callers compare against the exact value they assert so a
 * bad log can never satisfy either a positive or a negative assertion. */
int conf_log_contains(const char *logpath, const char *needle)
{
    char *log = conf_slurp(logpath);
    int found;

    if (log == NULL) {
        return -1;
    }

    found = strstr(log, needle) != NULL ? 1 : 0;
    free(log);
    return found;
}

/* Create a scratch volume directory; returns a malloc'd ABSOLUTE path or
 * NULL (the fixture inis carry it as the volume's "path" value, and the
 * harness chdirs into volumes later). */
static char *conf_mkvoldir(void)
{
    char dir[] = "utest_conf_vol_XXXXXX";
    char abspath[MAXPATHLEN + 1];

    if (mkdtemp(dir) == NULL) {
        return NULL;
    }

    if (realpath(dir, abspath) == NULL) {
        rmdir(dir);
        return NULL;
    }

    return strdup(abspath);
}

/* Whether dir's filesystem accepts user xattrs (the ea = sys/samba tests
 * assert the post-probe EA backend, which needs a capable fixture). */
static int conf_dir_xattr_ok(const char *dir)
{
    return sys_setxattr(dir, "org.netatalk.utest-xattr-probe", "1", 1, 0) == 0;
}

static struct vol *conf_vol_by_name(const char *name)
{
    for (struct vol *vol = getvolumes(); vol; vol = vol->v_next) {
        if (vol->v_localname && strcmp(vol->v_localname, name) == 0) {
            return vol;
        }
    }

    return NULL;
}

/* Parse a config AND load its volumes (LV_ALL: no session context). */
static int conf_parse_fixture_vols(AFPObj *obj, const char *ini_body,
                                   const char *logpath)
{
    if (conf_parse_fixture(obj, ini_body, logpath) != 0) {
        return -1;
    }

    if (load_afp_conf_vols(obj, LV_ALL) != 0) {
        conf_teardown(obj, NULL);
        return -1;
    }

    return 0;
}

/* A full fgets buffer without a name separator ends at buf's last byte.
 * Both an unquoted name and an unclosed quote must be skipped so the next
 * valid entry supplies the volume UUID. */
int utest_conf_uuid_skips_full_buffer_lines(void)
{
    static const char valid[] =
        "\"utestvol\"\t00112233-4455-6677-8899-AABBCCDDEEFF\n";
    static const char expected[] =
        "00112233-4455-6677-8899-AABBCCDDEEFF";
    char contents[1024 + sizeof(valid)];
    char body[512];
    char logpath[64];
    char *voldir = conf_mkvoldir();
    int failed = -1;

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body), "[utestvol]\npath = %s\n", voldir);

    for (int quoted = 0; quoted < 2; quoted++) {
        AFPObj obj;
        char *uuidpath;
        const struct vol *volume;
        memset(contents, 'A', 1023);

        if (quoted) {
            contents[0] = '"';
        }

        contents[1023] = '\n';
        memcpy(contents + 1024, valid, sizeof(valid));
        uuidpath = conf_write_tmp(contents);

        if (uuidpath == NULL) {
            goto cleanup;
        }

        if (conf_parse_fixture(&obj, body, logpath) != 0) {
            unlink(uuidpath);
            free(uuidpath);
            goto cleanup;
        }

        free(obj.options.uuidconf);
        obj.options.uuidconf = strdup(uuidpath);

        if (obj.options.uuidconf == NULL) {
            conf_teardown(&obj, NULL);
            unlink(uuidpath);
            free(uuidpath);
            goto cleanup;
        }

        int loaded = load_afp_conf_vols(&obj, LV_ALL);
        volume = conf_vol_by_name("utestvol");

        if (loaded != 0 || volume == NULL || volume->v_uuid == NULL
                || strcmp(volume->v_uuid, expected) != 0) {
            fprintf(test_stream(),
                    "# volume UUID: full-buffer %s line hid the valid UUID\n",
                    quoted ? "quoted" : "plain");
            conf_teardown(&obj, NULL);
            unlink(uuidpath);
            free(uuidpath);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
        unlink(uuidpath);
        free(uuidpath);
    }

    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* Make a mkstemp'd log path; returns 0 and fills buf, or -1. */
int conf_mklog(char *buf, size_t buflen)
{
    int fd;
    snprintf(buf, buflen, "utest_conf_log_XXXXXX");
    fd = mkstemp(buf);

    if (fd == -1) {
        return -1;
    }

    close(fd);
    return 0;
}

/* utest_conf_parse_bool: the strict boolean parser, table-driven through a
 * real boolean option ("advertise ssh" -> OPTION_ANNOUNCESSH, default 0).
 * Valid spellings parse with no warning; invalid values warn and keep the
 * default; empty is unset with no warning. */
int utest_conf_parse_bool(void)
{
    static const struct {
        const char *val;
        int expect_flag;    /* OPTION_ANNOUNCESSH set? */
        int expect_warning;
    } cases[] = {
        {"yes", 1, 0}, {"YES", 1, 0}, {"Yes", 1, 0},
        {"true", 1, 0}, {"True", 1, 0},
        {"on", 1, 0}, {"enabled", 1, 0}, {"1", 1, 0},
        {"y", 1, 0}, {"Y", 1, 0}, {"t", 1, 0}, {"T", 1, 0},
        {"no", 0, 0}, {"false", 0, 0}, {"off", 0, 0},
        {"disabled", 0, 0}, {"0", 0, 0},
        {"n", 0, 0}, {"N", 0, 0}, {"f", 0, 0}, {"F", 0, 0},
        /* invalid: warned, default (off) applies; whole-word matching, so
         * prefix accidents that iniparser accepted ('ture' -> true,
         * 'never' -> false) are rejected */
        {"maybe", 0, 1}, {"ture", 0, 1}, {"enable", 0, 1},
        {"never", 0, 1}, {"2", 0, 1}, {"10", 0, 1},
        /* empty: unset, no warning */
        {"", 0, 0},
    };
    AFPObj obj;
    char logpath[64];
    int failed = -1;

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char body[256];
        snprintf(body, sizeof(body), "advertise ssh = %s\n", cases[i].val);
        conf_log_truncate(logpath);

        if (conf_parse_fixture(&obj, body, logpath) != 0) {
            goto cleanup;
        }

        int flag = (obj.options.flags & OPTION_ANNOUNCESSH) ? 1 : 0;
        int warned = conf_log_contains(logpath, "is not a valid boolean");
        conf_teardown(&obj, NULL);

        if (flag != cases[i].expect_flag) {
            fprintf(test_stream(),
                    "# utest_conf_parse_bool: '%s' -> flag %d, expected %d\n",
                    cases[i].val, flag, cases[i].expect_flag);
            goto cleanup;
        }

        if (warned != cases[i].expect_warning) {
            fprintf(test_stream(),
                    "# utest_conf_parse_bool: '%s' -> warning %d, expected %d\n",
                    cases[i].val, warned, cases[i].expect_warning);
            goto cleanup;
        }
    }

    failed = 0;
cleanup:
    unlink(logpath);
    return failed;
}

/* utest_conf_permission_options_require_unix_priv: file perm, directory
 * perm, and umask are meaningful only on UNIX-privilege volumes. A
 * no-UNIX-privilege volume retains the configured values, but the live
 * accessors suppress all three options (including explicitly configured zero
 * masks). */
int utest_conf_permission_options_require_unix_priv(void)
{
    static const struct {
        const char *unix_priv;
        const char *umask;
        const char *file_perm;
        const char *directory_perm;
        mode_t expected_umask;
        mode_t expected_file_perm;
        mode_t expected_directory_perm;
        int expect_unix_priv;
    } cases[] = {
        {"no",  "0077", "0222", "0444", 0077, 0222, 0444, 0},
        {"no",  "0000", "0000", "0000", 0,    0,    0,    0},
        {"yes", "0077", "0222", "0444", 0077, 0222, 0444, 1},
        {"no",  NULL,   NULL,   NULL,   0,    0,    0,    0},
    };
    AFPObj obj;
    char logpath[64];
    char body[1024];
    char *voldir = conf_mkvoldir();
    int failed = -1;

    if (voldir == NULL || conf_mklog(logpath, sizeof(logpath)) != 0) {
        free(voldir);
        return TEST_SKIP;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char umask_line[32] = "";
        char file_perm_line[32] = "";
        char directory_perm_line[32] = "";

        if (cases[i].umask) {
            snprintf(umask_line, sizeof(umask_line), "umask = %s\n",
                     cases[i].umask);
        }

        if (cases[i].file_perm) {
            snprintf(file_perm_line, sizeof(file_perm_line), "file perm = %s\n",
                     cases[i].file_perm);
        }

        if (cases[i].directory_perm) {
            snprintf(directory_perm_line, sizeof(directory_perm_line),
                     "directory perm = %s\n", cases[i].directory_perm);
        }

        int n = snprintf(body, sizeof(body),
                         "[utestvol]\n"
                         "path = %s\n"
                         "ea = none\n"
                         "unix priv = %s\n"
                         "%s"
                         "%s"
                         "%s",
                         voldir, cases[i].unix_priv,
                         umask_line, file_perm_line, directory_perm_line);

        if (n < 0 || (size_t)n >= sizeof(body)) {
            goto cleanup;
        }

        conf_log_truncate(logpath);

        if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
            goto cleanup;
        }

        const struct vol *vol = conf_vol_by_name("utestvol");
        int unix_priv = vol && (vol->v_flags & AFPVOL_UNIX_PRIV) ? 1 : 0;
        mode_t effective_umask = vol ? vol_umask(vol) : 0;
        mode_t effective_file_perm = vol ? vol_fperm(vol) : 0;
        mode_t effective_directory_perm = vol ? vol_dperm(vol) : 0;
        mode_t expected_effective_umask = cases[i].expect_unix_priv
                                          ? cases[i].expected_umask : 0;
        mode_t expected_effective_file_perm = cases[i].expect_unix_priv
                                              ? cases[i].expected_file_perm : 0;
        mode_t expected_effective_directory_perm = cases[i].expect_unix_priv
                                                   ? cases[i].expected_directory_perm : 0;

        if (vol == NULL || unix_priv != cases[i].expect_unix_priv
                || vol->v_umask != cases[i].expected_umask
                || vol->v_fperm != cases[i].expected_file_perm
                || vol->v_dperm != cases[i].expected_directory_perm
                || effective_umask != expected_effective_umask
                || effective_file_perm != expected_effective_file_perm
                || effective_directory_perm != expected_effective_directory_perm) {
            fprintf(test_stream(),
                    "# utest_conf_permission_options_require_unix_priv: case %zu: "
                    "unix priv %d/%d umask %04o/%04o (%04o) file %04o/%04o (%04o) "
                    "directory %04o/%04o (%04o)\n",
                    i, unix_priv, cases[i].expect_unix_priv,
                    vol ? vol->v_umask : 0, cases[i].expected_umask,
                    effective_umask,
                    vol ? vol->v_fperm : 0, cases[i].expected_file_perm,
                    effective_file_perm,
                    vol ? vol->v_dperm : 0, cases[i].expected_directory_perm,
                    effective_directory_perm);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
    }

    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}


/* utest_conf_ea_fallback: the ea (G)/(V) resolution chain, one loaded
 * volume per case.
 *   1. [Global] ea = ad, volume silent            -> ad        (global)
 *   2. [Global] ea = ad, volume ea = sys          -> sys       (volume wins)
 *   3. preset ea = none beats [Global] ea = ad    -> none      (preset)
 *   4. preset + volume ea = sys                   -> sys       (volume beats preset)
 *   5. [Global] ea = samba                        -> sys + AFPVOL_EA_SAMBA flag
 *   6. nothing set                                -> auto-detect, no samba flag
 *   7. [Global] ea = bogus                        -> warning + auto-detect
 * Cases needing the post-probe EA outcome require a user-xattr-capable
 * volume dir; the whole test skips without one. */
int utest_conf_ea_fallback(void)
{
    AFPObj obj;
    char logpath[64];
    int failed = -1;
    char body[1024];
    const struct vol *vol;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (!conf_dir_xattr_ok(voldir)) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    static const struct {
        const char *global_ea;   /* NULL = omit */
        const char *preset;      /* NULL = no preset section/selection */
        const char *vol_ea;      /* NULL = omit */
        int vfs_ea;
        int adouble;
        int samba_flag;
        const char *expect_log;  /* NULL = no assertion */
    } cases[] = {
        {"ad",    NULL,   NULL,  AFPVOL_EA_AD,   AD_VERSION2,   0, NULL},
        {"ad",    NULL,   "sys", AFPVOL_EA_SYS,  AD_VERSION_EA, 0, NULL},
        {"ad",    "none", NULL,  AFPVOL_EA_NONE, AD_VERSION,    0, NULL},
        {"ad",    "none", "sys", AFPVOL_EA_SYS,  AD_VERSION_EA, 0, NULL},
        {"samba", NULL,   NULL,  AFPVOL_EA_SYS,  AD_VERSION_EA, 1, NULL},
        /* absent everywhere: auto-detect probes the (xattr-capable)
         * fixture dir and resolves to sys, samba flag clear */
        {NULL,    NULL,   NULL,  AFPVOL_EA_SYS,  AD_VERSION_EA, 0, NULL},
        {
            "bogus", NULL,   NULL,  AFPVOL_EA_SYS,  AD_VERSION_EA, 0,
            "unknown ea mode \"bogus\"; using auto-detect"
        },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char global_line[64] = "";
        char preset_block[128] = "";
        char preset_line[64] = "";
        char vol_line[64] = "";

        if (cases[i].global_ea) {
            snprintf(global_line, sizeof(global_line), "ea = %s\n",
                     cases[i].global_ea);
        }

        if (cases[i].preset) {
            snprintf(preset_block, sizeof(preset_block),
                     "[utestpreset]\nea = %s\n", cases[i].preset);
            snprintf(preset_line, sizeof(preset_line),
                     "vol preset = utestpreset\n");
        }

        if (cases[i].vol_ea) {
            snprintf(vol_line, sizeof(vol_line), "ea = %s\n",
                     cases[i].vol_ea);
        }

        snprintf(body, sizeof(body),
                 "%s"
                 "%s"
                 "[utestvol]\n"
                 "path = %s\n"
                 "%s"
                 "%s",
                 global_line, preset_block, voldir, preset_line, vol_line);
        conf_log_truncate(logpath);

        if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
            goto cleanup;
        }

        vol = conf_vol_by_name("utestvol");

        if (vol == NULL) {
            fprintf(test_stream(),
                    "# utest_conf_ea_fallback: case %zu: volume did not load\n", i);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        int samba_flag = (vol->v_flags & AFPVOL_EA_SAMBA) ? 1 : 0;

        if (vol->v_vfs_ea != cases[i].vfs_ea
                || vol->v_adouble != cases[i].adouble
                || samba_flag != cases[i].samba_flag) {
            fprintf(test_stream(),
                    "# utest_conf_ea_fallback: case %zu: vfs_ea %d/%d adouble 0x%x/0x%x samba %d/%d\n",
                    i, vol->v_vfs_ea, cases[i].vfs_ea,
                    vol->v_adouble, cases[i].adouble,
                    samba_flag, cases[i].samba_flag);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        if (cases[i].expect_log
                && conf_log_contains(logpath, cases[i].expect_log) != 1) {
            fprintf(test_stream(),
                    "# utest_conf_ea_fallback: case %zu: expected log '%s' missing\n",
                    i, cases[i].expect_log);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
    }

    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_cnid_server_listen_ignored: 'cnid server' and 'cnid listen'
 * are removed options; a configuration that still sets them loads its
 * volume with the default scheme and logs one warning per option and
 * section, nothing else about them at debug level. An empty value is not
 * reported. */
int utest_conf_cnid_server_listen_ignored(void)
{
    AFPObj obj;
    char logpath[64];
    int failed = -1;
    int server_named;
    int listen_named;
    int volume_named;
    int server_logged;
    char body[1024];
    const struct vol *vol;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body),
             "log level = default:debug\n"
             "cnid server = localhost:4700\n"
             "cnid listen = localhost:4700\n"
             "[utestvol]\n"
             "path = %s\n"
             "cnid server = localhost:4700\n",
             voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    vol = conf_vol_by_name("utestvol");
    server_named = conf_log_contains(logpath,
                                     "removed option 'cnid server' "
                                     "in section [global]\n");
    listen_named = conf_log_contains(logpath,
                                     "removed option 'cnid listen' "
                                     "in section [global]\n");
    volume_named = conf_log_contains(logpath,
                                     "removed option 'cnid server' "
                                     "in section [utestvol]\n");
    server_logged = conf_log_contains(logpath, "CNID Server");

    if (vol == NULL || vol->v_cnidscheme == NULL
            || strcmp(vol->v_cnidscheme, DEFAULT_CNID_SCHEME) != 0
            || server_named != 1 || listen_named != 1 || volume_named != 1
            || server_logged != 0) {
        fprintf(test_stream(),
                "# utest_conf_cnid_server_listen_ignored: volume %s, "
                "cnid server in log: %d, cnid listen in log: %d, "
                "volume's cnid server in log: %d, CNID Server in log: %d\n",
                vol == NULL ? "did not load" : "loaded", server_named,
                listen_named, volume_named, server_logged);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    snprintf(body, sizeof(body),
             "log level = default:debug\n"
             "cnid server = localhost:4700\n"
             "cnid listen =\n"
             "[utestvol]\n"
             "path = %s\n",
             voldir);
    conf_log_truncate(logpath);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    server_named = conf_log_contains(logpath,
                                     "removed option 'cnid server' "
                                     "in section [global]\n");
    listen_named = conf_log_contains(logpath,
                                     "removed option 'cnid listen' "
                                     "in section [global]\n");
    volume_named = conf_log_contains(logpath,
                                     "removed option 'cnid server' "
                                     "in section [utestvol]\n");

    if (server_named != 1 || listen_named != 0 || volume_named != 0) {
        fprintf(test_stream(),
                "# utest_conf_cnid_server_listen_ignored: Global-only case: "
                "cnid server in log: %d, empty cnid listen in log: %d, "
                "volume's cnid server in log: %d\n",
                server_named, listen_named, volume_named);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_vol_dbnest_ignored: 'vol dbnest' is a removed option; a
 * volume's database directory stays the default under the state directory
 * and the option is named in a warning. */
int utest_conf_vol_dbnest_ignored(void)
{
    AFPObj obj;
    char logpath[64];
    int failed = -1;
    int dbnest_named;
    char body[1024];
    const struct vol *vol;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body),
             "vol dbnest = yes\n"
             "[utestvol]\n"
             "path = %s\n",
             voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    vol = conf_vol_by_name("utestvol");
    dbnest_named = conf_log_contains(logpath,
                                     "removed option 'vol dbnest' "
                                     "in section [global]\n");

    if (vol == NULL || vol->v_dbpath == NULL
            || strcmp(vol->v_dbpath, voldir) == 0
            || strncmp(vol->v_dbpath, _PATH_STATEDIR "CNID/",
                       strlen(_PATH_STATEDIR "CNID/")) != 0
            || strstr(vol->v_dbpath, "/utestvol/") == NULL
            || dbnest_named != 1) {
        fprintf(test_stream(),
                "# utest_conf_vol_dbnest_ignored: volume %s, dbpath %s, "
                "warning in log: %d\n",
                vol == NULL ? "did not load" : "loaded",
                vol == NULL || vol->v_dbpath == NULL ? "(none)" : vol->v_dbpath,
                dbnest_named);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_removed_options_ignored: a configuration that still sets the
 * options that gave a session other rights than its user's, or 'close vol',
 * loads its volume, and a warning names each option with its section. */
int utest_conf_removed_options_ignored(void)
{
    AFPObj obj;
    char logpath[64];
    int failed = -1;
    bool named = true;
    char body[1024];
    char warning[128];
    static const char *const options[][2] = {
        {"admin group", "global"},
        {"close vol", "global"},
        {"force group", "global"},
        {"force user", "global"},
        {"force xattr with sticky bit", "global"},
        {"force xattr with sticky bit", "utestvol"},
    };
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body),
             "admin group = daemon\n"
             "close vol = yes\n"
             "force group = daemon\n"
             "force user = daemon\n"
             "force xattr with sticky bit = yes\n"
             "[utestvol]\n"
             "path = %s\n"
             "force xattr with sticky bit = yes\n",
             voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        snprintf(warning, sizeof(warning),
                 "Ignoring removed option '%s' in section [%s]\n",
                 options[i][0], options[i][1]);

        if (conf_log_contains(logpath, warning) != 1) {
            fprintf(test_stream(),
                    "# utest_conf_removed_options_ignored: not logged: %s",
                    warning);
            named = false;
        }
    }

    if (conf_vol_by_name("utestvol") == NULL) {
        fprintf(test_stream(),
                "# utest_conf_removed_options_ignored: the volume did not "
                "load\n");
    } else if (named) {
        failed = 0;
    }

    conf_teardown(&obj, NULL);
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_removed_options_appletalk_parse: afpd's parse for its AppleTalk
 * listener names no removed option. */
int utest_conf_removed_options_appletalk_parse(void)
{
    AFPObj obj;
    char logpath[64];
    int named;

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    if (conf_parse_fixture_proto(&obj, "cnid server = localhost:4700\n",
                                 logpath, 0, AFPPROTO_ASP) != 0) {
        unlink(logpath);
        return -1;
    }

    named = conf_log_contains(logpath, "removed option 'cnid server'");
    conf_teardown(&obj, logpath);

    if (named != 0) {
        fprintf(test_stream(),
                "# utest_conf_removed_options_appletalk_parse: warning in "
                "log %d\n", named);
        return -1;
    }

    return 0;
}

/* utest_conf_singleuser_dbpath_volume_root: a single-user parse refuses a
 * [Global] vol dbpath that is a volume's path before making it owner-only. */
int utest_conf_singleuser_dbpath_volume_root(void)
{
    AFPObj obj;
    char logpath[64];
    char body[2 * MAXPATHLEN + 64];
    struct stat st = { 0 };
    int named;
    int failed = -1;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0 || chmod(voldir, 0750) != 0) {
        unlink(logpath);
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body),
             "vol dbpath = %s\n"
             "[utestvol]\n"
             "path = %s\n",
             voldir, voldir);

    if (conf_parse_fixture_flags(&obj, body, logpath, OPTION_SINGLEUSER) == 0) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_dbpath_volume_root: the parse took "
                "the volume's path as the [Global] vol dbpath\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    setuplog("default:note", "/dev/stderr", true);
    afp_config_free(&obj);
    named = conf_log_contains(logpath, "is the path of volume [utestvol]");

    if (named != 1 || stat(voldir, &st) != 0 || (st.st_mode & 0777) != 0750) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_dbpath_volume_root: refusal in log "
                "%d, mode %o\n", named, (unsigned int)(st.st_mode & 0777));
        goto cleanup;
    }

    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_strict_locking_keys: the canonical key, the deprecated alias,
 * their precedence, and the explicitness marker.  Global-only parse, no
 * volumes. */
int utest_conf_strict_locking_keys(void)
{
    AFPObj obj;
    char logpath[64];
    int failed = -1;
    static const struct {
        const char *body;
        int flag;             /* OPTION_STRICT_LOCKING expected? */
        int explicit_marker;
        int expect_deprecation;
        int expect_invalid;
    } cases[] = {
        {"strict locking = yes\n",                          1, 1, 0, 0},
        {"afp read locks = yes\n",                          1, 1, 1, 0},
        {"strict locking = no\nafp read locks = yes\n",     0, 1, 1, 0},
        {"strict locking = no\n",                           0, 1, 0, 0},
        {"strict locking = maybe\n",                        0, 0, 0, 1},
        /* invalid new key + valid alias: alias backfills, both warnings */
        {"strict locking = maybe\nafp read locks = yes\n",  1, 1, 1, 1},
        /* an empty canonical value is unset, so the alias decides */
        {"strict locking =\nafp read locks = yes\n",       1, 1, 1, 0},
        /* 'enabled' is a valid spelling under the strict parser */
        {"afp read locks = enabled\n",                      1, 1, 1, 0},
        {"afp read locks = garbled\n",                      0, 0, 1, 1},
    };

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        conf_log_truncate(logpath);

        if (conf_parse_fixture(&obj, cases[i].body, logpath) != 0) {
            goto cleanup;
        }

        int flag = (obj.options.flags & OPTION_STRICT_LOCKING) ? 1 : 0;
        int deprecated = conf_log_contains(logpath,
                                           "deprecated 'afp read locks'");
        int invalid = conf_log_contains(logpath, "is not a valid boolean");

        if (flag != cases[i].flag
                || obj.options.strict_locking_explicit != cases[i].explicit_marker
                || deprecated != cases[i].expect_deprecation
                || invalid != cases[i].expect_invalid) {
            fprintf(test_stream(),
                    "# utest_conf_strict_locking_keys: case %zu: flag %d/%d explicit %d/%d depr %d/%d invalid %d/%d\n",
                    i, flag, cases[i].flag,
                    obj.options.strict_locking_explicit, cases[i].explicit_marker,
                    deprecated, cases[i].expect_deprecation,
                    invalid, cases[i].expect_invalid);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
    }

    failed = 0;
cleanup:
    unlink(logpath);
    return failed;
}

/* Exercise the environment contract without needing a Kerberos installation.
 * Omission preserves the current environment, including after a reload. */
int utest_conf_k5_keytab_env(void)
{
    AFPObj obj;
    char logpath[64];
    const char *original = getenv("KRB5_KTNAME");
    char *saved = original ? strdup(original) : NULL;
    int failed = -1;
    static const struct {
        const char *body;
        const char *expected;
        const char *assignment;
    } cases[] = {
        {"", NULL, NULL},
        {"", "FILE:/inherited.keytab", NULL},
        {
            "k5 keytab = FILE:/key tabs/service=afp.keytab\n",
            "FILE:/key tabs/service=afp.keytab",
            "KRB5_KTNAME=FILE:/key tabs/service=afp.keytab"
        },
        {
            "k5 keytab = FILE:/replacement.keytab\n", "FILE:/replacement.keytab",
            "KRB5_KTNAME=FILE:/replacement.keytab"
        },
        {"", "FILE:/replacement.keytab", NULL},
    };

    if (original && saved == NULL) {
        return -1;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        free(saved);
        return TEST_SKIP;
    }

    if (unsetenv("KRB5_KTNAME") != 0) {
        goto cleanup;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (i == 1 && setenv("KRB5_KTNAME", cases[i].expected, 1) != 0) {
            goto cleanup;
        }

        if (conf_parse_fixture(&obj, cases[i].body, logpath) != 0) {
            goto cleanup;
        }

        const char *assignment = obj.options.k5keytab;

        if (cases[i].assignment
                ? assignment == NULL || strcmp(assignment, cases[i].assignment) != 0
                : assignment != NULL) {
            fprintf(test_stream(), "# k5 keytab options: case %zu: %s, expected %s\n",
                    i, assignment ? assignment : "(unset)",
                    cases[i].assignment ? cases[i].assignment : "(unset)");
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
        const char *value = getenv("KRB5_KTNAME");

        if (cases[i].expected ? value == NULL || strcmp(value, cases[i].expected) != 0
                : value != NULL) {
            fprintf(test_stream(), "# k5 keytab environment: case %zu: %s, expected %s\n",
                    i, value ? value : "(unset)",
                    cases[i].expected ? cases[i].expected : "(unset)");
            goto cleanup;
        }
    }

    failed = 0;
cleanup:

    if (saved ? setenv("KRB5_KTNAME", saved, 1) != 0 //NOSONAR env variable injection is deliberate in this test
            : unsetenv("KRB5_KTNAME") != 0) {
        failed = -1;
    }

    free(saved);
    unlink(logpath);
    return failed;
}

/* The directory-valued SRP option supersedes the old single-file name. */
int utest_conf_srp_verifier_path_keys(void)
{
    AFPObj obj;
    char logpath[64];
    int failed = -1;
    static const struct {
        const char *body;
        const char *expected;
        int expect_deprecation;
    } cases[] = {
        {"srp verifier path = /new/verifiers\n", "/new/verifiers", 0},
        {"srp passwd file = /old/value\n", "/old/value", 1},
        {
            "srp verifier path = /new/verifiers\n"
            "srp passwd file = /old/value\n",
            "/new/verifiers", 1
        },
    };

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        conf_log_truncate(logpath);

        if (conf_parse_fixture(&obj, cases[i].body, logpath) != 0) {
            goto cleanup;
        }

        int deprecated = conf_log_contains(logpath,
                                           "deprecated 'srp passwd file'");
        int migration = conf_log_contains(logpath,
                                          "run 'afppasswd -m'");

        if (obj.options.srpverifierpath == NULL ||
                strcmp(obj.options.srpverifierpath, cases[i].expected) != 0 ||
                deprecated != cases[i].expect_deprecation ||
                migration != cases[i].expect_deprecation) {
            fprintf(test_stream(),
                    "# utest_conf_srp_verifier_path_keys: case %zu: path %s/%s depr %d/%d migration %d/%d\n",
                    i,
                    obj.options.srpverifierpath ? obj.options.srpverifierpath : "(null)",
                    cases[i].expected, deprecated, cases[i].expect_deprecation,
                    migration, cases[i].expect_deprecation);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
    }

    failed = 0;
cleanup:
    unlink(logpath);
    return failed;
}

/* utest_conf_spotlight_results_limit_keys: the canonical key, the
 * deprecated alias, and their precedence.  Global-only parse, no
 * volumes. */
int utest_conf_spotlight_results_limit_keys(void)
{
    AFPObj obj;
    char logpath[64];
    int failed = -1;
    static const struct {
        const char *body;
        uint64_t limit;
        int expect_deprecation;
    } cases[] = {
        /* unset falls back to the shared default */
        {"", SPOTLIGHT_RESULTS_LIMIT_DEFAULT, 0},
        {"spotlight results limit = 4200\n", 4200, 0},
        /* below the minimum is raised to it, through either key */
        {"spotlight results limit = 42\n", SPOTLIGHT_RESULTS_LIMIT_MIN, 0},
        {"sparql results limit = 7\n", SPOTLIGHT_RESULTS_LIMIT_MIN, 1},
        /* 0 is explicit: it removes the limit for every backend */
        {"spotlight results limit = 0\n", 0, 0},
        {"sparql results limit = 0\n", 0, 1},
        /* a negative or unparsable value must not wrap into a huge
         * unsigned limit; it falls back to the default */
        {"spotlight results limit = -1\n", SPOTLIGHT_RESULTS_LIMIT_DEFAULT, 0},
        {"spotlight results limit = wat\n", SPOTLIGHT_RESULTS_LIMIT_DEFAULT, 0},
        /* an empty canonical key counts as unset, so the alias decides */
        {"spotlight results limit =\nsparql results limit = 4200\n", 4200, 1},
        /* the ceiling is accepted; above it falls back to the default */
        {
            "spotlight results limit = 16000000\n",
            SPOTLIGHT_RESULTS_LIMIT_MAX, 0
        },
        {
            "spotlight results limit = 16000001\n",
            SPOTLIGHT_RESULTS_LIMIT_DEFAULT, 0
        },
        /* an explicit canonical value always beats the alias */
        {"spotlight results limit = 4200\nsparql results limit = 7\n", 4200, 1},
    };

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        conf_log_truncate(logpath);

        if (conf_parse_fixture(&obj, cases[i].body, logpath) != 0) {
            goto cleanup;
        }

        int deprecated = conf_log_contains(logpath,
                                           "deprecated 'sparql results limit'");

        if (obj.options.spotlight_results_limit != cases[i].limit
                || deprecated != cases[i].expect_deprecation) {
            fprintf(test_stream(),
                    "# utest_conf_spotlight_results_limit_keys: case %zu: "
                    "limit %" PRIu64 "/%" PRIu64 " depr %d/%d\n",
                    i, obj.options.spotlight_results_limit, cases[i].limit,
                    deprecated, cases[i].expect_deprecation);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
    }

    failed = 0;
cleanup:
    unlink(logpath);
    return failed;
}

/*!
 * @brief The server quantum parses as a multiple of 4 KiB within its bounds
 *
 * @returns 0, -1, or TEST_SKIP when no log file can be made
 */
int utest_conf_server_quantum_4k(void)
{
    AFPObj obj;
    char logpath[64];
    int failed = -1;
    static const struct {
        const char *body;
        uint32_t quantum;
        int dsireadbuf;
        const char *warning;    /* NULL: no quantum warning */
    } cases[] = {
        {"", DSI_SERVQUANT_DEF, 32, NULL},
        {"server quantum = 1048576\n", 1048576, 32, NULL},
        {"server quantum = 1048577\n", 1052672, 32, NULL},
        /* the minimum is no multiple of 4 KiB */
        {"server quantum = 32000\n", 32768, 32, NULL},
        {"server quantum = 31999\n", DSI_SERVQUANT_DEF, 32, "out of valid range"},
        /* 32 of 256 MiB pass 1 GiB: the read-ahead clamp takes 4 */
        {"server quantum = 268431361\n", DSI_SERVQUANT_MAX, 4, NULL},
        {"server quantum = 268435457\n", DSI_SERVQUANT_MAX, 4, "exceeds maximum"},
        /* the largest value the parse reads */
        {"server quantum = 4294967295\n", DSI_SERVQUANT_MAX, 4, "exceeds maximum"},
        /* a suffix is invalid: the default */
        {"server quantum = 2097152K\n", DSI_SERVQUANT_DEF, 32, "is invalid"},
        /* six of the rounded value pass 1 GiB, six of the configured do not */
        {"server quantum = 178956970\ndsireadbuf = 6\n", 178958336, 5, NULL},
    };

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        conf_log_truncate(logpath);

        if (conf_parse_fixture(&obj, cases[i].body, logpath) != 0) {
            goto cleanup;
        }

        int warned = conf_log_contains(logpath, cases[i].warning
                                       ? cases[i].warning
                                       : "Config: server quantum");

        if (obj.options.server_quantum != cases[i].quantum
                || obj.options.dsireadbuf != cases[i].dsireadbuf
                || warned != (cases[i].warning != NULL)) {
            fprintf(test_stream(),
                    "# utest_conf_server_quantum_4k: case %zu: quantum %"
                    PRIu32 "/%" PRIu32 " dsireadbuf %d/%d warned %d\n", i,
                    obj.options.server_quantum, cases[i].quantum,
                    obj.options.dsireadbuf, cases[i].dsireadbuf, warned);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
    }

    failed = 0;
cleanup:
    unlink(logpath);
    return failed;
}

/* utest_conf_multiproto_defaults: multi protocol = yes with no explicit
 * settings applies the coherency defaults process-wide and logs the
 * note; a garbled strict locking value is ignored (warned) and the
 * default still applies; a mixed multi protocol + plain config applies
 * them too, both volumes load, and only the declaring volume carries the
 * flag; the key resolves through [Global]; an explicit volume-level 'no'
 * beats a [Global] 'yes'. */
int utest_conf_multiproto_defaults(void)
{
    AFPObj obj;
    char logpath[64];
    char body[1024];
    int failed = -1;
    const struct vol *vol;
    char *voldir = conf_mkvoldir();
    char *voldir2 = NULL;

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    voldir2 = conf_mkvoldir();

    if (voldir2 == NULL || conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);

        if (voldir2) {
            rmdir(voldir2);
            free(voldir2);
        }

        return TEST_SKIP;
    }

    /* Case 1: bare multi protocol = yes -> defaults applied + notes logged */
    snprintf(body, sizeof(body),
             "[utestvol]\npath = %s\nmulti protocol = yes\n", voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    vol = conf_vol_by_name("utestvol");

    if (vol == NULL || !(vol->v_flags & AFPVOL_MULTIPROTO)
            || !(obj.options.flags & OPTION_STRICT_LOCKING)
            || obj.options.dircache_validation_freq != 1
            || conf_log_contains(logpath,
                                 "defaulting 'strict locking' to yes") != 1) {
        fprintf(test_stream(),
                "# utest_conf_multiproto_defaults: defaults not applied (flags 0x%x freq %d)\n",
                obj.options.flags, obj.options.dircache_validation_freq);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    /* Case 2: garbled strict locking is ignored; the default applies */
    conf_log_truncate(logpath);
    snprintf(body, sizeof(body),
             "strict locking = garbled\n"
             "[utestvol]\npath = %s\nmulti protocol = yes\n", voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    if (!(obj.options.flags & OPTION_STRICT_LOCKING)
            || obj.options.strict_locking_explicit
            || conf_log_contains(logpath, "is not a valid boolean") != 1
            || conf_log_contains(logpath,
                                 "defaulting 'strict locking' to yes") != 1) {
        fprintf(test_stream(),
                "# utest_conf_multiproto_defaults: garbled value blocked the default\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    /* Case 3: mixed multi protocol + plain volumes; both load, defaults
     * process-wide, only the declaring volume carries the flag */
    conf_log_truncate(logpath);
    snprintf(body, sizeof(body),
             "[utestvol]\npath = %s\nmulti protocol = yes\n"
             "[utestvol2]\npath = %s\n",
             voldir, voldir2);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    vol = conf_vol_by_name("utestvol2");

    if (!(obj.options.flags & OPTION_STRICT_LOCKING)
            || obj.options.dircache_validation_freq != 1
            || conf_vol_by_name("utestvol") == NULL
            || vol == NULL || (vol->v_flags & AFPVOL_MULTIPROTO)) {
        fprintf(test_stream(),
                "# utest_conf_multiproto_defaults: mixed config failed\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    /* Case 4: [Global] multi protocol = yes reaches a plain volume */
    conf_log_truncate(logpath);
    snprintf(body, sizeof(body),
             "multi protocol = yes\n[utestvol]\npath = %s\n", voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    vol = conf_vol_by_name("utestvol");

    if (vol == NULL || !(vol->v_flags & AFPVOL_MULTIPROTO)
            || !(obj.options.flags & OPTION_STRICT_LOCKING)) {
        fprintf(test_stream(),
                "# utest_conf_multiproto_defaults: [Global] key did not reach the volume\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    /* Case 5: explicit volume-level 'no' beats a [Global] 'yes' */
    conf_log_truncate(logpath);
    snprintf(body, sizeof(body),
             "multi protocol = yes\n"
             "[utestvol]\npath = %s\nmulti protocol = no\n", voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    vol = conf_vol_by_name("utestvol");

    if (vol == NULL || (vol->v_flags & AFPVOL_MULTIPROTO)
            || (obj.options.flags & OPTION_STRICT_LOCKING)) {
        fprintf(test_stream(),
                "# utest_conf_multiproto_defaults: volume-level 'no' did not win\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    rmdir(voldir2);
    free(voldir2);
    return failed;
}

/* utest_conf_multiproto_explicit_wins: the core defaults-not-force test —
 * explicit weaker settings SURVIVE multi protocol = yes, each with its
 * verbose warning. */
int utest_conf_multiproto_explicit_wins(void)
{
    AFPObj obj;
    char logpath[64];
    char body[1024];
    int failed = -1;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body),
             "strict locking = no\n"
             "dircache validation freq = 100\n"
             "dircache rfork budget = 1024\n"
             "[utestvol]\npath = %s\nmulti protocol = yes\n",
             voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    if ((obj.options.flags & OPTION_STRICT_LOCKING)
            || obj.options.dircache_validation_freq != 100
            || obj.options.dircache_rfork_budget != 1024
            || !obj.options.strict_locking_explicit
            || !obj.options.dircache_validation_freq_explicit
            || !obj.options.dircache_rfork_budget_explicit) {
        fprintf(test_stream(),
                "# utest_conf_multiproto_explicit_wins: explicit settings overridden "
                "(flags 0x%x freq %d budget %d)\n",
                obj.options.flags, obj.options.dircache_validation_freq,
                obj.options.dircache_rfork_budget);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    if (conf_log_contains(logpath,
                          "'strict locking' is explicitly disabled") != 1
            || conf_log_contains(logpath,
                                 "'dircache validation freq' is explicitly 100") != 1
            || conf_log_contains(logpath,
                                 "rfork caching is explicitly enabled") != 1) {
        fprintf(test_stream(),
                "# utest_conf_multiproto_explicit_wins: missing coherency warnings\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_no_multiproto_regression: without multi protocol nothing
 * changes — strict locking stays off, an explicit freq keeps its value,
 * and no multi protocol log lines appear. */
int utest_conf_no_multiproto_regression(void)
{
    AFPObj obj;
    char logpath[64];
    char body[512];
    int failed = -1;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body),
             "dircache validation freq = 7\n[utestvol]\npath = %s\n", voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    if ((obj.options.flags & OPTION_STRICT_LOCKING)
            || obj.options.dircache_validation_freq != 7
            || conf_log_contains(logpath, "multi protocol") != 0) {
        fprintf(test_stream(),
                "# utest_conf_no_multiproto_regression: state changed without "
                "multi protocol (flags 0x%x freq %d)\n",
                obj.options.flags, obj.options.dircache_validation_freq);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_stock_defaults: a config that sets nothing gets the
 * single-accessor posture — dircache validation freq 100 with the
 * explicitness marker clear, strict locking off, and no multi protocol
 * flag on the volume. */
int utest_conf_stock_defaults(void)
{
    AFPObj obj;
    char logpath[64];
    char body[512];
    int failed = -1;
    const struct vol *vol;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body), "[utestvol]\npath = %s\n", voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    vol = conf_vol_by_name("utestvol");

    if (vol == NULL || (vol->v_flags & AFPVOL_MULTIPROTO)
            || (obj.options.flags & OPTION_STRICT_LOCKING)
            || obj.options.dircache_validation_freq != 100
            || obj.options.dircache_validation_freq_explicit) {
        fprintf(test_stream(),
                "# utest_conf_stock_defaults: unexpected stock posture "
                "(flags 0x%x freq %d explicit %d)\n",
                obj.options.flags, obj.options.dircache_validation_freq,
                obj.options.dircache_validation_freq_explicit);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_dircache_validation_freq_range: the parser bounds the option
 * so every reader can use it as-is.  An unparsable or out-of-range value
 * warns, falls back to the default, and does NOT count as explicit, so
 * the multi protocol coherency default still applies to it. */
int utest_conf_dircache_validation_freq_range(void)
{
    static const struct {
        const char *body;
        int freq;
        int expect_explicit;
        int expect_warning;
    } cases[] = {
        {"", DEFAULT_DIRCACHE_VALIDATION_FREQ, 0, 0},
        {"dircache validation freq = 1\n", 1, 1, 0},
        {"dircache validation freq = 100\n", 100, 1, 0},
        {
            "dircache validation freq = 0\n",
            DEFAULT_DIRCACHE_VALIDATION_FREQ, 0, 1
        },
        {
            "dircache validation freq = -1\n",
            DEFAULT_DIRCACHE_VALIDATION_FREQ, 0, 1
        },
        {
            "dircache validation freq = 101\n",
            DEFAULT_DIRCACHE_VALIDATION_FREQ, 0, 1
        },
        {
            "dircache validation freq = 10O\n",
            DEFAULT_DIRCACHE_VALIDATION_FREQ, 0, 1
        },
    };
    AFPObj obj;
    char logpath[64];
    int failed = -1;

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        conf_log_truncate(logpath);

        if (conf_parse_fixture(&obj, cases[i].body, logpath) != 0) {
            goto cleanup;
        }

        int warned = conf_log_contains(logpath, "dircache validation freq value");

        if (obj.options.dircache_validation_freq != cases[i].freq
                || obj.options.dircache_validation_freq_explicit
                != cases[i].expect_explicit
                || warned != cases[i].expect_warning) {
            fprintf(test_stream(),
                    "# utest_conf_dircache_validation_freq_range: case %zu: "
                    "freq %d/%d explicit %d/%d warned %d/%d\n",
                    i, obj.options.dircache_validation_freq, cases[i].freq,
                    obj.options.dircache_validation_freq_explicit,
                    cases[i].expect_explicit, warned, cases[i].expect_warning);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
    }

    failed = 0;
cleanup:
    unlink(logpath);
    return failed;
}

/* utest_conf_splice_size_bounds: a value below 4096, above 8 MiB or
 * unparsable warns and falls back to the default; a value in range is
 * rounded up to a power of two */
int utest_conf_splice_size_bounds(void)
{
    static const struct {
        const char *body;
        int size;
        int warned;
    } cases[] = {
        {"", 1048576, 0},
        {"splice size = 4096\n", 4096, 0},
        {"splice size = 262144\n", 262144, 0},
        {"splice size = 100000\n", 131072, 0},
        {"splice size = 8388608\n", 8388608, 0},
        {"splice size = 0\n", 1048576, 1},
        {"splice size = 4095\n", 1048576, 1},
        {"splice size = 8388609\n", 1048576, 1},
        {"splice size = 64k\n", 1048576, 1},
    };
    AFPObj obj;
    char logpath[64];
    int failed = -1;

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        conf_log_truncate(logpath);

        if (conf_parse_fixture(&obj, cases[i].body, logpath) != 0) {
            goto cleanup;
        }

        int warned = conf_log_contains(logpath, "splice size value");

        if (obj.options.splice_size != cases[i].size
                || warned != cases[i].warned) {
            fprintf(test_stream(),
                    "# utest_conf_splice_size_bounds: case %zu: "
                    "size %d/%d warned %d/%d\n", i,
                    obj.options.splice_size, cases[i].size,
                    warned, cases[i].warned);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
    }

    failed = 0;
cleanup:
    unlink(logpath);
    return failed;
}

/* utest_conf_multiproto_reverts_unusable_freq: an unusable explicit freq
 * is not an operator instruction, so multi protocol still defaults it to
 * 1 and logs the note rather than the weakens-coherency warning. */
int utest_conf_multiproto_reverts_unusable_freq(void)
{
    AFPObj obj;
    char logpath[64];
    char body[512];
    int failed = -1;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body),
             "dircache validation freq = 200\n"
             "[utestvol]\npath = %s\nmulti protocol = yes\n", voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    if (obj.options.dircache_validation_freq != 1
            || obj.options.dircache_validation_freq_explicit
            || conf_log_contains(logpath,
                                 "defaulting 'dircache validation freq' to 1") != 1
            || conf_log_contains(logpath,
                                 "'dircache validation freq' is explicitly") != 0) {
        fprintf(test_stream(),
                "# utest_conf_multiproto_reverts_unusable_freq: unusable value "
                "treated as explicit (freq %d explicit %d)\n",
                obj.options.dircache_validation_freq,
                obj.options.dircache_validation_freq_explicit);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_ea_samba_no_defaults: ea = samba selects the storage format
 * only — no coherency default changes, and the pointer to
 * multi protocol is logged. */
int utest_conf_ea_samba_no_defaults(void)
{
    AFPObj obj;
    char logpath[64];
    char body[512];
    int failed = -1;
    const struct vol *vol;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (!conf_dir_xattr_ok(voldir)) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body), "[utestvol]\npath = %s\nea = samba\n",
             voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    vol = conf_vol_by_name("utestvol");

    if (vol == NULL || !(vol->v_flags & AFPVOL_EA_SAMBA)
            || (vol->v_flags & AFPVOL_MULTIPROTO)
            || (obj.options.flags & OPTION_STRICT_LOCKING)
            || obj.options.dircache_validation_freq != 100
            || conf_log_contains(logpath,
                                 "defaulting 'strict locking' to yes") != 0
            || conf_log_contains(logpath,
                                 "selects only the storage format") != 1) {
        fprintf(test_stream(),
                "# utest_conf_ea_samba_no_defaults: ea = samba changed the "
                "coherency posture (flags 0x%x freq %d)\n",
                obj.options.flags, obj.options.dircache_validation_freq);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_multiproto_ea_recommendation: a multi protocol volume
 * without the samba EA format gets the loud ea = samba recommendation —
 * the unset wording when ea is absent, the explicit wording when the
 * operator chose another format, and no recommendation at all once
 * ea = samba is set. */
int utest_conf_multiproto_ea_recommendation(void)
{
    AFPObj obj;
    char logpath[64];
    char body[512];
    int failed = -1;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (!conf_dir_xattr_ok(voldir)) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    static const struct {
        const char *ea_line;
        const char *expect_present;
        const char *expect_absent;
    } cases[] = {
        {"", "with 'ea' unset", "explicitly"},
        {"ea = sys\n", "with 'ea' explicitly sys", NULL},
        {"ea = samba\n", NULL, "metadata stays in Netatalk's native format"},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        conf_log_truncate(logpath);
        snprintf(body, sizeof(body),
                 "[utestvol]\npath = %s\nmulti protocol = yes\n%s",
                 voldir, cases[i].ea_line);

        if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
            goto cleanup;
        }

        if ((cases[i].expect_present
                && conf_log_contains(logpath, cases[i].expect_present) != 1)
                || (cases[i].expect_absent
                    && conf_log_contains(logpath, cases[i].expect_absent) != 0)) {
            fprintf(test_stream(),
                    "# utest_conf_multiproto_ea_recommendation: case %zu: "
                    "wrong recommendation logging\n", i);
            conf_teardown(&obj, NULL);
            goto cleanup;
        }

        conf_teardown(&obj, NULL);
    }

    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_samba_requires_ea: an ea = samba volume on a filesystem
 * without user-xattr support must NOT load (hard-fail), other volumes in
 * the same config still load, and the process posture is untouched.
 * Needs a genuinely xattr-rejecting mount (probe must fail ENOTSUP);
 * skips when the host offers none. */
int utest_conf_samba_requires_ea(void)
{
    static const char *candidates[] = {"/proc", "/sys"};
    const char *noxattr = NULL;
    AFPObj obj;
    char logpath[64];
    char body[1024];
    int failed = -1;
    char *voldir;

    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (sys_setxattr(candidates[i], "org.netatalk.utest-xattr-probe",
                         "1", 1, 0) == -1 && errno == ENOTSUP) {
            noxattr = candidates[i];
            break;
        }
    }

    if (noxattr == NULL) {
        return TEST_SKIP;
    }

    voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body),
             "[utestsamba]\npath = %s\nea = samba\n[utestok]\npath = %s\n",
             noxattr, voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    if (conf_vol_by_name("utestsamba") != NULL
            || conf_vol_by_name("utestok") == NULL
            || (obj.options.flags & OPTION_STRICT_LOCKING)
            || conf_log_contains(logpath,
                                 "requires filesystem Extended Attribute support") != 1) {
        fprintf(test_stream(),
                "# utest_conf_samba_requires_ea: hard-fail contract broken "
                "(samba vol %p, ok vol %p, flags 0x%x)\n",
                (void *)conf_vol_by_name("utestsamba"),
                (void *)conf_vol_by_name("utestok"), obj.options.flags);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_samba_ea_failure_keeps_vid: a volume refused by the ea = samba
 * EA-support check must return its volume id.  The refusal happens after
 * creatvol() allocated a vid, and a misconfigured volume is retried on every
 * config reload, so a leak here walks lastvid to overflow and then refuses
 * valid volumes too.  Saturate the counter one short of overflow: the failed
 * samba volume must not consume the last vid, so the sibling volume still
 * loads. */
int utest_conf_samba_ea_failure_keeps_vid(void)
{
    static const char *candidates[] = {"/proc", "/sys"};
    const char *noxattr = NULL;
    AFPObj obj;
    char logpath[64];
    char body[1024];
    int failed = -1;
    char *voldir;

    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (sys_setxattr(candidates[i], "org.netatalk.utest-xattr-probe",
                         "1", 1, 0) == -1 && errno == ENOTSUP) {
            noxattr = candidates[i];
            break;
        }
    }

    if (noxattr == NULL) {
        return TEST_SKIP;
    }

    voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    /* samba volume first so it is the one that consumes a vid and fails */
    snprintf(body, sizeof(body),
             "[utestsamba]\npath = %s\nea = samba\n[utestok]\npath = %s\n",
             noxattr, voldir);

    if (conf_parse_fixture(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    /* Two vids left: the refused samba volume must give its one back, or
     * the sibling hits the overflow check. */
    conf_testutil_set_lastvid(UINT16_MAX - 2);

    if (load_afp_conf_vols(&obj, LV_ALL) != 0) {
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    if (conf_vol_by_name("utestsamba") != NULL
            || conf_vol_by_name("utestok") == NULL
            || conf_log_contains(logpath, "vid overflow") != 0) {
        fprintf(test_stream(),
                "# utest_conf_samba_ea_failure_keeps_vid: refused volume "
                "consumed a vid (ok vol %p)\n",
                (void *)conf_vol_by_name("utestok"));
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    conf_testutil_set_lastvid(0);
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_multiproto_defaults_not_leaked_on_failed_volume: a multi
 * protocol volume whose creatvol() fails AFTER the option parse (vid
 * saturation seam) must not change process defaults nor log that it did
 * — proves the defaults call sits in the commit block, not at the
 * parse. */
int utest_conf_multiproto_defaults_not_leaked_on_failed_volume(void)
{
    AFPObj obj;
    char logpath[64];
    char body[512];
    int failed = -1;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body),
             "[utestvol]\npath = %s\nmulti protocol = yes\n", voldir);

    if (conf_parse_fixture(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    /* Saturate the vid counter (after the fixture's defensive
     * unload_volumes(), which resets it): the single fresh load below then
     * hits creatvol()'s vid-overflow EC_FAIL after the option parse and
     * before the commit block. */
    conf_testutil_set_lastvid(UINT16_MAX);

    if (load_afp_conf_vols(&obj, LV_ALL) != 0) {
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    if (conf_vol_by_name("utestvol") != NULL
            || (obj.options.flags & OPTION_STRICT_LOCKING)
            || conf_log_contains(logpath, "multi protocol") != 0) {
        fprintf(test_stream(),
                "# utest_conf_multiproto_defaults_not_leaked: defaults leaked "
                "from a failed volume (flags 0x%x)\n", obj.options.flags);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    /* conf_teardown()'s unload_volumes() resets lastvid; reset again in
     * case we bailed before it ran. */
    conf_testutil_set_lastvid(0);
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_multiproto_reverts_compiled_defaults: multi protocol = yes
 * reverts the performance-oriented compiled defaults — the real freq
 * default of 100 goes back to 1, and a simulated rfork-cache-on default
 * (value set, explicitness marker clear, key absent from the config)
 * logs the exclusion note while the process-global budget stays. */
int utest_conf_multiproto_reverts_compiled_defaults(void)
{
    AFPObj obj;
    char logpath[64];
    char body[512];
    int failed = -1;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body),
             "[utestvol]\npath = %s\nmulti protocol = yes\n", voldir);

    if (conf_parse_fixture(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    obj.options.dircache_rfork_budget = 1024;

    if (load_afp_conf_vols(&obj, LV_ALL) != 0) {
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    /* freq reverts to 1 with the note; the budget stays (it is
     * process-global -- other volumes keep the cache; the multi protocol
     * volume is excluded per-volume at the fork.c gate) and the
     * exclusion note fires. */
    if (obj.options.dircache_validation_freq != 1
            || obj.options.dircache_rfork_budget != 1024
            || conf_log_contains(logpath,
                                 "defaulting 'dircache validation freq' to 1") != 1
            || conf_log_contains(logpath,
                                 "excluded from the rfork cache by default") != 1) {
        fprintf(test_stream(),
                "# utest_conf_multiproto_reverts_compiled_defaults: reversion "
                "failed (freq %d budget %d)\n",
                obj.options.dircache_validation_freq,
                obj.options.dircache_rfork_budget);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:
    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_load_afp_conf_vols_locked: the config loader fails closed
 * under lock contention and the failure is state-neutral.  A forked child
 * holds F_WRLCK on the config: load must fail after its one retry with no
 * volume loaded.  After release, the SAME AFPObj must load the volume on
 * the next call (proves the mtime was not consumed by the failed attempt).
 * Regression half: an uncontended load succeeds first try. */
int utest_conf_load_afp_conf_vols_locked(void)
{
    AFPObj obj;
    char logpath[64];
    char body[512];
    int failed = -1;
    struct peer peer;
    int peer_held = 0;
    char *voldir = conf_mkvoldir();

    if (voldir == NULL) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        rmdir(voldir);
        free(voldir);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body), "[utestvol]\npath = %s\n", voldir);

    /* Regression half: uncontended load succeeds. */
    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    if (conf_vol_by_name("utestvol") == NULL) {
        fprintf(test_stream(),
                "# utest_conf_load_afp_conf_vols_locked: uncontended load failed\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);

    /* Contended half: parse only, then have a forked peer hold F_WRLCK on
     * the config before the volume load.  POSIX locks are per-process, so
     * the peer's lock genuinely contends with the loader's read_lock. */
    if (conf_parse_fixture(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    if (peer_hold_lock(&peer, obj.options.configfile, F_WRLCK, 0, 0) != 0) {
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    peer_held = 1;

    if (load_afp_conf_vols(&obj, LV_ALL) == 0
            || conf_vol_by_name("utestvol") != NULL
            || conf_log_contains(logpath, "can't lock configfile") != 1) {
        fprintf(test_stream(),
                "# utest_conf_load_afp_conf_vols_locked: locked config did "
                "not fail closed\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    /* Release the peer and prove state-neutrality: the same AFPObj now
     * loads the volume. */
    peer_release(&peer);
    peer_held = 0;

    if (load_afp_conf_vols(&obj, LV_ALL) != 0
            || conf_vol_by_name("utestvol") == NULL) {
        fprintf(test_stream(),
                "# utest_conf_load_afp_conf_vols_locked: load after release "
                "failed - failed attempt was not state-neutral\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    failed = 0;
cleanup:

    if (peer_held) {
        peer_release(&peer);
    }

    unlink(logpath);
    rmdir(voldir);
    free(voldir);
    return failed;
}

/* utest_conf_dircache_resolve_size: bounds behaviour of the pure size
 * resolution helper; touches no dircache state (the binary's live
 * dircache from test.c stays intact). */
int utest_conf_dircache_resolve_size(void)
{
    static const struct {
        int reqsize;
        unsigned int expect;
    } cases[] = {
        {-1, 65536},        /* unset: default */
        {512, 65536},       /* below minimum: default, with warning */
        {1024, 1024},       /* minimum accepted verbatim */
        {100000, 131072},   /* in range: next power of two */
        {2000000, 1048576}, /* above maximum: clamp, with warning */
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        unsigned int got = dircache_resolve_size(cases[i].reqsize);

        if (got != cases[i].expect) {
            fprintf(test_stream(),
                    "# utest_conf_dircache_resolve_size: %d -> %u, want %u\n",
                    cases[i].reqsize, got, cases[i].expect);
            return -1;
        }
    }

    return 0;
}

/*!
 * @brief An account that is not root, with a passwd record
 *
 * @returns the runner's own record, or nobody's when the runner is root
 */
static const struct passwd *conf_nonroot_user(void)
{
    return getuid() == 0 ? getpwnam("nobody") : getpwuid(getuid());
}

/*!
 * @brief A private volume belongs to its named owner, with its state inside it
 *
 * Its CNID directory is .AppleDB inside it whatever the global or a preset's
 * vol dbpath says, and a section-level vol dbpath moves it unless the value
 * has a variable; a preset's 'private' makes a volume private; it uses sqlite
 * and the cnid search backend whatever cnid scheme and spotlight backend say,
 * a value in its own section logged unless it names the backend used, and a
 * global one not; 'private = $u' in a volume section names no account; a
 * reload of the same list for another account drops the private volume; an
 * empty 'private =' leaves a volume shared, and an empty vol dbpath keeps the
 * state in .AppleDB. One load holds the seven volume sections and their
 * preset, and a reload of it is another account's.
 *
 * @returns 0 when every section resolves that way
 */
int utest_conf_private_volume_state(void)
{
    AFPObj obj;
    char logpath[64];
    char body[8 * MAXPATHLEN];
    char expected[MAXPATHLEN + 16];
    char owner_name[MAXUSERLEN];
    /* read as a string only: no section opens a CNID database */
    const char dbdir[] = "/nonexistent/utestcnid";
    char *voldir[7] = { NULL, NULL, NULL, NULL, NULL, NULL, NULL };
    const struct vol *vol;
    /* root can't own a private volume, so a root run names another account */
    const struct passwd *owner = conf_nonroot_user();
    uid_t owner_uid;
    int failed = -1;

    if (owner == NULL || conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    /* the record is the C library's, which the load below may reuse */
    strlcpy(owner_name, owner->pw_name, sizeof(owner_name));
    owner_uid = owner->pw_uid;

    for (size_t i = 0; i < 7; i++) {
        if ((voldir[i] = conf_mkvoldir()) == NULL) {
            failed = TEST_SKIP;
            goto cleanup;
        }
    }

    snprintf(body, sizeof(body),
             "vol dbpath = %s\n"
             "cnid scheme = mysql\n"
             "[utestpriv]\n"
             "path = %s\n"
             "private = %s\n"
             "spotlight backend = localsearch\n"
             "cnid scheme = last\n"
             "[utestmoved]\n"
             "path = %s\n"
             "private = %s\n"
             "vol dbpath = %s\n"
             "cnid scheme = SQLite\n"
             "spotlight backend = cnid\n"
             "[utestdollar]\n"
             "path = %s\n"
             "private = $u\n"
             "[utestuserdb]\n"
             "path = %s\n"
             "private = %s\n"
             "vol dbpath = %s/$u\n"
             "[utestp]\n"
             "vol dbpath = %s\n"
             "private = %s\n"
             "[utestpreset]\n"
             "path = %s\n"
             "vol preset = utestp\n"
             "[utestshared]\n"
             "path = %s\n"
             "private =\n"
             "spotlight backend = localsearch\n"
             "[utestnodb]\n"
             "path = %s\n"
             "private = %s\n"
             "vol dbpath =\n",
             dbdir, voldir[0], owner_name, voldir[1], owner_name, dbdir,
             voldir[2], voldir[3], owner_name, dbdir, dbdir, owner_name,
             voldir[4], voldir[5], voldir[6], owner_name);
    snprintf(expected, sizeof(expected), "%s/.AppleDB", voldir[0]);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    vol = conf_vol_by_name("utestpriv");

    if (vol == NULL || strcmp(vol->v_dbpath, expected) != 0
            || strcmp(vol->v_cnidscheme, "sqlite") != 0
            || strcmp(vol->v_sl_backend_name, "cnid") != 0) {
        fprintf(test_stream(),
                "# utest_conf_private_volume_state: dbpath '%s' want '%s', "
                "scheme '%s', backend '%s'\n",
                vol ? vol->v_dbpath : "(no volume)", expected,
                vol ? vol->v_cnidscheme : "-",
                vol ? vol->v_sl_backend_name : "-");
        goto teardown;
    }

    /* the section's own values are logged, the global one and the values a
     * private volume uses are not */
    if (conf_log_contains(logpath, "'spotlight backend = localsearch'") != 1
            || conf_log_contains(logpath, "'cnid scheme = last'") != 1
            || conf_log_contains(logpath, "'cnid scheme = mysql'") != 0
            || conf_log_contains(logpath, "'cnid scheme = SQLite'") != 0
            || conf_log_contains(logpath, "'spotlight backend = cnid'") != 0) {
        fprintf(test_stream(),
                "# utest_conf_private_volume_state: a section option was not "
                "logged, or a global one or a value a private volume uses "
                "was\n");
        goto teardown;
    }

    vol = conf_vol_by_name("utestmoved");

    if (vol == NULL || strcmp(vol->v_dbpath, dbdir) != 0) {
        fprintf(test_stream(),
                "# utest_conf_private_volume_state: section dbpath '%s' "
                "want '%s'\n", vol ? vol->v_dbpath : "(no volume)", dbdir);
        goto teardown;
    }

    /* a variable would name the loader, not the volume's owner */
    snprintf(expected, sizeof(expected), "%s/.AppleDB", voldir[3]);
    vol = conf_vol_by_name("utestuserdb");

    if (vol == NULL || strcmp(vol->v_dbpath, expected) != 0
            || conf_log_contains(logpath, "takes no variable") != 1) {
        fprintf(test_stream(),
                "# utest_conf_private_volume_state: section dbpath with $u "
                "'%s' want '%s'\n", vol ? vol->v_dbpath : "(no volume)",
                expected);
        goto teardown;
    }

    snprintf(expected, sizeof(expected), "%s/.AppleDB", voldir[4]);
    vol = conf_vol_by_name("utestpreset");

    if (vol == NULL || strcmp(vol->v_dbpath, expected) != 0) {
        fprintf(test_stream(),
                "# utest_conf_private_volume_state: preset dbpath '%s' "
                "want '%s'\n", vol ? vol->v_dbpath : "(no volume)",
                expected);
        goto teardown;
    }

    vol = conf_vol_by_name("utestshared");

    if (vol == NULL || (vol->v_flags & AFPVOL_PRIVATE)) {
        fprintf(test_stream(),
                "# utest_conf_private_volume_state: an empty 'private =' did "
                "not leave the volume shared\n");
        goto teardown;
    }

    /* the shared volume keeps the scheme, path and backend the file gives */
    snprintf(expected, sizeof(expected), "%s/utestshared/", dbdir);

    if (strcmp(vol->v_cnidscheme, "mysql") != 0
            || strcmp(vol->v_dbpath, expected) != 0
            || strcmp(vol->v_sl_backend_name, "localsearch") != 0) {
        fprintf(test_stream(),
                "# utest_conf_private_volume_state: the shared volume took "
                "scheme '%s', dbpath '%s', backend '%s'\n", vol->v_cnidscheme,
                vol->v_dbpath, vol->v_sl_backend_name);
        goto teardown;
    }

    snprintf(expected, sizeof(expected), "%s/.AppleDB", voldir[6]);
    vol = conf_vol_by_name("utestnodb");

    if (vol == NULL || strcmp(vol->v_dbpath, expected) != 0) {
        fprintf(test_stream(),
                "# utest_conf_private_volume_state: an empty vol dbpath gave "
                "'%s', want '%s'\n", vol ? vol->v_dbpath : "(no volume)",
                expected);
        goto teardown;
    }

    if (conf_vol_by_name("utestdollar") != NULL
            || conf_log_contains(logpath,
                                 "'private' user \"$u\" is unknown") != 1) {
        fprintf(test_stream(),
                "# utest_conf_private_volume_state: 'private = $u' on a "
                "volume section was not refused\n");
        goto teardown;
    }

    /* a reload of the same list for another account; LV_ALL, so the uid
     * needs no record */
    obj.uid = owner_uid + 1;

    if (load_afp_conf_vols(&obj, LV_ALL | LV_FORCE) != 0
            || conf_vol_by_name("utestpriv") != NULL) {
        fprintf(test_stream(),
                "# utest_conf_private_volume_state: another account's reload "
                "kept the private volume\n");
        goto teardown;
    }

    failed = 0;
teardown:
    conf_teardown(&obj, NULL);
cleanup:

    for (size_t i = 0; i < 7; i++) {
        if (voldir[i]) {
            rmdir(voldir[i]);
            free(voldir[i]);
        }
    }

    unlink(logpath);
    return failed;
}

/*!
 * @brief Load a session's volumes again and check that nothing was built
 *
 * A second build from the same parse gives the same list, so vols_skipped,
 * which every build counts afresh, tells one.
 *
 * @returns whether the load left the volume list and the count alone
 */
static bool conf_session_keeps_list(AFPObj *obj, lv_flags_t flags)
{
    const struct vol *built = getvolumes();
    obj->vols_skipped = 99;
    return load_afp_conf_vols(obj, flags) == 0 && obj->vols_skipped == 99
           && getvolumes() == built && built != NULL && built->v_next == NULL;
}

/*!
 * @brief A session builds its volumes once, after login() has named its user,
 *        from the parse it inherits
 *
 * A list built before the login would be root's. The fixture is a session, a
 * DSI with no listening socket, whose afp.conf is gone after the parse. Later
 * a newer afp.conf names another volume.
 *
 * @returns 0 when the load before the login builds no list, the first after it
 *          builds the parse's volume, and the later ones build nothing
 */
int utest_conf_session_loads_after_login(void)
{
    AFPObj obj;
    DSI dsi = { 0 };
    struct timespec mtime[2];
    char logpath[64];
    char body[MAXPATHLEN + 64];
    char *voldir;
    char *otherdir = NULL;
    FILE *conf;
    const struct passwd *user = conf_nonroot_user();
    uid_t user_uid;
    int failed = -1;

    if (user == NULL || conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    user_uid = user->pw_uid;

    if ((voldir = conf_mkvoldir()) == NULL
            || (otherdir = conf_mkvoldir()) == NULL) {
        failed = TEST_SKIP;
        goto cleanup;
    }

    snprintf(body, sizeof(body), "[utestsession]\npath = %s\n", voldir);

    if (conf_parse_fixture(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    dsi.serversock = -1;
    obj.dsi = &dsi;
    obj.uid = 0;

    if (load_afp_conf_vols(&obj, LV_FORCE) != 0 || getvolumes() != NULL) {
        fprintf(test_stream(),
                "# utest_conf_session_loads_after_login: a session before "
                "login built a volume list\n");
        goto teardown;
    }

    obj.uid = user_uid;

    if (unlink(obj.options.configfile) != 0) {
        goto teardown;
    }

    if (load_afp_conf_vols(&obj, LV_DEFAULT) != 0
            || conf_vol_by_name("utestsession") == NULL) {
        fprintf(test_stream(),
                "# utest_conf_session_loads_after_login: the logged-in "
                "session built no volume list without its afp.conf\n");
        goto teardown;
    }

    if ((conf = fopen(obj.options.configfile, "w")) == NULL) {
        goto teardown;
    }

    fprintf(conf, "[utestother]\npath = %s\n", otherdir);
    mtime[0].tv_sec = time(NULL) + 60;
    mtime[0].tv_nsec = 0;
    mtime[1] = mtime[0];

    if (fclose(conf) != 0
            || utimensat(AT_FDCWD, obj.options.configfile, mtime, 0) != 0) {
        goto teardown;
    }

    if (!conf_session_keeps_list(&obj, LV_DEFAULT)
            || !conf_session_keeps_list(&obj, LV_FORCE)) {
        fprintf(test_stream(),
                "# utest_conf_session_loads_after_login: the session built "
                "its volumes again\n");
        goto teardown;
    }

    failed = 0;
teardown:
    obj.dsi = NULL;
    conf_teardown(&obj, NULL);
cleanup:

    if (otherdir != NULL) {
        rmdir(otherdir);
        free(otherdir);
    }

    if (voldir != NULL) {
        rmdir(voldir);
        free(voldir);
    }

    unlink(logpath);
    return failed;
}

/*!
 * @brief An unchanged afp.conf is read once, whatever its volume list
 *
 * afp.conf is a symbolic link to the fixture, whose mtime is ahead of the
 * link's own. A load whose one section names a path that does not exist
 * admits no volume; a second load of the unchanged file reads nothing, so the
 * section is not counted again; a third, after the file gains a volume, a
 * line that does not parse and a later mtime, reads it and builds nothing; a
 * fourth, the line gone and the mtime the one recorded, reads it again and
 * builds the volume.
 *
 * @returns 0 when the second load counts no section, the third reads the
 *          file and the fourth builds the volume
 */
int utest_conf_unchanged_conf_read_once(void)
{
    AFPObj obj;
    struct stat st;
    struct timespec mtime[2];
    char logpath[64];
    char linkpath[MAXPATHLEN];
    char body[MAXPATHLEN + 64];
    char *voldir;
    FILE *conf;
    long parsed;
    int failed = -1;

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    if ((voldir = conf_mkvoldir()) == NULL) {
        unlink(logpath);
        return TEST_SKIP;
    }

    if (conf_parse_fixture(&obj,
                           "[utestgone]\n"
                           "path = /nonexistent/utestgone\n",
                           logpath) != 0) {
        goto cleanup;
    }

    snprintf(linkpath, sizeof(linkpath), "%s.link", obj.options.configfile);
    mtime[0].tv_sec = 0;
    mtime[0].tv_nsec = UTIME_OMIT;
    mtime[1].tv_nsec = 0;

    /* the link's own mtime is a minute behind its target's */
    if (stat(obj.options.configfile, &st) != 0) {
        goto teardown;
    }

    mtime[1].tv_sec = st.st_mtime + 60;

    if (utimensat(AT_FDCWD, obj.options.configfile, mtime, 0) != 0
            || symlink(obj.options.configfile, linkpath) != 0) {
        goto teardown;
    }

    free(obj.options.configfile);

    if ((obj.options.configfile = strdup(linkpath)) == NULL) {
        goto teardown;
    }

    if (load_afp_conf_vols(&obj, LV_ALL) != 0 || getvolumes() != NULL
            || obj.vols_skipped != 1) {
        fprintf(test_stream(),
                "# utest_conf_unchanged_conf_read_once: the first load built "
                "a volume or skipped no section\n");
        goto teardown;
    }

    obj.vols_skipped = 0;

    if (load_afp_conf_vols(&obj, LV_ALL) != 0 || obj.vols_skipped != 0) {
        fprintf(test_stream(),
                "# utest_conf_unchanged_conf_read_once: the unchanged file "
                "was read again for an empty volume list\n");
        goto teardown;
    }

    /* the file gains a volume and a line that does not parse, and an mtime a
     * second after the recorded one */
    snprintf(body, sizeof(body), "[utestback]\npath = %s\n", voldir);

    if ((conf = fopen(obj.options.configfile, "a")) == NULL) {
        goto teardown;
    }

    if (fputs(body, conf) == EOF || (parsed = ftell(conf)) < 0
            || fputs("[utestbroken\n", conf) == EOF) {
        fclose(conf);
        goto teardown;
    }

    mtime[1].tv_sec = obj.options.volfile.mtime + 1;

    if (fclose(conf) != 0
            || utimensat(AT_FDCWD, obj.options.configfile, mtime, 0) != 0) {
        goto teardown;
    }

    obj.vols_skipped = 1;

    if (load_afp_conf_vols(&obj, LV_ALL) != 0 || getvolumes() != NULL
            || obj.vols_skipped != 0) {
        fprintf(test_stream(),
                "# utest_conf_unchanged_conf_read_once: the changed file was "
                "not read, or its broken line parsed\n");
        goto teardown;
    }

    /* the line goes, and the mtime stays the one recorded */
    if (truncate(obj.options.configfile, parsed) != 0
            || utimensat(AT_FDCWD, obj.options.configfile, mtime, 0) != 0) {
        goto teardown;
    }

    if (load_afp_conf_vols(&obj, LV_ALL) != 0
            || conf_vol_by_name("utestback") == NULL) {
        fprintf(test_stream(),
                "# utest_conf_unchanged_conf_read_once: a file that did not "
                "parse was not read again\n");
        goto teardown;
    }

    failed = 0;
teardown:
    unlink(linkpath);
    conf_teardown(&obj, NULL);
cleanup:
    rmdir(voldir);
    free(voldir);
    unlink(logpath);
    return failed;
}

/*!
 * @brief A volume a client holds is rebuilt after a read that failed, and is
 *        swept once closed after a read that dropped it
 *
 * The fixture's one volume is held open. A read that fails to parse keeps it
 * unrebuilt, and the next read of the same file rebuilds it. A read that drops
 * it from the file keeps it while it is held; once it is closed, the next read
 * of the unchanged file sweeps it.
 *
 * @returns 0 when the volume is rebuilt, kept while held and swept after the
 *          close
 */
int utest_conf_open_volume_reload(void)
{
    AFPObj obj;
    struct stat st;
    struct timespec mtime[2];
    char logpath[64];
    char body[MAXPATHLEN + 64];
    char *voldir;
    struct vol *vol;
    FILE *conf;
    int failed = -1;

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    if ((voldir = conf_mkvoldir()) == NULL) {
        unlink(logpath);
        return TEST_SKIP;
    }

    snprintf(body, sizeof(body), "[utestheld]\npath = %s\n", voldir);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    mtime[0].tv_sec = 0;
    mtime[0].tv_nsec = UTIME_OMIT;
    mtime[1].tv_nsec = 0;

    if ((vol = conf_vol_by_name("utestheld")) == NULL
            || stat(obj.options.configfile, &st) != 0) {
        goto teardown;
    }

    vol->v_flags |= AFPVOL_OPEN;

    /* a line that does not parse, and an mtime a second after the recorded
     * one */
    if ((conf = fopen(obj.options.configfile, "a")) == NULL) {
        goto teardown;
    }

    if (fputs("[utestbroken\n", conf) == EOF) {
        fclose(conf);
        goto teardown;
    }

    mtime[1].tv_sec = obj.options.volfile.mtime + 1;

    if (fclose(conf) != 0
            || utimensat(AT_FDCWD, obj.options.configfile, mtime, 0) != 0) {
        goto teardown;
    }

    if (load_afp_conf_vols(&obj, LV_ALL) != 0 || !vol->v_deleted) {
        fprintf(test_stream(),
                "# utest_conf_open_volume_reload: the broken file parsed\n");
        goto teardown;
    }

    /* the line goes, and the mtime stays the one recorded */
    if (truncate(obj.options.configfile, st.st_size) != 0
            || utimensat(AT_FDCWD, obj.options.configfile, mtime, 0) != 0) {
        goto teardown;
    }

    if (load_afp_conf_vols(&obj, LV_ALL) != 0 || vol->v_deleted) {
        fprintf(test_stream(),
                "# utest_conf_open_volume_reload: the held volume was not "
                "rebuilt after a read that failed\n");
        goto teardown;
    }

    /* the volume leaves the file, and the mtime moves on */
    mtime[1].tv_sec = obj.options.volfile.mtime + 1;

    if (truncate(obj.options.configfile,
                 st.st_size - (off_t)strlen(body)) != 0
            || utimensat(AT_FDCWD, obj.options.configfile, mtime, 0) != 0) {
        goto teardown;
    }

    if (load_afp_conf_vols(&obj, LV_ALL) != 0 || !vol->v_deleted
            || conf_vol_by_name("utestheld") != vol) {
        fprintf(test_stream(),
                "# utest_conf_open_volume_reload: the dropped volume was not "
                "kept while held\n");
        goto teardown;
    }

    vol->v_flags &= ~AFPVOL_OPEN;

    if (load_afp_conf_vols(&obj, LV_ALL) != 0
            || conf_vol_by_name("utestheld") != NULL) {
        fprintf(test_stream(),
                "# utest_conf_open_volume_reload: the dropped volume was not "
                "swept once closed\n");
        goto teardown;
    }

    failed = 0;
teardown:
    conf_teardown(&obj, NULL);
cleanup:
    rmdir(voldir);
    free(voldir);
    unlink(logpath);
    return failed;
}

/*!
 * @brief Replace the fixture's last section, with an mtime a second past the
 *        one the loader recorded
 *
 * @param[in] obj      the fixture's object
 * @param[in] prefix   the length of the file before its last section
 * @param[in] section  the new section's name
 * @param[in] path     its path
 * @param[in] name     its volume name
 * @returns 0, or -1 when the file cannot be rewritten
 */
static int conf_new_section(const AFPObj *obj, off_t prefix,
                            const char *section, const char *path,
                            const char *name)
{
    struct timespec mtime[2] = { { 0, UTIME_OMIT }, { 0, 0 } };
    FILE *conf;
    int written;
    mtime[1].tv_sec = obj->options.volfile.mtime + 1;

    if (truncate(obj->options.configfile, prefix) != 0
            || (conf = fopen(obj->options.configfile, "a")) == NULL) {
        return -1;
    }

    written = fprintf(conf, "[%s]\npath = %s\nvolume name = %s\n", section,
                      path, name);

    if (fclose(conf) != 0 || written < 0) {
        return -1;
    }

    return utimensat(AT_FDCWD, obj->options.configfile, mtime, 0);
}

/*!
 * @brief A reload keeps a volume only on the path it was built for, and
 *        builds a volume renamed on its path at the next call
 *
 * A second section that takes the volume's name on another path builds its
 * own volume. A rename on that path is skipped by the read that drops the old
 * name, and the next read of the unchanged file builds it. A section renamed
 * over the same volume name and path keeps its volume at the same read. A
 * name moved to another path while a client holds its volume waits for the
 * close, so no read lists the name twice.
 *
 * @returns 0 when each reload builds the volume the file names
 */
int utest_conf_reload_follows_sections(void)
{
    AFPObj obj;
    struct stat st;
    char logpath[64];
    char body[MAXPATHLEN + 64];
    char *voldir[2] = { NULL, NULL };
    const struct vol *vol;
    struct vol *held;
    off_t prefix;
    int named = 0;
    int failed = -1;

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    for (size_t i = 0; i < 2; i++) {
        if ((voldir[i] = conf_mkvoldir()) == NULL) {
            failed = TEST_SKIP;
            goto cleanup;
        }
    }

    snprintf(body, sizeof(body),
             "[utestold]\npath = %s\nvolume name = utestname\n", voldir[0]);

    if (conf_parse_fixture_vols(&obj, body, logpath) != 0) {
        goto cleanup;
    }

    if (stat(obj.options.configfile, &st) != 0) {
        goto teardown;
    }

    prefix = st.st_size - (off_t)strlen(body);

    /* another section takes the name, on another path */
    if (conf_new_section(&obj, prefix, "utestnew", voldir[1],
                         "utestname") != 0) {
        goto teardown;
    }

    if (load_afp_conf_vols(&obj, LV_ALL) != 0
            || (vol = conf_vol_by_name("utestname")) == NULL
            || strcmp(vol->v_path, voldir[1]) != 0) {
        fprintf(test_stream(),
                "# utest_conf_reload_follows_sections: another section kept "
                "the first one's volume\n");
        goto teardown;
    }

    /* a rename on the path: the read that drops the old name skips the new
     * one, and the next call reads the unchanged file again */
    if (conf_new_section(&obj, prefix, "utestnew", voldir[1],
                         "utestother") != 0) {
        goto teardown;
    }

    if (load_afp_conf_vols(&obj, LV_ALL) != 0
            || load_afp_conf_vols(&obj, LV_ALL) != 0
            || conf_vol_by_name("utestother") == NULL) {
        fprintf(test_stream(),
                "# utest_conf_reload_follows_sections: the renamed volume was "
                "not built at the next call\n");
        goto teardown;
    }

    /* the section is renamed over the same volume name and path */
    if (conf_new_section(&obj, prefix, "utestagain", voldir[1],
                         "utestother") != 0) {
        goto teardown;
    }

    if (load_afp_conf_vols(&obj, LV_ALL) != 0
            || (held = conf_vol_by_name("utestother")) == NULL) {
        fprintf(test_stream(),
                "# utest_conf_reload_follows_sections: a renamed section "
                "dropped its volume\n");
        goto teardown;
    }

    /* the name moves to another path while a client holds the volume */
    held->v_flags |= AFPVOL_OPEN;

    if (conf_new_section(&obj, prefix, "utestagain", voldir[0],
                         "utestother") != 0) {
        goto teardown;
    }

    if (load_afp_conf_vols(&obj, LV_ALL) == 0) {
        for (vol = getvolumes(); vol; vol = vol->v_next) {
            named += strcmp(vol->v_localname, "utestother") == 0;
        }
    }

    held->v_flags &= ~AFPVOL_OPEN;

    if (named != 1 || load_afp_conf_vols(&obj, LV_ALL) != 0
            || (vol = conf_vol_by_name("utestother")) == NULL
            || strcmp(vol->v_path, voldir[0]) != 0) {
        fprintf(test_stream(),
                "# utest_conf_reload_follows_sections: %d volumes held the "
                "name, or it did not move after the close\n", named);
        goto teardown;
    }

    failed = 0;
teardown:
    conf_teardown(&obj, NULL);
cleanup:

    for (size_t i = 0; i < 2; i++) {
        if (voldir[i]) {
            rmdir(voldir[i]);
            free(voldir[i]);
        }
    }

    unlink(logpath);
    return failed;
}

/* Parse ini_body without the single-user flag as user pw, in a forked child,
 * and report whether both state file paths were under state (expect_under
 * = 1) or neither was (expect_under = 0). The parent writes the conf file,
 * readable by pw's group, and resolves it, since the child cannot write the
 * build directory and inherits the cwd only by permission. The verdict comes
 * back through a pipe rather than the exit status, which a wrapper such as
 * valgrind's --error-exitcode rewrites. 0 when the child saw what was
 * expected, 1 when the child cannot reach the conf file or state at all (a
 * build tree under a directory closed to other users, as on the VM runners),
 * -1 when it saw the wrong paths. */
static int conf_paths_as_user(const struct passwd *pw, const char *ini_body,
                              const char *logpath, const char *state,
                              int expect_under)
{
    char ini[8192];
    char abspath[MAXPATHLEN + 1];
    char *conf;
    char verdict = '?';
    int pipefd[2];
    pid_t pid;
    int status;
    struct stat st;
    int inilen = snprintf(ini, sizeof(ini),
                          "[Global]\n"
                          "log level = default:note\n"
                          "log file = %s\n"
                          "%s",
                          logpath, ini_body);

    if (inilen < 0 || (size_t)inilen >= sizeof(ini)) {
        return -1;
    }

    if ((conf = conf_write_tmp(ini)) == NULL) {
        return -1;
    }

    if (chown(conf, 0, pw->pw_gid) != 0 || chmod(conf, 0640) != 0
            || realpath(conf, abspath) == NULL || pipe(pipefd) != 0) {
        unlink(conf);
        free(conf);
        return -1;
    }

    pid = fork();

    if (pid == 0) {
        AFPObj obj;
        int under;
        /* The child uses abspath; the parent keeps its copy for unlink. */
        free(conf);
        close(pipefd[0]);

        if (setgid(pw->pw_gid) != 0 || setuid(pw->pw_uid) != 0) {
            verdict = 'u';
        } else if (access(abspath, R_OK) != 0 || lstat(state, &st) != 0) {
            verdict = 'r';
        } else {
            memset(&obj, 0, sizeof(obj));
            obj.cmdlineconfigfile = abspath;
            obj.uid = pw->pw_uid;

            if (afp_config_parse(&obj, NULL) != 0) {
                verdict = 'p';
            } else {
                under = obj.options.sigconffile != NULL
                        && obj.options.uuidconf != NULL
                        && strstr(obj.options.sigconffile, state) != NULL
                        && strstr(obj.options.uuidconf, state) != NULL;

                if (!expect_under) {
                    under = obj.options.sigconffile == NULL
                            || obj.options.uuidconf == NULL
                            || strstr(obj.options.sigconffile, state) != NULL
                            || strstr(obj.options.uuidconf, state) != NULL;
                    verdict = under ? 'n' : 'y';
                } else {
                    verdict = under ? 'y' : 'n';
                }
            }

            afp_config_free(&obj);
        }

        if (write(pipefd[1], &verdict, 1) != 1) {
            _exit(1);
        }

        _exit(0);
    }

    close(pipefd[1]);

    if (pid < 0 || read(pipefd[0], &verdict, 1) != 1) {
        verdict = '?';
    }

    close(pipefd[0]);

    if (pid > 0) {
        waitpid(pid, &status, 0);
    }

    unlink(conf);
    free(conf);

    if (verdict == 'r') {
        return 1;
    }

    if (verdict != 'y') {
        fprintf(test_stream(),
                "# conf_paths_as_user(%s, expect_under=%d): child verdict '%c'\n",
                pw->pw_name, expect_under, verdict);
        return -1;
    }

    return 0;
}

/* utest_conf_singleuser_state_paths: with the single-user flag the signature
 * and volume uuid files live in the [Global] vol dbpath directory, which the
 * parse names without the trailing slash and makes mode 0700, whether it
 * creates it or finds it wider; a vol dbpath with a variable, or none, fails
 * the parse, so the system state directory is never the fallback. Without
 * the flag the paths move only for a non-root user's owner-only directory:
 * the root service keeps the built-in paths for its own, root's tools take a
 * user's, and a user's tool takes its own and no other. */
int utest_conf_singleuser_state_paths(void)
{
    AFPObj obj;
    char logpath[64];
    char body[MAXPATHLEN + 64];
    char body_var[MAXPATHLEN + 64];
    char state[MAXPATHLEN + 16];
    char want[MAXPATHLEN + 32];
    char *voldir;
    const struct passwd *nobody;
    struct stat st;
    int failed = -1;

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    if ((voldir = conf_mkvoldir()) == NULL) {
        unlink(logpath);
        return TEST_SKIP;
    }

    snprintf(state, sizeof(state), "%s/state", voldir);
    snprintf(body, sizeof(body), "vol dbpath = %s/\n", state);
    snprintf(body_var, sizeof(body_var), "vol dbpath = %s/$u\n", state);

    /* a directory the user made wider than owner-only, which the server must
     * tighten rather than leave its files readable to the group. On a mount
     * that squashes root the directory is not ours once made and the parse
     * rightly refuses it, so there the parse creates it instead. */
    if (mkdir(state, 0750) != 0) {
        rmdir(voldir);
        free(voldir);
        unlink(logpath);
        return TEST_SKIP;
    }

    if (lstat(state, &st) == 0 && st.st_uid != getuid()) {
        rmdir(state);
    }

    if (conf_parse_fixture_flags(&obj, body, logpath, OPTION_SINGLEUSER) != 0) {
        setuplog("default:note", "/dev/stderr", true);
        afp_config_free(&obj);
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: the parse with a vol dbpath failed\n");
        goto cleanup;
    }

    snprintf(want, sizeof(want), "%s/afp_signature.conf", state);

    if (obj.options.sigconffile == NULL
            || strcmp(obj.options.sigconffile, want) != 0) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: sigconffile '%s', want '%s'\n",
                obj.options.sigconffile ? obj.options.sigconffile : "(null)", want);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    snprintf(want, sizeof(want), "%s/afp_voluuid.conf", state);

    if (obj.options.uuidconf == NULL || strcmp(obj.options.uuidconf, want) != 0) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: uuidconf '%s', want '%s'\n",
                obj.options.uuidconf ? obj.options.uuidconf : "(null)", want);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);

    if (lstat(state, &st) != 0 || !S_ISDIR(st.st_mode)
            || (st.st_mode & 0777) != 0700) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: %s was not made mode 0700\n",
                state);
        goto cleanup;
    }

    conf_log_truncate(logpath);

    if (conf_parse_fixture_flags(&obj, "", logpath, OPTION_SINGLEUSER) == 0) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: a single-user parse without vol dbpath succeeded\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    setuplog("default:note", "/dev/stderr", true);
    /* the refused parse leaves the options it read before refusing */
    afp_config_free(&obj);

    if (conf_log_contains(logpath, "requires a [Global] 'vol dbpath'") != 1) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: the vol dbpath refusal is not in the log\n");
        goto cleanup;
    }

    /* a variable cannot expand at parse time: refused, and no literal
     * directory is created for it */
    conf_log_truncate(logpath);

    if (conf_parse_fixture_flags(&obj, body_var, logpath, OPTION_SINGLEUSER) == 0) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: a vol dbpath with a variable was accepted\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    setuplog("default:note", "/dev/stderr", true);
    afp_config_free(&obj);
    snprintf(want, sizeof(want), "%s/$u", state);

    if (conf_log_contains(logpath, "must not use variables") != 1
            || lstat(want, &st) == 0) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: a vol dbpath with a variable was not refused as such\n");
        rmdir(want);
        goto cleanup;
    }

    /* The unflagged rule keys on the real uid, which only root can change
     * below; without root the root-service case would read as a user's tool. */
    if (getuid() != 0) {
        failed = 0;
        goto cleanup;
    }

    if (conf_parse_fixture_flags(&obj, body, logpath, 0) != 0) {
        setuplog("default:note", "/dev/stderr", true);
        afp_config_free(&obj);
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: the root-service parse failed\n");
        goto cleanup;
    }

    /* a root service keeps the built-in paths for a directory of root's own.
     * On a mount that squashes root the directory the parse created belongs
     * to the squashed uid, a non-root user's owner-only directory, and the
     * paths follow it as the rule says. */
    if (obj.options.sigconffile == NULL || obj.options.uuidconf == NULL
            || (lstat(state, &st) == 0 && st.st_uid == 0)
            != (strstr(obj.options.sigconffile, state) == NULL
                && strstr(obj.options.uuidconf, state) == NULL)) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: the root service's paths do not match the owner of %s\n",
                state);
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);
    /* the serving user's own tools: no flag, a real uid that is not 0. With
     * the directory theirs the paths follow it; with it root's they stay.
     * mkdtemp made voldir 0700: the child's group gets search permission on
     * it, and in the second case on state too, so that ownership is what
     * decides, not access. A tree root cannot hand over (a mount that squashes
     * root) or that the child cannot reach (a build directory under a home
     * closed to other users) cannot host these two cases, which say so. */
    nobody = getpwnam("nobody");

    if (nobody == NULL) {
        failed = 0;
        goto cleanup;
    }

    if (chown(voldir, 0, nobody->pw_gid) != 0 || chmod(voldir, 0750) != 0
            || chown(state, nobody->pw_uid, nobody->pw_gid) != 0) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: cannot hand the fixture to %s (%s), the unflagged-tool cases were not run\n",
                nobody->pw_name, strerror(errno));
        failed = 0;
        goto cleanup;
    }

    /* root's tools on a user's owner-only state use that user's files */
    if (conf_parse_fixture_flags(&obj, body, logpath, 0) != 0) {
        setuplog("default:note", "/dev/stderr", true);
        afp_config_free(&obj);
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: the root parse on a user's vol dbpath failed\n");
        goto cleanup;
    }

    if (obj.options.sigconffile == NULL
            || strstr(obj.options.sigconffile, state) == NULL
            || obj.options.uuidconf == NULL
            || strstr(obj.options.uuidconf, state) == NULL) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: a root-run tool did not take the paths under the user's owner-only vol dbpath\n");
        conf_teardown(&obj, NULL);
        goto cleanup;
    }

    conf_teardown(&obj, NULL);

    switch (conf_paths_as_user(nobody, body, logpath, state, 1)) {
    case 1:
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: %s cannot reach the build directory, the unflagged-tool cases were not run\n",
                nobody->pw_name);
        failed = 0;
        goto cleanup;

    case 0:
        break;

    default:
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: a user's tool did not take the paths under its own vol dbpath\n");
        goto cleanup;
    }

    /* the user's own directory, but not owner-only: the built-in paths stay */
    if (chmod(state, 0750) != 0
            || conf_paths_as_user(nobody, body, logpath, state, 0) != 0) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: a user's tool took the paths under a vol dbpath that is not owner-only\n");
        goto cleanup;
    }

    if (chown(state, 0, nobody->pw_gid) != 0 || chmod(state, 0750) != 0
            || conf_paths_as_user(nobody, body, logpath, state, 0) != 0) {
        fprintf(test_stream(),
                "# utest_conf_singleuser_state_paths: a user's tool moved its state files under a vol dbpath it does not own\n");
        goto cleanup;
    }

    failed = 0;
cleanup:
    rmdir(state);
    rmdir(voldir);
    free(voldir);
    unlink(logpath);
    return failed;
}

/*!
 * @brief Whether a TCP socket binds to the IPv4 address ip on this host
 *
 * @returns 1 when it binds, else 0
 */
static int conf_binds(const char *ip)
{
    struct sockaddr_in addr = { .sin_family = AF_INET };
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    int bound;

    if (fd == -1) {
        return 0;
    }

    bound = inet_pton(AF_INET, ip, &addr.sin_addr) == 1
            && bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0;
    close(fd);
    return bound;
}

/*!
 * @brief An afp listen address that cannot start leaves the others listening
 *        and adds no wildcard listener
 *
 * @returns 0, 1 when the listener set is wrong, -1 when the setup failed,
 *          TEST_SKIP when the host cannot bind 127.0.0.1, can bind
 *          192.0.2.1 or 192.0.2.2, or cannot make the log
 */
int utest_conf_listen_skips_failed_address(void)
{
    static const char body[] =
        "afp listen = 192.0.2.1, 127.0.0.1, 192.0.2.2\n"
        "afp port = 0\n"
        "signature = utest\n"
        "uam list = uams_none.so\n";
    AFPObj obj;
    AFPObj asp = { 0 };
    struct sockaddr_storage ss = { 0 };
    socklen_t sslen = sizeof(ss);
    char logpath[64];
    int listeners = 0;
    int loopback = 0;
    int failed = 1;

    /* the loopback address, and two documentation addresses no host has */
    if (!conf_binds("127.0.0.1") || conf_binds("192.0.2.1")
            || conf_binds("192.0.2.2")) {
        return TEST_SKIP;
    }

    if (conf_mklog(logpath, sizeof(logpath)) != 0) {
        return TEST_SKIP;
    }

    if (conf_parse_fixture(&obj, body, logpath) != 0) {
        unlink(logpath);
        return -1;
    }

    if (configinit(&obj, &asp) == 0) {
        for (const DSI *dsi = obj.dsi; dsi; dsi = dsi->next) {
            listeners++;
        }

        loopback = obj.dsi
                   && getsockname(obj.dsi->serversock, (struct sockaddr *)&ss,
                                  &sslen) == 0
                   && ss.ss_family == AF_INET
                   && ((struct sockaddr_in *)&ss)->sin_addr.s_addr
                   == htonl(INADDR_LOOPBACK);
    }

    if (listeners == 1 && loopback) {
        failed = 0;
    } else {
        fprintf(test_stream(),
                "# utest_conf_listen_skips_failed_address: %d listeners, "
                "the first %s\n",
                listeners, loopback ? "on 127.0.0.1" : "elsewhere");
    }

    configfree(&obj, NULL);
    conf_teardown(&obj, logpath);
    return failed;
}

/* An unterminated line without a separator must not borrow a signature left
 * in the fgets buffer by the previous, longer line. The parser should append
 * a new signature for the current host instead. */
int utest_signature_rejects_stale_line_bytes(void)
{
    static const char contents[] =
        "otherxx\t00112233445566778899AABBCCDDEEFF\n"
        "target";
    struct afp_options options = { 0 };
    char *path = conf_write_tmp(contents);
    char *got;
    int failed = 1;

    if (path == NULL) {
        return -1;
    }

    options.hostname = "target";
    options.signatureopt = "";
    options.sigconffile = path;
    set_signature(&options);
    got = conf_slurp(path);

    if (got != NULL && strncmp(got, contents, sizeof(contents) - 1) == 0
            && strncmp(got + sizeof(contents) - 1, "\n\"target\"\t",
                       sizeof("\n\"target\"\t") - 1) == 0) {
        failed = 0;
    } else {
        fprintf(test_stream(),
                "# signature: malformed target line reused prior buffer bytes\n");
    }

    free(got);
    unlink(path);
    free(path);
    return failed;
}

/* fgets fills the buffer before seeing the newline. A missing separator (or
 * closing quote) must not advance past buf, and a later valid line must still
 * supply the signature. */
int utest_signature_skips_full_buffer_lines(void)
{
    static const char valid_plain[] =
        "target \t\n"
        "target\t00112233445566778899AABBCCDDEEFF\n";
    static const char valid_quoted[] =
        "target \t\n"
        "\"target\"\t00112233445566778899AABBCCDDEEFF\n";
    static const unsigned char expected[16] = {
        0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
        0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
    };
    char contents[1024 + sizeof(valid_quoted)];

    for (int quoted = 0; quoted < 2; quoted++) {
        struct afp_options options = { 0 };
        const char *valid = quoted ? valid_quoted : valid_plain;
        size_t valid_size = quoted ? sizeof(valid_quoted) : sizeof(valid_plain);
        char *path;
        struct stat st;
        int failed;
        memset(contents, 'A', 1023);

        if (quoted) {
            contents[0] = '"';
        }

        contents[1023] = '\n';
        memcpy(contents + 1024, valid, valid_size);
        path = conf_write_tmp(contents);

        if (path == NULL) {
            return -1;
        }

        options.hostname = "target";
        options.signatureopt = "";
        options.sigconffile = path;
        set_signature(&options);
        failed = memcmp(options.signature, expected, sizeof(expected)) != 0
                 || stat(path, &st) != 0
                 || st.st_size != (off_t)strlen(contents);

        if (failed) {
            fprintf(test_stream(),
                    "# signature: full-buffer %s line hid a later valid signature\n",
                    quoted ? "quoted" : "plain");
        }

        unlink(path);
        free(path);

        if (failed) {
            return 1;
        }
    }

    return 0;
}
