/*
 * Copyright (C) 1990,1993 Regents of The University of Michigan.
 * All Rights Reserved.  See COPYRIGHT.
 */

/*!
 * @file
 * @brief AFP server options, session state and transport callback types
 */

#ifndef AFPD_GLOBALS_H
#define AFPD_GLOBALS_H 1

#include <grp.h>
#ifdef HAVE_INIPARSER_INIPARSER_H
#include <iniparser/iniparser.h>
#else
#include <iniparser.h>
#endif
#include <netdb.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/param.h>
#include <sys/types.h>

#include <netatalk/at.h>
#include <atalk/afp.h>
#include <atalk/compat.h>
#include <atalk/uam.h>
#include <atalk/unicode.h>

#ifdef WITH_DTRACE
#include <atalk/afp_dtrace.h>
#else
/* List of empty dtrace macros */
#define AFP_AFPFUNC_START(a,b)
#define AFP_AFPFUNC_DONE(a, b)
#define AFP_CNID_START(a)
#define AFP_CNID_DONE()
#define AFP_READ_START(a)
#define AFP_READ_DONE()
#define AFP_WRITE_START(a)
#define AFP_WRITE_DONE()
#endif

/* #define DOSFILELEN 12 */             /* Type1, DOS-compat*/
#define MACFILELEN 31                   /*!< Type2, HFS-compat */
#define UTF8FILELEN_EARLY 255           /*!< Type3, early Mac OS X 10.0-10.4.? */
/* #define UTF8FILELEN_NAME_MAX 765 */  /* Type3, 10.4.?- , getconf NAME_MAX */
/* #define UTF8FILELEN_SPEC 0xFFFF */   /* Type3, spec on document */
/* #define HFSPLUSFILELEN 510 */        /* HFS+ spec, 510byte = 255codepoint */

#define MAXUSERLEN 256
#define MAXOPTLEN 256

#define CNID_PATH_OVERHEAD 12  /* CNID protocol header size for path resolution */
#define CNID_MAX_PATH_LEN (CNID_PATH_OVERHEAD + MAXPATHLEN + 1)  /* Maximum path length for CNID operations */

#define DEFAULT_DIRCACHE_SIZE 65536    /*!< default 'dircache size' (entries) */

/* Directory cache validation settings */
#define DEFAULT_DIRCACHE_VALIDATION_FREQ    100   /*!< Validate every Nth access; multi protocol defaults this to 1 */
#define DIRCACHE_VALIDATION_FREQ_MIN        1     /*!< Validate on every access */
#define DIRCACHE_VALIDATION_FREQ_MAX        100   /*!< Validate every 100th access */

/* 'splice size' bounds and default, in bytes */
#define DEFAULT_SPLICE_SIZE (1024 * 1024)
#define SPLICE_SIZE_MIN     4096
#define SPLICE_SIZE_MAX     (8 * 1024 * 1024)

#define OPTION_DEBUG         (1 << 0)
#define OPTION_SERVERNOTIF   (1 << 2)
#define OPTION_NOSENDFILE    (1 << 3)
#define OPTION_VETOMSG       (1 << 4) /*!< whether to send an AFP message for veto file access */
#define OPTION_STRICT_LOCKING (1 << 5)  /*!< per-IO POSIX byte-range data locks on FPRead/FPWrite (default: no) */
#define OPTION_ANNOUNCESSH   (1 << 6)
#define OPTION_UUID          (1 << 7)
#define OPTION_ACL2MACCESS   (1 << 8)
#define OPTION_NOZEROCONF    (1 << 9)
#define OPTION_ACL2MODE      (1 << 10)
#define OPTION_SHARE_RESERV  (1 << 11) /*!< whether to use Solaris fcntl F_SHARE locks */
#define OPTION_AFPSTATS      (1 << 12) /*!< whether to expose afpstats Unix socket */
#define OPTION_SPOTLIGHT     (1 << 13) /*!< whether to initialize Spotlight support */
#define OPTION_SPOTLIGHT_VOL (1 << 14) /*!< whether spotlight shall be enabled by default for volumes */
#define OPTION_RECVFILE      (1 << 15)
#define OPTION_SPOTLIGHT_EXPR (1 << 16) /*!< whether to allow Spotlight logic expressions */
#define OPTION_DDP     (1 << 17) /*!< whether to allow connections via appletalk/ddp */
#define OPTION_VALID_SHELLCHECK (1 << 18) /*!< whether to check for valid login shell */
#define OPTION_SINGLEUSER   (1 << 19) /*!< single-user server without root privileges */
#define OPTION_USER_STATE   (1 << 20) /*!< root reads a user's state files */

