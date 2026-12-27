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
 * @brief FPSpotlightRPC tests of the paged cnid Spotlight search
 *
 * The test volume needs `spotlight = yes`.
 *
 * Determinism invariants:
 *
 *   1. An unscoped search matches names across the entire CNID
 *      database. The Spotlight DSL filename predicate is
 *      filename-only, so the per-test sub-directory does NOT partition
 *      results by CNID. To avoid collisions with pre-existing files
 *      anywhere on the volume, both fixtures use deliberately long,
 *      test-unique prefixes (`paginate530-f-` / `paginate531-p-`).
 *
 *   2. The test corpus must NOT be mutated by another AFP client
 *      during the test: the deterministic raw-count assertion
 *      (`got == 50` / `got == 250`) relies on a static corpus.
 *
 *   3. T_AFP32 corresponds to `Conn->afp_version >= 5` (netatalk's
 *      internal index for AFP 3.2+). The Spotlight RPC subprotocol was
 *      introduced in AFP 3.2; lower versions return AFPERR_NOOP from
 *      FPSpotlightOpen, which the fixture treats as test_nottested().
 */
#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/param.h>

#include "afpcmd.h"
#include "afphelper.h"
#include "testhelper.h"

#define PAG_CORPUS_SMALL    50
#define PAG_CORPUS_PAGED   250

/*
 * Long, test-unique filename prefixes. These are NOT directory names
 * (the DSL is filename-only); they are filename-prefix tokens chosen
 * to be unlikely to collide with anything on a typical AFP volume,
 * including AppleDouble shadows (`._foo`), Network Trash Folder
 * cruft, hidden config files, etc.
 */
#define PAG_PREFIX_530      "paginate530-f-"
#define PAG_PREFIX_531      "paginate531-p-"

#define PAG_DIR_SMALL  "pagtest_small"
#define PAG_DIR_PAGED  "pagtest_paged"

/* Phrase/OR fixture; the phrase632- prefix keeps the unscoped name search
 * collision-free (see the paginate fixtures above). */
#define PHRASE_DIR     "pagtest_phrase"

/* Scope fixture: identically named files in two sibling directories;
 * a query scoped to one directory must not return the other's file. */
#define SCOPE_DIR      "pagtest_scope"
#define SCOPE_SUB_IN   "scope633-inside"
#define SCOPE_SUB_OUT  "scope633-outside"
/* u + combining diaeresis: the decomposed form macOS sends on the wire.
 * The literal is split so the hex escape cannot absorb "ber" as digits. */
#define SCOPE_SUB_UML  "scope633-u\xCC\x88" "ber"
#define SCOPE_FILE     "scope633-file.txt"

/*!
 * @brief Create a directory and return its DID
 *
 * Convention reminder: in the testsuite, FPCreate* / FPOpen* helpers
 * return the new DID (NETWORK byte order, treated as `int`) on
 * success and 0 on failure — they do NOT return AFP error codes.
 *
 * AFPCreateDir extracts the new DID from dsi->commands with a straight
 * memcpy (no byte swap). The returned value is therefore the
 * on-the-wire NETWORK-byte-order CNID stored as int. It must be
 * passed straight back to FPCreateFile()/FPOpenDir() without an
 * ntohl() — those helpers will memcpy it onto the next request's
 * wire as-is. Applying ntohl() here would silently corrupt the DID.
 *
 * @returns the network-byte-order new DID on success, 0 on error
 */
static int pag_create_dir_get_did(uint16_t vol, uint32_t parent_did,
                                  char *name)
{
    return FPCreateDir(Conn, vol, parent_did, name);
}

static void pag_log_ret(const char *testname, const char *op,
                        unsigned int ret)
{
    if (!Quiet) {
        fprintf(stdout, "\tFAILED: %s: %s returned %" PRIu32
                " (%s), raw=0x%08x\n",
                testname, op, ntohl(ret), afp_error(ret), ret);
    }
}

