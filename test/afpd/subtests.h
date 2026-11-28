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
 * @brief Directory cache, metadata and utility component test entry points
 */

#ifndef SUBTESTS_H
#define SUBTESTS_H

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif /* HAVE_CONFIG_H */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atalk/cnid.h>
#include <atalk/directory.h>
#include <atalk/globals.h>
#include <atalk/logger.h>
#include <atalk/queue.h>
#include <atalk/util.h>
#include <atalk/volume.h>

#include "afp_config.h"
#include "dircache.h"
#include "directory.h"
#include "hash.h"
#include "volume.h"

extern int test001_add_x_dirs(const struct vol *vol, cnid_t start, cnid_t end);
extern int test002_rem_x_dirs(const struct vol *vol, cnid_t start, cnid_t end);
extern int test003_dir_add_error_no_double_free(struct vol *vol);
extern int test004_getmetadata_nostat_keeps_cache(struct vol *vol);
extern int test005_getmetadata_open_fork_outlives_path(struct vol *vol);
extern int test006_rflen_rfork_without_metadata(struct vol *vol);
extern int test007_add_over_existing_key_leaves_one(struct vol *vol);
extern int test008_reindex_over_stale_key_expunges(struct vol *vol);
extern int test009_file_add_over_curdir_did(struct vol *vol);
extern int test010_full_cache_accepts_adds(struct vol *vol,
                                           unsigned int cache_size);
extern int test011_stat_refresh_drops_rights(struct vol *vol);
extern int test012_movecwd_retry_names_directory(AFPObj *obj,
                                                 struct vol *vol);
extern int utest_movecwd_retry_refuses_link(AFPObj *obj, struct vol *vol);
extern int utest_dangling_link_by_cnid_resolves_once(AFPObj *obj,
                                                     struct vol *vol,
                                                     uint16_t vid);
extern int test013_movecwd_refuses_symlinked_path(struct vol *vol);
extern int test014_movecwd_folder_became_file(struct vol *vol);
extern int test015_movecwd_refuses_dotdot(struct vol *vol);
extern int test016_cname_refuses_dot_names(AFPObj *obj, struct vol *vol);
extern int test017_cname_vetoes_any_case(AFPObj *obj, struct vol *vol);
extern int utest_veto_file_any_case(void);
extern int test018_listing_vetoes_any_case(AFPObj *obj, struct vol *vol);
extern int utest_path_probe_case_agrees(struct vol *vol);
extern int utest_path_probe_case_skips_links(struct vol *vol);
extern int utest_veto_file_list_end(void);
extern int test019_cname_volume_vetoed(AFPObj *obj, struct vol *vol);
extern int dircache_test_ghost_trim_selection(void);
extern int utest_enumerate_lname_is_the_files_own(AFPObj *obj,
                                                  struct vol *vol,
                                                  uint16_t vid);
extern int utest_root_lname_is_the_volume_name(AFPObj *obj, struct vol *vol,
                                               uint16_t vid);
extern int utest_root_lname_beyond_the_mac_charset(AFPObj *obj,
                                                   struct vol *vol,
                                                   uint16_t vid);
extern int utest_enumerate_afp2_lists_the_mac_forms(AFPObj *obj,
                                                    struct vol *vol,
                                                    uint16_t vid);
extern int utest_enumerate_decomposed_name_is_mangled(AFPObj *obj,
                                                      struct vol *vol,
                                                      uint16_t vid);
extern int utest_mac_roman_currency_names(AFPObj *obj, struct vol *vol,
                                          uint16_t vid);
extern int utest_demangle_unknown_id_resolves_once(AFPObj *obj,
                                                   struct vol *vol,
                                                   uint16_t vid);
extern int utest_demangle_cached_file_checks_its_entry(AFPObj *obj,
                                                       struct vol *vol,
                                                       uint16_t vid);
extern int utest_demangle_cached_folder_ignores_ctime(AFPObj *obj,
                                                      struct vol *vol,
                                                      uint16_t vid);
extern int utest_demangle_hash_in_prefix(AFPObj *obj, struct vol *vol,
                                         uint16_t vid);
extern int utest_demangle_hash_in_extension(AFPObj *obj, struct vol *vol,
                                            uint16_t vid);
extern int utest_demangle_uncached_id_keeps_its_folder(AFPObj *obj,
                                                       struct vol *vol,
                                                       uint16_t vid);
extern int utest_demangle_literal_takes_no_sibling(AFPObj *obj,
                                                   struct vol *vol,
                                                   uint16_t vid);
extern int utest_demangle_variant_needs_afp3(AFPObj *obj, struct vol *vol,
                                             uint16_t vid);
extern int utest_catsearch_converts_matches_only(AFPObj *obj,
                                                 struct vol *vol,
                                                 uint16_t vid);
extern int utest_catsearch_lname_matches_accents(AFPObj *obj,
                                                 struct vol *vol,
                                                 uint16_t vid);
extern int utest_catsearch_match_takes_its_entrys_id(AFPObj *obj,
                                                     struct vol *vol,
                                                     uint16_t vid);
extern int utest_catsearch_db_exact_name(AFPObj *obj, struct vol *vol,
                                         uint16_t vid);
extern int utest_catsearch_db_exact_backslash(AFPObj *obj, struct vol *vol,
                                              uint16_t vid);
extern int utest_catsearch_db_exact_wildcards(AFPObj *obj, struct vol *vol,
                                              uint16_t vid);
extern int utest_catsearch_db_exact_dotted(AFPObj *obj, struct vol *vol,
                                           uint16_t vid);
extern int utest_catsearch_db_exact_many(AFPObj *obj, struct vol *vol,
                                         uint16_t vid);
extern int utest_catsearch_db_one_at_a_time(AFPObj *obj, struct vol *vol,
                                            uint16_t vid);
extern int utest_catsearch_db_new_search(AFPObj *obj, struct vol *vol,
                                         uint16_t vid);
extern int utest_catsearch_db_interleaved(AFPObj *obj, struct vol *vol,
                                          uint16_t vid);
extern int utest_catsearch_db_fifth(AFPObj *obj, struct vol *vol,
                                    uint16_t vid);
extern int utest_catsearch_db_file_gone(AFPObj *obj, struct vol *vol,
                                        uint16_t vid);
extern int utest_catsearch_db_walks_past_cap(AFPObj *obj, struct vol *vol,
                                             uint16_t vid);
extern int utest_createfile_registers_in_its_folder(AFPObj *obj,
                                                    struct vol *vol,
                                                    uint16_t vid);
extern int utest_openfork_registers_in_its_folder(AFPObj *obj,
                                                  struct vol *vol,
                                                  uint16_t vid);
extern int utest_createid_registers_in_its_folder(AFPObj *obj,
                                                  struct vol *vol,
                                                  uint16_t vid);
extern int utest_file_by_cnid_resolves_once(AFPObj *obj, struct vol *vol,
                                            uint16_t vid);
extern int utest_logger_reopen_keeps_files(void);
extern int utest_lockfile_restores_umask(void);
#endif  /* SUBTESTS_H */
