/*
 * Copyright (C) 1990,1994 Regents of The University of Michigan.
 * All Rights Reserved.  See COPYRIGHT.
 */

/*!
 * @file
 * @brief AFP volume state, configuration flags and extension mapping types
 */

#ifndef ATALK_VOLUME_H
#define ATALK_VOLUME_H 1

#include <stdint.h>
#include <sys/types.h>

#include <atalk/cnid.h>
#include <atalk/globals.h>
#include <atalk/hash.h>
#include <atalk/unicode.h>
#include <atalk/vfs.h>

#define AFPVOL_U8MNAMELEN   255 /*!< AFP3 sepc */
#define AFPVOL_MACNAMELEN    27 /*!< AFP2 spec */

typedef uint64_t VolSpace;

/*!
 * @brief Add to a byte count, saturating at UINT64_MAX instead of wrapping
 *
 * A wrapped usage count would make a volume size limit report nearly all
 * of its space as free.
 *
 * @param[in,out] total  byte count to increase
 * @param[in]     add    bytes to add
 */
static inline void volspace_add(VolSpace *total, VolSpace add)
{
    *total = add > UINT64_MAX - *total ? UINT64_MAX : *total + add;
}

/* Forward declaration — full definition in atalk/spotlight.h */
struct sl_backend_ops;

/* This should belong in a file.h */
struct extmap {
    char		*em_ext;
    char		em_creator[4];
    char		em_type[4];
};

struct vol {
    struct vol      *v_next;
    AFPObj          *v_obj;
    uint16_t        v_vid;
    int             v_flags;
    char            *v_path;
    struct dir      *v_root;
    time_t          v_mtime;

    charset_t       v_volcharset;
    charset_t       v_maccharset;
    uint16_t        v_mtou_flags;    /*!< flags for convert_charset in mtoupath */
    uint16_t        v_utom_flags;
    uint32_t        v_kTextEncoding; /*!< AFP text encoding hint in network order */
    size_t          max_filename;
    char            *v_veto;
    int             v_adouble;    /*!< adouble format: v1, v2 */
    int             v_ad_options; /*!< ADVOL_* option bits, such as NODEV and NOCACHE */
    const char      *(*ad_path)(const char *, int);
    struct _cnid_db *v_cdb;
    char            v_stamp[ADEDLEN_PRIVSYN];
    VolSpace        v_limitsize; /*!< Size limit, if any, in MiB */
    mode_t          v_umask;
    mode_t          v_dperm; /*!< default directories permission value
                              * OR with requested perm */
    mode_t          v_fperm; /*!< default files permission value
                              * OR with requested perm */
    ucs2_t          *v_u8mname;     /*!< converted to utf8-mac in ucs2 */
    ucs2_t          *v_macname;     /*!< mangled to legacy longname in ucs2 */
    ucs2_t          *v_name;        /*!< either v_u8mname or v_macname */

    /* get/set volparams */
    time_t          v_ctime;  /*!< volume creation date, not unix ctime */
    dev_t           v_dev;    /*!< device of the root, from stat_vol() */

    /* adouble VFS indirection */
    struct vfs_ops  *vfs;   /*!< pointer to vfs_master_funcs for chaining */
    const struct vfs_ops *vfs_modules[4];
    int             v_vfs_ea;       /*!< The AFPVOL_EA_xx flag */

    /* misc */
    char            *v_gvs;
    void            *v_nfsclient;
    int             v_nfs;
    VolSpace        v_tm_used;  /*!< used bytes on a TM volume */
    time_t          v_tm_cachetime; /*!< time at which v_tm_used
                                     * was calculated last */
    VolSpace        v_appended; /*!< amount of data appended to files */
    time_t          v_root_marked; /*!< the second setvoltime() marked */
    VolSpace        v_qfree;       /*!< the user's quota, bytes free */
    VolSpace        v_qtotal;      /*!< the user's quota, bytes in all */
    time_t          v_qtime;       /*!< when the quota was fetched, or 0 */
    int             v_root_due;    /*!< a change awaits a write of the root */
    int             v_root_foreign; /*!< another session's mark, unannounced */
    struct timespec v_root_stamp;  /*!< the stamp it last wrote or saw */
    int             v_root_attn;   /*!< a change awaits the attention */