static int pag_spotlight_open(uint16_t vol, const char *testname)
{
    unsigned int ret = FPSpotlightOpen(Conn, vol, NULL, 0);

    if (ret == AFP_OK) {
        return 1;
    }

    if (!Quiet) {
        fprintf(stdout, "\t%s: %s: FPSpotlightOpen returned %" PRIu32
                " (%s), raw=0x%08x\n",
                ret == htonl(AFPERR_NOOP) ? "NOT TESTED" : "FAILED",
                testname, ntohl(ret), afp_error(ret), ret);
    }

    if (ret == htonl(AFPERR_NOOP)) {
        test_nottested();
    } else {
        test_failed();
    }

    return 0;
}

static void pag_log_create_dir_failure(const char *testname,
                                       const char *dirname)
{
    if (!Quiet) {
        unsigned int ret = Conn->dsi.header.dsi_code;
        fprintf(stdout, "\tNOT TESTED: %s: FPCreateDir(\"%s\") returned "
                        "no DID; dsi_code=%" PRIu32 " (%s), raw=0x%08x\n",
                testname, dirname, ntohl(ret), afp_error(ret), ret);
    }
}

static void pag_log_create_file_failure(const char *testname,
                                        const char *filename,
                                        unsigned int ret)
{
    if (!Quiet) {
        fprintf(stdout, "\tNOT TESTED: %s: FPCreateFile(\"%s\") returned "
                        "%" PRIu32 " (%s), raw=0x%08x\n",
                testname, filename, ntohl(ret), afp_error(ret), ret);
    }
}

STATIC void test547()
{
    const char *testname = "test547";
    uint16_t vol = VolID;
    unsigned int ret;
    int got = 0;
    int dir_id;
    char fn[64];
    ENTER_TEST

    if (Conn->afp_version < 32) {
        test_skipped(T_AFP32);
        goto test_exit;
    }

    /* FPSpotlightOpen returns AFPERR_NOOP if `spotlight = no` in
     * afp.conf, or AFP_OK on success. We do not need the populated
     * vol_path, so pass NULL/0 to skip the optional path-extract. */
    if (!pag_spotlight_open(vol, testname)) {
        goto test_exit;
    }

    /* Pre-test scrub: blow away any stale subdirectory from a prior run. */
    delete_directory_tree(Conn, vol, DIRDID_ROOT, PAG_DIR_SMALL);
    dir_id = pag_create_dir_get_did(vol, DIRDID_ROOT, PAG_DIR_SMALL);

    /* dir_id is a network-byte-order CNID stored as int; on x86/arm64
     * the high byte may sign-bit-set. Check for the failure sentinel
     * exactly, NOT `<= 0`. */
    if (dir_id == 0) {
        pag_log_create_dir_failure(testname, PAG_DIR_SMALL);
        test_nottested();
        goto cleanup;
    }

    for (int i = 0; i < PAG_CORPUS_SMALL; i++) {
        snprintf(fn, sizeof(fn), PAG_PREFIX_530 "%05d.txt", i);
        ret = FPCreateFile(Conn, vol, 0, dir_id, fn);

        if (ret != AFP_OK) {
            pag_log_create_file_failure(testname, fn, ret);
            test_nottested();
            goto cleanup;
        }
    }

    /* Use the long, test-unique prefix so the unscoped prefix search
     * across the volume cannot pick up unrelated files. */
    ret = FPSpotlightOpenQuery(Conn, vol,
                               "kMDItemFSName==\"" PAG_PREFIX_530 "*\"cd",
                               0x1234);

    if (ret != AFP_OK) {
        pag_log_ret(testname, "FPSpotlightOpenQuery", ret);
        test_failed();
        goto cleanup;
    }

    ret = FPSpotlightDrainResults(Conn, vol, 0x1234, &got);

    if (ret != AFP_OK) {
        pag_log_ret(testname, "FPSpotlightDrainResults", ret);
        test_failed();
        goto close_query;
    }

    if (got != PAG_CORPUS_SMALL) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test547 expected %d, got %d "
                    "(possible volume contamination — check for "
                    "stray '" PAG_PREFIX_530 "*' filenames)\n",
                    PAG_CORPUS_SMALL, got);
        }

        test_failed();
    }

close_query:
    FPSpotlightCloseQuery(Conn, vol, 0x1234);
cleanup:
    delete_directory_tree(Conn, vol, DIRDID_ROOT, PAG_DIR_SMALL);