#define PASSWD_NONE     0
#define PASSWD_SET     (1 << 0)
#define PASSWD_NOSAVE  (1 << 1)
#define PASSWD_ALL     (PASSWD_SET | PASSWD_NOSAVE)

#define IS_AFP_SESSION(obj) (((obj)->dsi && (obj)->dsi->serversock == -1) || ((obj)->Type))

struct DSI;

#define AFPOBJ_TMPSIZ (MAXPATHLEN)

struct afp_volume_name {
    time_t     mtime;
    int        loaded;
};

/* Tier 2: Resource Fork data cache hard caps (in KB) */
#define RFORK_BUDGET_MAX_KB   (10 * 1024 * 1024)   /*!< Hard cap: 10 GB in KB */
#define RFORK_ENTRY_MAX_KB    (10 * 1024)           /*!< Hard cap: 10 MB in KB */

/* 'spotlight results limit' default; 0 removes the limit for every backend */
#define SPOTLIGHT_RESULTS_LIMIT_DEFAULT 10000
/* Floor for a nonzero limit: cnid_find()'s minimum result buffer */
#define SPOTLIGHT_RESULTS_LIMIT_MIN     100

/*
 * Upper bound on a nonzero limit. Keeps the value clear of the 32-bit
 * match counts the Xapian API uses. Use 0 for unlimited instead.
 */
#define SPOTLIGHT_RESULTS_LIMIT_MAX     16000000

struct afp_options {
    int connections;            /*!< Maximum number of possible AFP connections */
    int tickleval;
    int timeout;
    int flags;
    int dircachesize;
    int dircache_mode;          /*!< Directory cache mode: 0=LRU, 1=ARC */
    int dircache_validation_freq;    /*!< Validate every Nth access (default 100) */
    int dircache_rfork_budget;   /*!< Total rfork cache memory budget (KB, 0=disabled) */
    int dircache_rfork_maxentry; /*!< Max rfork size to cache per entry (KB) */
    int strict_locking_explicit; /*!< operator set strict locking (multi protocol changes defaults only) */
    int dircache_validation_freq_explicit; /*!< operator set dircache validation freq */
    int dircache_rfork_budget_explicit;    /*!< operator set dircache rfork budget */
    int sleep;                  /*!< Maximum time allowed to sleep (in tickles) */
    int disconnected;           /*!< Maximum time in disconnected state (in tickles) */
#ifdef WITH_FCE
    int fce_fmodwait;           /*!< number of seconds FCE file mod events are put on hold */
    int fce_sendwait;           /*!< number of ms to wait between udp event sending */
    int fce_version;            /*!< FCE packet version, 1 or 2 */
    char *fce_ign_names;        /*!< fce ignore names option */
    char *fce_ign_directories;  /*!< fce ignore directories option */
    char *fce_notify_script;    /*!< fce notify script option */
#endif /* WITH_FCE */
    unsigned int tcp_sndbuf, tcp_rcvbuf;
    unsigned char passwdbits, passwdminlen;
    uint32_t server_quantum;
    int dsireadbuf; /*!< scale factor for sizefof(dsi->buffer) = server_quantum * dsireadbuf */
    char *hostname;
    char *zone;
#ifndef NO_DDP
    struct at_addr ddpaddr;
#endif
    char *listen, *interfaces, *port;
    char *configfile;
    char *uampath, *fqdn;
    char *sigconffile;
    char *uuidconf;
    char *guest, *loginmesg, *keyfile, *srpverifierpath, *extmapfile;
    char *uamlist;
    char *signatureopt;
    unsigned char signature[16];
    char *k5service, *k5realm, *k5keytab;
    size_t k5principal_buflen;
    char *k5principal;
    char *unixcodepage, *maccodepage, *volcodepage;
    charset_t maccharset, unixcharset;
    mode_t umask;
    mode_t save_mask;
    bool afpstats_group;
    gid_t afpstats_gid;
    gid_t netatalk_gid; /*!< the sessions' group, owner of the shared volumes'
                             state; -1 for none */
    bool force_user;
    uid_t force_uid;
    bool force_group;
    gid_t force_gid;
    int    volnamelen;
    /* default value for winbind authentication */
    char *ntdomain, *ntseparator, *addomain;
    char *logconfig;
    char *logfile;
    bool log_us_timestamp;
    char *legacyicon;
    char *mimicmodel;
    char *servername;
    char *ignored_attr;
    int  splice_size;
    char *cnid_mysql_host;
    char *cnid_mysql_user;
    char *cnid_mysql_pw;
    char *cnid_mysql_db;
    struct afp_volume_name volfile;
    uint64_t spotlight_results_limit;
};