    /* only when opening/closing volumes or in error */
    int             v_casefold;
    char            *v_configname;   /*!< as defined in afp.conf */
    char            *v_localname;    /*!< as defined in afp.conf
                                      * but with vars expanded */
    char            *v_volcodepage;
    char            *v_maccodepage;
    char            *v_password;
    char            *v_cnidscheme;
    char            *v_dbpath;
    char            *v_legacyicon;    /*!< virtual icon name */
    unsigned char   *v_icon_rfork;    /*!< pre-built resource fork */
    size_t          v_icon_rfork_len; /*!< length of v_icon_rfork data */
#if 0
    int             v_hide;       /* new volume wait until old volume is closed */
    int             v_new;        /* volume deleted but there's a new one
                                   * with the same name */
#endif
    int             v_deleted;    /*!< volume open but deleted in new config file */
    char            *v_sl_backend_name; /*!< name of search backend, or NULL */
    const struct sl_backend_ops *v_sl_backend; /*!< NULL if spotlight disabled */
#if 0
    char            *v_root_preexec;
#endif
    char            *v_preexec;
#if 0
    char            *v_root_postexec;
#endif
    char            *v_postexec;
#if 0
    int             v_root_preexec_close;
#endif
    int             v_preexec_close;
    char            *v_uuid;    /*!< For TimeMachine zeroconf record */
    uid_t           v_private_uid; /*!< an AFPVOL_PRIVATE volume's owner */
    int             v_qfd;
    uint32_t        v_ignattr;  /*!< AFP attributes that shall be ignored */
    int             v_rootfd;   /*!< ochdir() walks from it, or -1 */
    int             v_ignorecase; /*!< the root's filesystem ignores case */
};

/*! load_afp_conf_vols() flags */
typedef enum {
    LV_DEFAULT = 0,
    LV_ALL = 1,      /*!< Skip access checks */
    LV_FORCE = 2     /*!< Reload even if unchanged */
} lv_flags_t;

/* volume flags */
#define AFPVOL_OPEN (1<<0)

/* Volume-space backend/state (bits 2–4); value 1 is currently unused. */
#define AFPVOL_GVSMASK   (7 << 2)
#define AFPVOL_NONE      (0 << 2)
#define AFPVOL_USTATFS   (1 << 3)
#define AFPVOL_UQUOTA    (1 << 4)

/* Flags that alter per-volume behavior. */
#define AFPVOL_NOV2TOEACONV (1 << 5) /*!< no adouble:v2 to adouble:ea conversion */
#define AFPVOL_SPOTLIGHT (1 << 6)    /*!< Index volume for Spotlight searches */
#define AFPVOL_EA_SAMBA  (1 << 7)    /*!< Store Samba compatible xattrs (append 0 byte) */
#define AFPVOL_RO        (1 << 8)    /*!< read-only volume */
#define AFPVOL_CHMOD_PRESERVE_ACL (1 << 9) /*!< try to preserve ACLs */
#define AFPVOL_CHMOD_IGNORE (1 << 10) /*!< try to preserve ACLs */
#define AFPVOL_FORCE_STICKY_XATTR (1 << 11) /*!< write metadata xattr as root on sticky dirs */
#define AFPVOL_LIMITSIZE (1 << 12)   /*!< limit size for older macs */
#define AFPVOL_A2VOL     (1 << 13)   /*!< prodos volume */
#define AFPVOL_MULTIPROTO (1 << 14)  /*!< other processes mutate the volume: coherency defaults apply */
#define AFPVOL_NOSTAT    (1 << 16)   /*!< advertise the volume even if we can't stat() it
                                      * maybe because it will be mounted later in preexec */
#define AFPVOL_UNIX_PRIV (1 << 17)   /*!< support unix privileges */
#define AFPVOL_NODEV     (1 << 18)   /*!< always use 0 for device number in cnid calls
                                      * help if device number is notconsistent across reboot
                                      * @note symlink to a different device will return an ACCESS error
                                      */
#define AFPVOL_EILSEQ    (1 << 20)   /*!< encode illegal sequence 'asis' UCS2, ex "\217-", which is not
                                      * a valid SHIFT-JIS char, is encoded as U\217 -*/
#define AFPVOL_INV_DOTS  (1 << 22)   /*!< dots files are invisible */
#define AFPVOL_TM        (1 << 23)   /*!< Supports TimeMachine */
#define AFPVOL_ACLS      (1 << 24)   /*!< Volume supports ACLS */
#define AFPVOL_SEARCHDB  (1 << 25)   /*!< Use fast CNID db search instead of filesystem */
#define AFPVOL_NONETIDS  (1 << 26)   /*!< signal the client it shall do privelege mapping */
#define AFPVOL_FOLLOWSYM (1 << 27)   /*!< follow symlinks on the server, default is not to */
#define AFPVOL_DELVETO   (1 << 28)   /*!< delete veto files and dirs */
#define AFPVOL_PRIVATE   (1 << 29)   /*!< one account's, its 'private' owner */