test_exit:
    exit_test("FPSpotlightRPC:test547: small-corpus search (50 files)");
}

STATIC void test548()
{
    const char *testname = "test548";
    uint16_t vol = VolID;
    unsigned int ret;
    int got = 0;
    int dir_id;
    char fn[64];
    ENTER_TEST

    if (Conn->afp_version < 32) {
        test_skipped(T_AFP32);
        goto test_exit;
    }

    if (!pag_spotlight_open(vol, testname)) {
        goto test_exit;
    }

    delete_directory_tree(Conn, vol, DIRDID_ROOT, PAG_DIR_PAGED);
    dir_id = pag_create_dir_get_did(vol, DIRDID_ROOT, PAG_DIR_PAGED);

    /* See test547: dir_id is a network-byte-order CNID stored as int. */
    if (dir_id == 0) {
        pag_log_create_dir_failure(testname, PAG_DIR_PAGED);
        test_nottested();
        goto cleanup;
    }

    for (int i = 0; i < PAG_CORPUS_PAGED; i++) {
        snprintf(fn, sizeof(fn), PAG_PREFIX_531 "%05d.txt", i);
        ret = FPCreateFile(Conn, vol, 0, dir_id, fn);

        if (ret != AFP_OK) {
            pag_log_create_file_failure(testname, fn, ret);
            test_nottested();
            goto cleanup;
        }
    }

    ret = FPSpotlightOpenQuery(Conn, vol,
                               "kMDItemFSName==\"" PAG_PREFIX_531 "*\"cd",
                               0x1235);

    if (ret != AFP_OK) {
        pag_log_ret(testname, "FPSpotlightOpenQuery", ret);
        test_failed();
        goto cleanup;
    }

    ret = FPSpotlightDrainResults(Conn, vol, 0x1235, &got);

    if (ret != AFP_OK) {
        pag_log_ret(testname, "FPSpotlightDrainResults", ret);
        test_failed();
        goto close_query;
    }

    if (got != PAG_CORPUS_PAGED) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test548 expected %d, got %d "
                    "(possible volume contamination — check for "
                    "stray '" PAG_PREFIX_531 "*' filenames)\n",
                    PAG_CORPUS_PAGED, got);
        }

        test_failed();
    }

close_query:
    FPSpotlightCloseQuery(Conn, vol, 0x1235);
cleanup:
    delete_directory_tree(Conn, vol, DIRDID_ROOT, PAG_DIR_PAGED);
test_exit:
    exit_test("FPSpotlightRPC:test548: paged search (250 files)");
}

STATIC void test560()
{
    const char *testname = "test560";
    uint16_t vol = VolID;
    unsigned int ret;
    ENTER_TEST

    if (Conn->afp_version < 32) {
        test_skipped(T_AFP32);
        goto test_exit;
    }

    if (!pag_spotlight_open(vol, testname)) {
        goto test_exit;
    }

    /*
     * This is a valid fetchPropertiesForContext: RPC with a tampered TOC
     * tag: the tag says there are zero complex-object entries, while the
     * physical entries are still present in the payload. The old parser
     * ignores the declared TOC count and executes the RPC; the bounded
     * parser rejects the first complex index before dereferencing it.
     */
    ret = FPSpotlightFetchPropertiesWithShrunkTOC(Conn, vol);

    if (ret != htonl(AFPERR_MISC)) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: undeclared TOC entry payload "
                            "returned %" PRIu32
                            " (%s), expected AFPERR_MISC\n",
                    ntohl(ret), afp_error(ret));
        }

        test_failed();
        goto test_exit;
    }

    ret = FPSpotlightOpen(Conn, vol, NULL, 0);

    if (ret != AFP_OK) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: undeclared TOC entry payload "
                            "left Spotlight RPC unusable: "
                            "FPSpotlightOpen returned %" PRIu32
                            " (%s), raw=0x%08x\n",
                    ntohl(ret), afp_error(ret), ret);
        }

        test_failed();
    }

test_exit:
    exit_test("FPSpotlightRPC:test560: reject undeclared TOC entry payload");
}