typedef struct AFPObj {
    char *cmdlineconfigfile;
    int cmdlineflags;
    int proto;
    const void *signature;
    struct DSI *dsi;
    void *handle;
#ifndef NO_DDP
    int fd;
    int statuslen;
    char aspstatus[1400];
#endif /* NO_DDP */
    struct afp_options options;
    char *Obj, *Type, *Zone;
    dictionary *iniconfig;
    char username[MAXUSERLEN];
    /* to prevent confusion, only use these in afp_* calls */
    char oldtmp[AFPOBJ_TMPSIZ + 1], newtmp[AFPOBJ_TMPSIZ + 1];
    void *uam_cookie; /*!< cookie for uams */
    struct session_info  sinfo;
    uid_t uid;  /*!< client login user id */
    uid_t euid; /*!< client effective process user id */
    pid_t pid;  /*!< the session's pid: its root parent's once a worker serves */
    int ipc_fd; /*!< pipe write/child end for IPC messages to the afpd parent */
    int pass_fd; /*!< child end of the descriptor socket, shut for sending */
    int hint_fd; /*!< pipe read/child end for receiving cache hints from parent */
    volatile sig_atomic_t *ending; /*!< set by the termination handler */
    gid_t *groups;
    int ngroups;
    int afp_version;
    int cnx_cnt, cnx_max;
    int vols_skipped; /*!< volume sections the last load_afp_conf_vols() could not turn into volumes */
    /* Functions */
    void (*logout)(void);
    void (*exit)(int);
    int (*reply)(void *, int);
    int (*attention)(void *, AFPUserBytes);
    void *sl_ctx; /*!< opaque handle for the active search backend */
} AFPObj;

/*! typedef for AFP functions handlers */
typedef int (*AFPCmd)(AFPObj *obj, char *ibuf, size_t ibuflen, char *rbuf,
                      size_t *rbuflen);

/* Global variables */
extern AFPObj             *AFPobj;
extern int                afp_version;
extern int                afp_errno;
extern unsigned char      nologin;
extern struct dir         *curdir;
extern char               getwdbuf[];
extern struct afp_options default_options;

extern int  get_afp_errno(const int param);
extern void afp_options_init(struct afp_options *);
extern void afp_options_parse_cmdline(AFPObj *obj, int ac, char **av);
extern int setmessage(const char *);
extern void readmessage(AFPObj *);

#ifndef NO_DDP
extern void afp_over_asp(AFPObj *);
#endif /* NO_DDP */
extern void afp_over_dsi(AFPObj *);
extern void afp_over_dsi_sighandlers(AFPObj *obj);
extern void afp_dsi_end(AFPObj *obj);
#endif /* globals.h */