/* Extended Attributes vfs indirection */
#define AFPVOL_EA_NONE           0   /*!< No EAs */
#define AFPVOL_EA_AUTO           1   /*!< try sys, fallback to ad (default) */
#define AFPVOL_EA_SYS            2   /*!< Store them in native EAs */
#define AFPVOL_EA_AD             3   /*!< Store them in adouble files */

/* FPGetSrvrParms options */
#define AFPSRVR_CONFIGINFO     (1 << 0)
#define AFPSRVR_PASSWD         (1 << 7)

/* handle casefolding */
#define AFPVOL_MTOUUPPER       (1 << 0)
#define AFPVOL_MTOULOWER       (1 << 1)
#define AFPVOL_UTOMUPPER       (1 << 2)
#define AFPVOL_UTOMLOWER       (1 << 3)
#define AFPVOL_UMLOWER         (AFPVOL_MTOULOWER | AFPVOL_UTOMLOWER)
#define AFPVOL_UMUPPER         (AFPVOL_MTOUUPPER | AFPVOL_UTOMUPPER)
#define AFPVOL_UUPPERMLOWER    (AFPVOL_MTOUUPPER | AFPVOL_UTOMLOWER)
#define AFPVOL_ULOWERMUPPER    (AFPVOL_MTOULOWER | AFPVOL_UTOMUPPER)
#define AFPVOL_CASESENS        (1 << 4)

#define AFPVOLSIG_FLAT          0x0001 /*!< flat fs */
#define AFPVOLSIG_FIX           0x0002 /*!< fixed ids */
#define AFPVOLSIG_VAR           0x0003 /*!< variable ids */
#define AFPVOLSIG_DEFAULT       AFPVOLSIG_FIX

/* volume attributes */
#define VOLPBIT_ATTR_RO           (1 << 0)
#define VOLPBIT_ATTR_PASSWD       (1 << 1)
#define VOLPBIT_ATTR_FILEID       (1 << 2)
#define VOLPBIT_ATTR_CATSEARCH    (1 << 3)
#define VOLPBIT_ATTR_BLANKACCESS  (1 << 4)
#define VOLPBIT_ATTR_UNIXPRIV     (1 << 5)
#define VOLPBIT_ATTR_UTF8         (1 << 6)
#define VOLPBIT_ATTR_NONETIDS     (1 << 7)
#define VOLPBIT_ATTR_PRIVPARENT   (1 << 8)
#define VOLPBIT_ATTR_NOTFILEXCHG  (1 << 9)
#define VOLPBIT_ATTR_EXT_ATTRS    (1 << 10)
#define VOLPBIT_ATTR_ACLS         (1 << 11)
#define VOLPBIT_ATTR_CASESENS     (1 << 12)
#define VOLPBIT_ATTR_TM           (1 << 13)

#define VOLPBIT_ATTR    0
#define VOLPBIT_SIG 1
#define VOLPBIT_CDATE   2
#define VOLPBIT_MDATE   3
#define VOLPBIT_BDATE   4
#define VOLPBIT_VID 5
#define VOLPBIT_BFREE   6
#define VOLPBIT_BTOTAL  7
#define VOLPBIT_NAME    8
/* handle > 4GB volumes */
#define VOLPBIT_XBFREE  9
#define VOLPBIT_XBTOTAL 10
#define VOLPBIT_BSIZE   11        /*!< block size */

#define utf8_encoding(obj) ((obj)->afp_version >= 30)

#define vol_nodev(vol) (((vol)->v_flags & AFPVOL_NODEV) ? 1 : 0)
#define vol_unix_priv_enabled(vol) (((vol)->v_flags & AFPVOL_UNIX_PRIV) ? 1 : 0)
#define vol_unix_priv(vol) ((vol)->v_obj->afp_version >= 30 && vol_unix_priv_enabled(vol))
#define vol_umask(vol) (vol_unix_priv_enabled(vol) ? (vol)->v_umask : 0)
#define vol_dperm(vol) (vol_unix_priv_enabled(vol) ? (vol)->v_dperm : 0)
#define vol_fperm(vol) (vol_unix_priv_enabled(vol) ? (vol)->v_fperm : 0)
#define vol_inv_dots(vol) (((vol)->v_flags & AFPVOL_INV_DOTS) ? 1 : 0)
#define vol_syml_opt(vol) (((vol)->v_flags & AFPVOL_FOLLOWSYM) ? 0 : O_NOFOLLOW)
#define vol_chmod_opt(vol) (((vol)->v_flags & AFPVOL_CHMOD_PRESERVE_ACL) ? O_NETATALK_ACL : \
                            ((vol)->v_flags & AFPVOL_CHMOD_IGNORE) ? O_IGNORE : 0)

#endif
