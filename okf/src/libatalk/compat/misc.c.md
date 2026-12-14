---
type: C Source File
title: "libatalk/compat/misc.c"
description: "strnlen, vasprintf, and asprintf for systems without them"
resource: "https://github.com/Netatalk/netatalk/blob/main/libatalk/compat/misc.c"
tags: ["libatalk/compat"]
status: stable
generated: { by: process:okf-from-doxygen/1, at: 2026-12-14T00:56:39+01:00 }
---

Part of the [libatalk/compat](../compat.md) subsystem. Built from the commit recorded in [build](../../../build.md).

# Includes

* [atalk/compat.h](../../include/atalk/compat.h.md)
* System headers: `stdarg.h`, `stdio.h`

# Functions

### strnlen

```c
size_t strnlen(const char *s, size_t n)
```

Defined at lines 32 to 43. Declared in [include/atalk/compat.h](../../include/atalk/compat.h.md).

Return the length of a string, capped at max.

Parameters:
* `s`: string
* `max`: byte limit

Returns: the number of bytes before the NUL, or max without a NUL in the first max bytes

Called by: [ad_addcomment](../../etc/afpd/desktop.c.md#ad_addcomment), [ad_getcomment](../../etc/afpd/desktop.c.md#ad_getcomment), [ad_path_osx](../adouble/ad_open.c.md#ad_path_osx), [ad_rmvcomment](../../etc/afpd/desktop.c.md#ad_rmvcomment), [add_filemeta](../../etc/afpd/spotlight.c.md#add_filemeta), [afp_createdir](../../etc/afpd/directory.c.md#afp_createdir), [afp_createfile](../../etc/afpd/file.c.md#afp_createfile), [afp_createid](../../etc/afpd/file.c.md#afp_createid), [afp_delete](../../etc/afpd/filedir.c.md#afp_delete), [afp_exchangefiles](../../etc/afpd/file.c.md#afp_exchangefiles), [afp_rmvappl](../../etc/afpd/appl.c.md#afp_rmvappl), [afp_setacl](../../etc/afpd/acls.c.md#afp_setacl), [afp_setfilparams](../../etc/afpd/file.c.md#afp_setfilparams), [bin_header_write](../../bin/nad/macbin.c.md#bin_header_write), [build_fce_packet](../../etc/afpd/fce_api.c.md#build_fce_packet), [catsearch](../../etc/afpd/catsearch.c.md#catsearch), [check_dirent](../../etc/afpd/enumerate.c.md#check_dirent), [cname](../../etc/afpd/directory.c.md#cname), [cnid_sqlite_bind_new_stamp](../cnid/cnid_sqlite.c.md#cnid_sqlite_bind_new_stamp), [collect_new_password](../../bin/afppasswd/afppasswd.c.md#collect_new_password), [configinit](../../etc/afpd/afp_config.c.md#configinit), [convert_utf8_to_mac](../util/pathconv.c.md#convert_utf8_to_mac), [create_file](../../bin/afppasswd/afppasswd.c.md#create_file), [create_srp_directory](../../bin/afppasswd/afppasswd.c.md#create_srp_directory), [creatvol](../util/netatalk_conf.c.md#creatvol), [crit_mac_name](../../etc/afpd/catsearch.c.md#crit_mac_name), [cups_mangle_printer_name](../../etc/papd/print_cups.c.md#cups_mangle_printer_name), [dir_add_fill](../../etc/afpd/directory.c.md#dir_add_fill), [disable_srp_verifier](../../bin/afppasswd/afppasswd.c.md#disable_srp_verifier), [do_getnetinfo](../../bin/getzones/getzones.c.md#do_getnetinfo), [ea_cache_absent](../../etc/afpd/ad_cache.c.md#ea_cache_absent), [ea_written](../../etc/afpd/extattrs.c.md#ea_written), [enumerate_loop](../../etc/afpd/enumerate.c.md#enumerate_loop), [exchange_meta_open](../../etc/afpd/file.c.md#exchange_meta_open), [ftw_dir](../../bin/nad/ftw.c.md#ftw_dir), [getmetadata](../../etc/afpd/file.c.md#getmetadata), [hqx_header_write](../../bin/nad/hqx.c.md#hqx_header_write), [login](../../etc/afpd/auth.c.md#login), [main](../../bin/afppasswd/afppasswd.c.md#main), [moveandrename](../../etc/afpd/filedir.c.md#moveandrename), [nad_header_read](../../bin/nad/nad_adouble.c.md#nad_header_read), [nad_header_write](../../bin/nad/nad_adouble.c.md#nad_header_write), [nad_mv](../../bin/nad/nad_mv.c.md#nad_mv), [path_resolve_cached_file](../../etc/afpd/file.c.md#path_resolve_cached_file), [print_columns](../../bin/nad/nad_ls.c.md#print_columns), [randnum_make_keypath](../../bin/afppasswd/afppasswd.c.md#randnum_make_keypath), [retire_row](../../etc/afpd/directory.c.md#retire_row), [setfilparams](../../etc/afpd/file.c.md#setfilparams), [sl_pack_string](../../etc/afpd/spotlight_marshalling.c.md#sl_pack_string), [sl_rpc_openQuery](../../etc/afpd/spotlight.c.md#sl_rpc_openquery), [sl_xapian_db_id_safe](../../etc/spotlight/xapian/sl_xapian.c.md#sl_xapian_db_id_safe), [srp_compute_verifier](../../bin/afppasswd/afppasswd.c.md#srp_compute_verifier), [srp_logincont](../../etc/uams/uams_srp.c.md#srp_logincont), [srp_lookup_verifier](../../etc/uams/uams_srp.c.md#srp_lookup_verifier), [srp_valid_username](../../include/atalk/srp.h.md#srp_valid_username), [symlink_keeps_cnid](../../etc/afpd/file.c.md#symlink_keeps_cnid), [uam_afpserver_option](../../etc/afpd/uam.c.md#uam_afpserver_option), [update_passwd](../../bin/afppasswd/afppasswd.c.md#update_passwd), [update_srp_passwd](../../bin/afppasswd/afppasswd.c.md#update_srp_passwd)

### vasprintf

```c
int vasprintf(char **ret, const char *fmt, va_list ap)
```

Defined at lines 58 to 96. Declared in [include/atalk/compat.h](../../include/atalk/compat.h.md).

Format into a newly allocated string, for systems without vasprintf.

The buffer starts at 64 bytes and grows until vsnprintf fits.

Parameters:
* `ret`: receives the string, or NULL after a failed realloc
* `fmt`: printf format
* `ap`: arguments

Returns: the string length, -1 after a failed realloc, or 0 without a string when the first malloc fails

Called by: [TXTRecordKeyPrintf](../../etc/netatalk/afp_mdns.c.md#txtrecordkeyprintf), [TXTRecordPrintf](../../etc/netatalk/afp_mdns.c.md#txtrecordprintf), [asprintf](misc.c.md#asprintf), [make_log_entry](../util/logger.c.md#make_log_entry)

### asprintf

```c
int asprintf(char **strp, const char *fmt,...)
```

Defined at lines 108 to 116.

Format into a newly allocated string, for systems without asprintf.

Parameters:
* `strp`: receives the string
* `fmt`: printf format
* `...`: arguments

Returns: the result of vasprintf

Calls: [vasprintf](misc.c.md#vasprintf)

Called by: [TXTRecordKeyPrintf](../../etc/netatalk/afp_mdns.c.md#txtrecordkeyprintf), [cnid_mysql_check_schema](../cnid/cnid_mysql.c.md#cnid_mysql_check_schema), [cnid_mysql_empty](../cnid/cnid_mysql.c.md#cnid_mysql_empty), [cnid_mysql_find_prepare](../cnid/cnid_mysql.c.md#cnid_mysql_find_prepare), [cnid_mysql_getstamp](../cnid/cnid_mysql.c.md#cnid_mysql_getstamp), [cnid_mysql_hold](../cnid/cnid_mysql.c.md#cnid_mysql_hold), [cnid_mysql_key_idfolded](../cnid/cnid_mysql.c.md#cnid_mysql_key_idfolded), [cnid_mysql_name_collation](../cnid/cnid_mysql.c.md#cnid_mysql_name_collation), [cnid_mysql_open](../cnid/cnid_mysql.c.md#cnid_mysql_open), [cnid_mysql_read_table](../cnid/cnid_mysql.c.md#cnid_mysql_read_table), [cnid_mysql_schema_lines](../cnid/cnid_mysql.c.md#cnid_mysql_schema_lines), [cnid_mysql_set_isdir](../cnid/cnid_mysql.c.md#cnid_mysql_set_isdir), [cnid_mysql_wipe](../cnid/cnid_mysql.c.md#cnid_mysql_wipe), [cnid_sqlite_add](../cnid/cnid_sqlite.c.md#cnid_sqlite_add), [cnid_sqlite_count](../cnid/cnid_sqlite.c.md#cnid_sqlite_count), [cnid_sqlite_create_table](../cnid/cnid_sqlite.c.md#cnid_sqlite_create_table), [cnid_sqlite_empty_table](../cnid/cnid_sqlite.c.md#cnid_sqlite_empty_table), [cnid_sqlite_index_changed](../cnid/cnid_sqlite.c.md#cnid_sqlite_index_changed), [cnid_sqlite_index_create](../cnid/cnid_sqlite.c.md#cnid_sqlite_index_create), [cnid_sqlite_index_drop](../cnid/cnid_sqlite.c.md#cnid_sqlite_index_drop), [cnid_sqlite_index_stmt](../cnid/cnid_sqlite.c.md#cnid_sqlite_index_stmt), [cnid_sqlite_names_left](../cnid/cnid_sqlite.c.md#cnid_sqlite_names_left), [cnid_sqlite_open](../cnid/cnid_sqlite.c.md#cnid_sqlite_open), [cnid_sqlite_seed_sequence](../cnid/cnid_sqlite.c.md#cnid_sqlite_seed_sequence), [generate_message](../util/logger.c.md#generate_message), [init_prepared_stmt_add](../cnid/cnid_mysql.c.md#init_prepared_stmt_add), [init_prepared_stmt_check_row](../cnid/cnid_mysql.c.md#init_prepared_stmt_check_row), [init_prepared_stmt_del_devino_other](../cnid/cnid_mysql.c.md#init_prepared_stmt_del_devino_other), [init_prepared_stmt_delete](../cnid/cnid_mysql.c.md#init_prepared_stmt_delete), [init_prepared_stmt_delete_row](../cnid/cnid_mysql.c.md#init_prepared_stmt_delete_row), [init_prepared_stmt_dirlist](../cnid/cnid_mysql.c.md#init_prepared_stmt_dirlist), [init_prepared_stmt_get](../cnid/cnid_mysql.c.md#init_prepared_stmt_get), [init_prepared_stmt_lookup](../cnid/cnid_mysql.c.md#init_prepared_stmt_lookup), [init_prepared_stmt_one](../cnid/cnid_sqlite.c.md#init_prepared_stmt_one), [init_prepared_stmt_purge](../cnid/cnid_mysql.c.md#init_prepared_stmt_purge), [init_prepared_stmt_put](../cnid/cnid_mysql.c.md#init_prepared_stmt_put), [init_prepared_stmt_resolve](../cnid/cnid_mysql.c.md#init_prepared_stmt_resolve), [init_prepared_stmt_update_row](../cnid/cnid_mysql.c.md#init_prepared_stmt_update_row), [log_absolute_name](../util/logger.c.md#log_absolute_name)
