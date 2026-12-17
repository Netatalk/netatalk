/*!
 * @file
 * @brief Configuration component test entry points and log helpers
 */

#ifndef SUBTESTS_CONF_H
#define SUBTESTS_CONF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Test seams in libatalk/util/netatalk_conf.c, outside the installed header */
extern void conf_testutil_set_lastvid(uint16_t vid);
extern char *conf_testutil_derive_vol_uuid(const unsigned char *signature,
                                           const char *volname);
extern void conf_testutil_uuid_reload(const AFPObj *obj);
extern bool conf_testutil_set_signature(struct afp_options *options);

/* Log-file helpers, shared with the CNID tests */
extern int conf_mklog(char *buf, size_t buflen);
extern void conf_log_truncate(const char *logpath);
extern int conf_log_contains(const char *logpath, const char *needle);

extern int utest_conf_parse_bool(void);
extern int utest_conf_permission_options_require_unix_priv(void);
extern int utest_conf_ea_fallback(void);
extern int utest_conf_cnid_server_listen_ignored(void);
extern int utest_conf_vol_dbnest_ignored(void);
extern int utest_conf_deprecated_options_ignored(void);
extern int utest_conf_force_user_no_password_change(void);
extern int utest_conf_derived_uuid_pinned(void);
extern int utest_conf_removed_options_appletalk_parse(void);
extern int utest_conf_singleuser_dbpath_volume_root(void);
extern int utest_conf_dbpath_in_volume_refused(void);
extern int utest_conf_private_link_refuses_itself(void);
extern int utest_conf_user_state_loads_private_only(void);
extern int utest_conf_unreachable_path_logged(void);
extern int utest_conf_unsearchable_path_loaded(void);
extern int utest_conf_session_variables_refused(void);
extern int utest_conf_strict_locking_keys(void);
extern int utest_conf_srp_verifier_path_keys(void);
extern int utest_conf_k5_keytab_env(void);
extern int utest_conf_spotlight_results_limit_keys(void);
extern int utest_conf_multiproto_defaults(void);
extern int utest_conf_multiproto_explicit_wins(void);
extern int utest_conf_no_multiproto_regression(void);
extern int utest_conf_stock_defaults(void);
extern int utest_conf_dircache_validation_freq_range(void);
extern int utest_conf_splice_size_bounds(void);
extern int utest_conf_multiproto_reverts_unusable_freq(void);
extern int utest_conf_ea_samba_no_defaults(void);
extern int utest_conf_multiproto_ea_recommendation(void);
extern int utest_conf_samba_requires_ea(void);
extern int utest_conf_samba_ea_failure_keeps_vid(void);
extern int utest_conf_multiproto_defaults_not_leaked_on_failed_volume(void);
extern int utest_conf_multiproto_reverts_compiled_defaults(void);
extern int utest_conf_load_afp_conf_vols_locked(void);
extern int utest_conf_uuid_skips_full_buffer_lines(void);
extern int utest_conf_uuid_file_one_link(void);
extern int utest_conf_uuid_line_else_derived(void);
extern int utest_conf_uuid_quoted_or_malformed(void);
extern int utest_conf_uuid_one_run_signature(void);
extern int utest_conf_dircache_resolve_size(void);
extern int utest_conf_session_loads_after_login(void);
extern int utest_conf_private_volume_state(void);
extern int utest_conf_private_unresolved_quiet(void);
extern int utest_conf_shared_volume_needs_group(void);
extern int utest_set_groups_adds_sessions_group(void);
extern int utest_conf_unchanged_conf_read_once(void);
extern int utest_conf_open_volume_reload(void);
extern int utest_conf_reload_follows_sections(void);
extern int utest_conf_singleuser_state_paths(void);
extern int utest_conf_listen_skips_failed_address(void);
extern int utest_signature_rejects_stale_line_bytes(void);
extern int utest_signature_skips_full_buffer_lines(void);

#endif /* SUBTESTS_CONF_H */