STATIC void test561()
{
    const char *testname = "test561";
    uint16_t vol = VolID;
    unsigned int ret;
    ENTER_TEST

    if (Conn->afp_version < 32) {
        test_skipped(T_AFP32);
        goto test_exit;
    }

    if (!pag_spotlight_open(vol, testname)) {
        goto test_exit;
    }

    ret = FPSpotlightRPCWithLargeInt64Count(Conn, vol);

    if (ret != htonl(AFPERR_MISC)) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: oversized INT64 count returned "
                            "%" PRIu32 " (%s), expected AFPERR_MISC\n",
                    ntohl(ret), afp_error(ret));
        }

        test_failed();
        goto test_exit;
    }

    ret = FPSpotlightOpen(Conn, vol, NULL, 0);

    if (ret != AFP_OK) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: oversized INT64 count left "
                            "Spotlight RPC unusable: "
                            "FPSpotlightOpen returned %" PRIu32
                            " (%s), raw=0x%08x\n",
                    ntohl(ret), afp_error(ret), ret);
        }

        test_failed();
    }

test_exit:
    exit_test("FPSpotlightRPC:test561: reject oversized INT64 count");
}

STATIC void test562()
{
    const char *testname = "test562";
    uint16_t vol = VolID;
    unsigned int ret;
    ENTER_TEST

    if (Conn->afp_version < 32) {
        test_skipped(T_AFP32);
        goto test_exit;
    }

    if (!pag_spotlight_open(vol, testname)) {
        goto test_exit;
    }

    ret = FPSpotlightFetchPropertiesWithLargeTOCIndex(Conn, vol);

    if (ret != htonl(AFPERR_MISC)) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: out-of-range TOC index returned "
                            "%" PRIu32 " (%s), expected AFPERR_MISC\n",
                    ntohl(ret), afp_error(ret));
        }

        test_failed();
        goto test_exit;
    }

    ret = FPSpotlightOpen(Conn, vol, NULL, 0);

    if (ret != AFP_OK) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: out-of-range TOC index left "
                            "Spotlight RPC unusable: "
                            "FPSpotlightOpen returned %" PRIu32
                            " (%s), raw=0x%08x\n",
                    ntohl(ret), afp_error(ret), ret);
        }

        test_failed();
    }

test_exit:
    exit_test("FPSpotlightRPC:test562: reject out-of-range TOC index");
}

STATIC void test563()
{
    unsigned int ret;
    ENTER_TEST
    ret = FPSpotlightPackFilemetaOverflowProbe();

    if (ret != AFP_OK) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: oversized filemeta pack probe "
                            "returned %" PRIu32 " (%s), raw=0x%08x\n",
                    ntohl(ret), afp_error(ret), ret);
        }

        test_failed();
    }

    exit_test("FPSpotlightRPC:test563: reject oversized filemeta pack");
}

STATIC void test565()
{
    const char *testname = "test565";
    uint16_t vol = VolID;
    unsigned int ret;
    uint64_t rpc_result = 0;
    ENTER_TEST

    if (Conn->afp_version < 32) {
        test_skipped(T_AFP32);
        goto test_exit;
    }

    if (!pag_spotlight_open(vol, testname)) {
        goto test_exit;
    }

    ret = FPSpotlightOpenQueryWithBoolItemArray(
              Conn, vol, "kMDItemFSName == \"*\"wc", 0x565, &rpc_result);

    if (ret != AFP_OK) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: boolean query item transport returned "
                            "%" PRIu32 " (%s), expected AFP_OK\n",
                    ntohl(ret), afp_error(ret));
        }

        test_failed();
        goto test_exit;
    }

    if (rpc_result != UINT64_MAX) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: boolean query item RPC result was "
                            "0x%016" PRIx64 ", expected UINT64_MAX\n",
                    rpc_result);
        }

        test_failed();
        goto test_exit;
    }

    ret = FPSpotlightOpen(Conn, vol, NULL, 0);

    if (ret != AFP_OK) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: boolean query item left "
                            "Spotlight RPC unusable: FPSpotlightOpen returned "
                            "%" PRIu32 " (%s), raw=0x%08x\n",
                    ntohl(ret), afp_error(ret), ret);
        }

        test_failed();
    }

