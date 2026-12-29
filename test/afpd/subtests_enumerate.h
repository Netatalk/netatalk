/*!
 * @file
 * @brief Directory listing and working directory component test entry points
 */

#ifndef SUBTESTS_ENUMERATE_H
#define SUBTESTS_ENUMERATE_H

#include <stdint.h>

#include <atalk/globals.h>
#include <atalk/volume.h>

extern int utest_enumerate_rereads_counted(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_conversion_attempts(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_conversion_keeps_v2_data(struct vol *vol);
extern int utest_enumerate_conversion_fills_defaults(struct vol *vol);
extern int utest_enumerate_conversion_keeps_held_locks(AFPObj *obj,
                                                       struct vol *vol);
extern int utest_enumerate_conversion_retried_whole(struct vol *vol);
extern int utest_enumerate_conversion_owner_only(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_root_conversion_owner_rule(struct vol *vol);
extern int utest_enumerate_conversion_needs_own_fork(AFPObj *obj,
                                                     struct vol *vol);
extern int utest_enumerate_dehex_replaces_nothing(AFPObj *obj,
                                                  struct vol *vol);
extern int utest_enumerate_dehex_keeps_cnid(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_folder_rename_retried(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_unrenamed_keeps_cnid(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_failed_batch_keeps_index(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_failed_read_rereads(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_read_error_fails(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_interleaved_reads_once(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_root_kept_nowhere(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_root_failed_stat_once(AFPObj *obj,
                                                 struct vol *vol);
extern int utest_enumerate_reread_failed_stat_once(AFPObj *obj,
                                                   struct vol *vol);
extern int utest_enumerate_changed_folder_rereads(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_ctime_window(void);
extern int utest_enumerate_recent_read_rechecked(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_ticked_read_serves(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_window_at_read(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_one_kind_keeps_index(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_kind_change_rewinds(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_other_kind_entry_stats(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_deleted_name_rereads(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_failed_stat_leaves_index(AFPObj *obj,
                                                    struct vol *vol);
extern int utest_enumerate_new_pass_restats(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_listing_serves_passes(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_dehex_vetoed_leaves(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_dehex_gone_leaves(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_icon_ends_files(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_real_icon_replaces(AFPObj *obj, struct vol *vol);
extern int utest_movecwd_skips_getcwd(AFPObj *obj, struct vol *vol);
extern int utest_movecwd_at_descriptor_limit(AFPObj *obj, struct vol *vol);
extern int utest_movecwd_volume_walks(const struct vol *vol);
extern int utest_movecwd_rechecks_root(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_hides_unreadable(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_v2_rename_refused(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_sticky_fork_deletes(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_v2_fifo_metadata_lists(AFPObj *obj,
                                                  struct vol *vol);
extern int utest_enumerate_link_to_unreadable_moves(AFPObj *obj,
                                                    struct vol *vol);
extern int utest_enumerate_drop_folder_works(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_locked_folder_kept(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_root_batches_skip_unreadable(AFPObj *obj,
                                                        struct vol *vol);
extern int utest_enumerate_readable_file_shows(AFPObj *obj, struct vol *vol);
extern int utest_movecwd_walk_ignores_case(AFPObj *obj, struct vol *vol);
extern int utest_movecwd_stale_root(AFPObj *obj, struct vol *vol);
extern int utest_cname_steps_down_a_path(AFPObj *obj, struct vol *vol);
extern int utest_cname_step_takes_one_name(AFPObj *obj, struct vol *vol);
extern int utest_cname_step_refuses_another_device(AFPObj *obj,
                                                   struct vol *vol);
extern int utest_cname_step_refuses_long_path(AFPObj *obj, struct vol *vol);
extern int utest_cname_step_refuses_swapped_symlink(AFPObj *obj,
                                                    struct vol *vol);
extern int utest_cname_step_keeps_the_device(AFPObj *obj, struct vol *vol);
extern int utest_cname_step_rechecks_the_device(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_long_name_skipped(AFPObj *obj, uint16_t vid);
extern int utest_enumerate_cnid_one_query(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_cnid_other_inode(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_cnid_changed_file(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_cnid_other_metadata(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_cnid_write_unloads(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_cnid_outside_listing(AFPObj *obj, struct vol *vol);
extern int utest_enumerate_cnid_reread_unarmed(AFPObj *obj, struct vol *vol);

#endif /* SUBTESTS_ENUMERATE_H */