test_exit:
    exit_test("FPSpotlightRPC:test565: reject non-CNID query item");
}

/*!
 * @brief Run one Spotlight query and return the drained result count
 *
 * @returns 1 on success (count in *got), 0 after recording the
 *          failure
 */
static int phrase_query_count(const char *testname, uint16_t vol,
                              const char *query, const char *scope,
                              uint32_t ctx, int *got)
{
    unsigned int ret;
    *got = 0;
    ret = scope != NULL
          ? FPSpotlightOpenQueryScoped(Conn, vol, query, scope, ctx)
          : FPSpotlightOpenQuery(Conn, vol, query, ctx);

    if (ret != AFP_OK) {
        pag_log_ret(testname, "FPSpotlightOpenQuery", ret);
        test_failed();
        return 0;
    }

    ret = FPSpotlightDrainResults(Conn, vol, ctx, got);
    FPSpotlightCloseQuery(Conn, vol, ctx);

    if (ret != AFP_OK) {
        pag_log_ret(testname, "FPSpotlightDrainResults", ret);
        test_failed();
        return 0;
    }

    return 1;
}

STATIC void test632()
{
    const char *testname = "test632";
    uint16_t vol = VolID;
    unsigned int ret;
    int got = 0;
    int dir_id;
    /* FPCreateFile takes a mutable name pointer */
    static char *const phrase_files[] = {
        "phrase632-alpha beta.txt",
        "phrase632-beta alpha.txt",
        "phrase632-alpha phrase632-beta.txt",
    };
    static const struct {
        const char *label;
        const char *query;
        int expect;
    } phrase_cases[] = {
        /* a prefix with a space in the value: file A only */
        {
            "plain-space term",
            "kMDItemFSName==\"phrase632-alpha beta*\"cd", 1
        },
        /* Finder exact-phrase syntax: escaped quotes in the value */
        {
            "quoted phrase",
            "kMDItemFSName==\"\\\"phrase632-alpha beta\\\"*\"cd", 1
        },
        /* one predicate per word: alpha matches A and AB, beta matches B */
        {
            "per-word OR",
            "kMDItemFSName==\"phrase632-alpha*\"cd"
            "||kMDItemFSName==\"phrase632-beta*\"cd", 3
        },
        /* the universal unscoped multi-word form; the
         * kMDItemTextContent predicates must be ignored */
        {
            "universal OR",
            "*==\"phrase632-alpha*\"cdw"
            "||kMDItemTextContent==\"phrase632-alpha*\"cdw"
            "||*==\"phrase632-beta*\"cdw"
            "||kMDItemTextContent==\"phrase632-beta*\"cdw", 3
        },
        /* a supported key inside another predicate's value must not
         * bind that occurrence to a later predicate's value */
        {
            "key inside a value",
            "kMDItemDisplayName==\"*kMDItemFSName*\"cd"
            "||kMDItemTextContent==\"phrase632-alpha*\"cd", 0
        },
        /* a value under the minimum length matches no name, and the
         * predicates that follow are still read */
        {
            "short term alone",
            "kMDItemFSName==\"ab*\"cd", 0
        },
        {
            "short term then valid",
            "kMDItemFSName==\"ab*\"cd"
            "||kMDItemFSName==\"phrase632-alpha*\"cd", 2
        },
    };
    ENTER_TEST

    if (Conn->afp_version < 32) {
        test_skipped(T_AFP32);
        goto test_exit;
    }

    if (!pag_spotlight_open(vol, testname)) {
        goto test_exit;
    }

    delete_directory_tree(Conn, vol, DIRDID_ROOT, PHRASE_DIR);
    dir_id = pag_create_dir_get_did(vol, DIRDID_ROOT, PHRASE_DIR);

    /* See test547: dir_id is a network-byte-order CNID stored as int. */
    if (dir_id == 0) {
        pag_log_create_dir_failure(testname, PHRASE_DIR);
        test_nottested();
        goto cleanup;
    }

    for (size_t i = 0; i < sizeof(phrase_files) / sizeof(phrase_files[0]);
            i++) {
        ret = FPCreateFile(Conn, vol, 0, dir_id, phrase_files[i]);

        if (ret != AFP_OK) {
            pag_log_create_file_failure(testname, phrase_files[i], ret);
            test_nottested();
            goto cleanup;
        }
    }

    for (size_t i = 0; i < sizeof(phrase_cases) / sizeof(phrase_cases[0]);
            i++) {
        if (!phrase_query_count(testname, vol, phrase_cases[i].query,
                                NULL, 0x1236 + (uint32_t)i, &got)) {
            goto cleanup;
        }

        if (got != phrase_cases[i].expect) {
            if (!Quiet) {
                fprintf(stdout,
                        "\tFAILED: test632 %s expected %d, got %d\n",
                        phrase_cases[i].label, phrase_cases[i].expect, got);
            }

            test_failed();
            goto cleanup;
        }
    }

cleanup:
    delete_directory_tree(Conn, vol, DIRDID_ROOT, PHRASE_DIR);
test_exit:
    exit_test("FPSpotlightRPC:test632: quoted-phrase and per-word OR "
              "filename search");
}

STATIC void test633()
{
    const char *testname = "test633";
    uint16_t vol = VolID;
    unsigned int ret;
    int got = 0;
    int dir_id, in_id, out_id, uml_id;
    char vol_path[MAXPATHLEN];
    char scope[MAXPATHLEN];
    ENTER_TEST

    if (Conn->afp_version < 32) {
        test_skipped(T_AFP32);
        goto test_exit;
    }

    /* The scope is a server-side absolute path; FPSpotlightOpen
     * returns the volume's server path, the same way Finder learns
     * it before scoping searches. */
    ret = FPSpotlightOpen(Conn, vol, vol_path, sizeof(vol_path));

    if (ret != AFP_OK) {
        if (ret == htonl(AFPERR_NOOP)) {
            test_nottested();
        } else {
            pag_log_ret(testname, "FPSpotlightOpen", ret);
            test_failed();
        }

        goto test_exit;
    }

    delete_directory_tree(Conn, vol, DIRDID_ROOT, SCOPE_DIR);
    dir_id = pag_create_dir_get_did(vol, DIRDID_ROOT, SCOPE_DIR);

    /* See test547: DIDs are network-byte-order CNIDs stored as int. */
    if (dir_id == 0) {
        pag_log_create_dir_failure(testname, SCOPE_DIR);
        test_nottested();
        goto cleanup;
    }

    in_id = pag_create_dir_get_did(vol, dir_id, SCOPE_SUB_IN);

    if (in_id == 0) {
        pag_log_create_dir_failure(testname, SCOPE_SUB_IN);
        test_nottested();
        goto cleanup;
    }

    out_id = pag_create_dir_get_did(vol, dir_id, SCOPE_SUB_OUT);

    if (out_id == 0) {
        pag_log_create_dir_failure(testname, SCOPE_SUB_OUT);
        test_nottested();
        goto cleanup;
    }

    ret = FPCreateFile(Conn, vol, 0, in_id, SCOPE_FILE);

    if (ret != AFP_OK) {
        pag_log_create_file_failure(testname, SCOPE_FILE, ret);
        test_nottested();
        goto cleanup;
    }

    ret = FPCreateFile(Conn, vol, 0, out_id, SCOPE_FILE);

    if (ret != AFP_OK) {
        pag_log_create_file_failure(testname, SCOPE_FILE, ret);
        test_nottested();
        goto cleanup;
    }

    uml_id = pag_create_dir_get_did(vol, dir_id, SCOPE_SUB_UML);

    if (uml_id == 0) {
        pag_log_create_dir_failure(testname, SCOPE_SUB_UML);
        test_nottested();
        goto cleanup;
    }

    ret = FPCreateFile(Conn, vol, 0, uml_id, SCOPE_FILE);

    if (ret != AFP_OK) {
        pag_log_create_file_failure(testname, SCOPE_FILE, ret);
        test_nottested();
        goto cleanup;
    }

    /* Unscoped: the prefix search sees all three copies. */
    if (!phrase_query_count(testname, vol,
                            "kMDItemFSName==\"scope633-file*\"cd",
                            NULL, 0x123a, &got)) {
        goto cleanup;
    }

    if (got != 3) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test633 unscoped expected 3, got %d\n",
                    got);
        }

        test_failed();
        goto cleanup;
    }

    /* The same search scoped to the "inside" directory must return
     * only its copy. */
    snprintf(scope, sizeof(scope), "%s/%s/%s",
             vol_path, SCOPE_DIR, SCOPE_SUB_IN);

    if (!phrase_query_count(testname, vol,
                            "kMDItemFSName==\"scope633-file*\"cd",
                            scope, 0x123b, &got)) {
        goto cleanup;
    }

    if (got != 1) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test633 scoped expected 1, got %d\n",
                    got);
        }

        test_failed();
        goto cleanup;
    }

    /* A trailing slash on the scope is equivalent to the bare path. */
    snprintf(scope, sizeof(scope), "%s/%s/%s/",
             vol_path, SCOPE_DIR, SCOPE_SUB_IN);

    if (!phrase_query_count(testname, vol,
                            "kMDItemFSName==\"scope633-file*\"cd",
                            scope, 0x123c, &got)) {
        goto cleanup;
    }

    if (got != 1) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test633 trailing-slash scope expected 1, "
                    "got %d\n", got);
        }

        test_failed();
        goto cleanup;
    }

    /* Scope named in the client's decomposed form must resolve against
     * the volume-charset (precomposed) on-disk name. */
    snprintf(scope, sizeof(scope), "%s/%s/%s",
             vol_path, SCOPE_DIR, SCOPE_SUB_UML);

    if (!phrase_query_count(testname, vol,
                            "kMDItemFSName==\"scope633-file*\"cd",
                            scope, 0x123d, &got)) {
        goto cleanup;
    }

    if (got != 1) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test633 non-ASCII scope expected 1, "
                    "got %d\n", got);
        }

        test_failed();
        goto cleanup;
    }

    /* A scope escaping the volume is ignored in favour of the volume
     * root, so all three copies are returned. */
    snprintf(scope, sizeof(scope), "%s/../..", vol_path);

    if (!phrase_query_count(testname, vol,
                            "kMDItemFSName==\"scope633-file*\"cd",
                            scope, 0x123e, &got)) {
        goto cleanup;
    }

    if (got != 3) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test633 escaping scope expected 3, got %d\n",
                    got);
        }

        test_failed();
        goto cleanup;
    }

    /* Likewise a scope naming another volume, and one that merely
     * shares a prefix with this volume's path: neither may widen the
     * search beyond this volume's root. */
    {
        static const char *const foreign[] = {
            "/mnt/afpbackup",
            NULL,
        };
        char sibling[MAXPATHLEN];
        snprintf(sibling, sizeof(sibling), "%s2/elsewhere", vol_path);

        for (size_t i = 0; foreign[i] != NULL; i++) {
            if (!phrase_query_count(testname, vol,
                                    "kMDItemFSName==\"scope633-file*\"cd",
                                    foreign[i], 0x1240 + (uint32_t)i, &got)) {
                goto cleanup;
            }

            if (got != 3) {
                if (!Quiet) {
                    fprintf(stdout,
                            "\tFAILED: test633 foreign scope \"%s\" expected 3, "
                            "got %d\n", foreign[i], got);
                }

                test_failed();
                goto cleanup;
            }
        }

        if (!phrase_query_count(testname, vol,
                                "kMDItemFSName==\"scope633-file*\"cd",
                                sibling, 0x1242, &got)) {
            goto cleanup;
        }

        if (got != 3) {
            if (!Quiet) {
                fprintf(stdout,
                        "\tFAILED: test633 prefix-sibling scope expected 3, "
                        "got %d\n", got);
            }

            test_failed();
        }
    }
cleanup:
    delete_directory_tree(Conn, vol, DIRDID_ROOT, SCOPE_DIR);
test_exit:
    exit_test("FPSpotlightRPC:test633: folder-scoped filename search");
}

STATIC void test634()
{
    const char *testname = "test634";
    uint16_t vol = VolID;
    unsigned int ret;
    ENTER_TEST

    if (Conn->afp_version < 32) {
        test_skipped(T_AFP32);
        goto test_exit;
    }

    if (!pag_spotlight_open(vol, testname)) {
        goto test_exit;
    }

    ret = FPSpotlightFetchAttributeNamesWithEmptyCNIDArray(Conn, vol);

    if (ret != htonl(AFPERR_MISC)) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: empty CNID array returned "
                            "%" PRIu32 " (%s), expected AFPERR_MISC\n",
                    ntohl(ret), afp_error(ret));
        }

        test_failed();
        goto test_exit;
    }

    ret = FPSpotlightOpen(Conn, vol, NULL, 0);

    if (ret != AFP_OK) {
        if (!Quiet) {
            fprintf(stdout, "\tFAILED: empty CNID array left "
                            "Spotlight RPC unusable: FPSpotlightOpen returned "
                            "%" PRIu32 " (%s), raw=0x%08x\n",
                    ntohl(ret), afp_error(ret), ret);
        }

        test_failed();
    }

test_exit:
    exit_test("FPSpotlightRPC:test634: reject empty CNID array");
}

STATIC void test638()
{
    const char *testname = "test638";
    uint16_t vol = VolID;
    int dir_id;
    unsigned int ret;
    int got;
    ENTER_TEST

    if (Conn->afp_version < 32) {
        test_skipped(T_AFP32);
        goto test_exit;
    }

    if (!pag_spotlight_open(vol, testname)) {
        goto test_exit;
    }

    delete_directory_tree(Conn, vol, DIRDID_ROOT, "sl638_inc_dir");
    dir_id = pag_create_dir_get_did(vol, DIRDID_ROOT, "sl638_inc_dir");

    if (dir_id == 0) {
        pag_log_create_dir_failure(testname, "sl638_inc_dir");
        test_nottested();
        goto cleanup;
    }

    ret = FPCreateFile(Conn, vol, 0, dir_id, "sl638-before.txt");

    if (ret != AFP_OK) {
        pag_log_create_file_failure(testname, "sl638-before.txt", ret);
        test_nottested();
        goto cleanup;
    }

    if (!phrase_query_count(testname, vol,
                            "kMDItemFSName==\"sl638-before*\"cd",
                            NULL, 0x1250, &got)) {
        goto cleanup;
    }

    if (got != 1) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test638 create expected 1, got %d\n", got);
        }

        test_failed();
        goto cleanup;
    }

    ret = FPRename(Conn, vol, dir_id, "sl638-before.txt", "sl638-after.txt");

    if (ret != AFP_OK) {
        pag_log_ret(testname, "FPRename", ret);
        test_failed();
        goto cleanup;
    }

    if (!phrase_query_count(testname, vol,
                            "kMDItemFSName==\"sl638-before*\"cd",
                            NULL, 0x1251, &got)) {
        goto cleanup;
    }

    if (got != 0) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test638 old name after rename expected 0, "
                    "got %d\n", got);
        }

        test_failed();
        goto cleanup;
    }

    if (!phrase_query_count(testname, vol,
                            "kMDItemFSName==\"sl638-after*\"cd",
                            NULL, 0x1252, &got)) {
        goto cleanup;
    }

    if (got != 1) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test638 new name after rename expected 1, "
                    "got %d\n", got);
        }

        test_failed();
        goto cleanup;
    }

    ret = FPDelete(Conn, vol, dir_id, "sl638-after.txt");

    if (ret != AFP_OK) {
        pag_log_ret(testname, "FPDelete", ret);
        test_failed();
        goto cleanup;
    }

    if (!phrase_query_count(testname, vol,
                            "kMDItemFSName==\"sl638-after*\"cd",
                            NULL, 0x1253, &got)) {
        goto cleanup;
    }

    if (got != 0) {
        if (!Quiet) {
            fprintf(stdout,
                    "\tFAILED: test638 after delete expected 0, got %d\n",
                    got);
        }

        test_failed();
    }

cleanup:
    delete_directory_tree(Conn, vol, DIRDID_ROOT, "sl638_inc_dir");
test_exit:
    exit_test("FPSpotlightRPC:test638: incremental create, rename, and delete");
}

void FPSpotlightRPC_test()
{
    ENTER_TESTSET
    test547();
    test548();
    test560();
    test561();
    test562();
    test563();
    test565();
    test632();
    test633();
    test634();
    test638();
}
