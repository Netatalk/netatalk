/*!
 * @file
 * @brief Shared socket, signal, module loading and event loop helpers
 */

#ifndef _ATALK_UTIL_H
#define _ATALK_UTIL_H 1

#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <bstrlib.h>

#include <netatalk/at.h>

#include <atalk/cnid.h>
#include <atalk/unicode.h>

#ifndef RLIM_MAX
/* Desired afpd fd budget: backs the full 0xffff refnum space at ~2 fds/fork
 * plus infra fds.  A target only; setlimits() probes down if the kernel says no. */
#define RLIM_MAX 133120
#endif

/* exit error codes */
#define EXITERR_CLNT 1  /*!< client related error */
#define EXITERR_CONF 2  /*!< error in config files/cmd line parameters */
#define EXITERR_SYS  3  /*!< local system error */
#define EXITERR_CLOSED 4  /*!< connection was immediately closed after TCP handshake */

/*! Print a SBT and exit */
#define AFP_PANIC(why) \
    do {                                            \
        netatalk_panic(why);                        \
        abort();                                    \
    } while(0)

#ifndef NDEBUG
/*! LOG assert errors */
#define AFP_ASSERT(b) \
    do {                                                                \
        if (!(b)) {                                                     \
            AFP_PANIC(#b);                                              \
        } \
    } while(0)
#else
#define AFP_ASSERT(b) do {} while(0)
#endif /* NDEBUG */

#ifndef MIN
#define MIN(a, b)  ((a) < (b) ? (a) : (b))
#endif

#ifndef MAX
#define MAX(a, b)  ((a) > (b) ? (a) : (b))
#endif

#define STRCMP(a,b,c) (strcmp(a,c) b 0)
#define ZERO_STRUCT(a) memset(&(a), 0, sizeof(a))
#define ZERO_STRUCTP(a) memset((a), 0, sizeof(a))

#ifdef WORDS_BIGENDIAN
#define hton64(x)       (x)
#else
#define hton64(x)       ((uint64_t) (htonl(((x) >> 32) & 0xffffffffLL)) | \
                         ((uint64_t) htonl(x) << 32))
#endif

#ifndef SAFE_FREE
#define SAFE_FREE(x) do { if ((x) != NULL) {free(x); x=NULL;} } while(0)
#endif

extern const int _diacasemap[], _dialowermap[];

extern char **getifacelist(void);
extern void freeifacelist(char **);

#define diatolower(x)     _dialowermap[(unsigned char) (x)]
#define diatoupper(x)     _diacasemap[(unsigned char) (x)]
#ifndef NO_DDP
extern int atalk_aton(char *, struct at_addr *);
#endif
extern void bprint(char *, int);
extern int strdiacasecmp(const char *, const char *);
extern int strndiacasecmp(const char *, const char *, size_t);
extern pid_t server_lock(char * /*program*/, char * /*file*/, int /*debug*/);
extern int check_lockfile(const char *program, const char *pidfile);
extern int create_lockfile(const char *program, const char *pidfile);
extern void fault_setup(void (*fn)(void *));
extern void fault_setup_thread(void);
extern void netatalk_panic(const char *why);
#define server_unlock(x)  (unlink(x))

#ifndef HAVE_DLFCN_H
extern void *mod_open(const char *);
extern void *mod_symbol(void *, const char *);
extern void mod_close(void *);
#define mod_error()      ""
#else /* ! HAVE_DLFCN_H */
#include <dlfcn.h>

#ifndef RTLD_NOW
#define RTLD_NOW 1
#endif /* ! RTLD_NOW */

#define mod_open(a)      dlopen(a, RTLD_NOW | RTLD_GLOBAL)

#define mod_symbol(a, b) dlsym(a, b)
#define mod_error()      dlerror()
#define mod_close(a)     dlclose(a)
#endif /* ! HAVE_DLFCN_H */

#ifndef strequal
#define strequal(a,b) (strcmp((a),(b)) == 0)
#endif

#define cfrombstr(b) ((char *)((b)->data))

/*! strip slashes from end of a bstring */
#define BSTRING_STRIP_SLASH(a)                      \
    do {                                            \
        while (bchar((a), blength(a) - 1) == '/')   \
            bdelete((a), blength(a) - 1, 1);        \
    } while (0);

/******************************************************************
 * locking.c
 ******************************************************************/

extern int lock_reg(int fd, int cmd, int type, off_t offest, int whence,
                    off_t len);
#define read_lock(fd, offset, whence, len) \
    lock_reg((fd), F_SETLK, F_RDLCK, (offset), (whence), (len))
#define write_lock(fd, offset, whence, len) \
    lock_reg((fd), F_SETLK, F_WRLCK, (offset), (whence), (len))
#define unlock(fd, offset, whence, len) \
    lock_reg((fd), F_SETLK, F_UNLCK, (offset), (whence), (len))

/******************************************************************
 * sigpipe.c
 ******************************************************************/

extern int atalk_sigpipe_init(void);
extern int atalk_sigpipe_readfd(void);
extern void atalk_sigpipe_notify(void);
extern int atalk_sigpipe_drain(void);
extern int atalk_sigpipe_wait(int fd, const volatile sig_atomic_t *ending);

/******************************************************************
 * socket.c
 ******************************************************************/

extern int setnonblock(int fd, int cmd);
extern ssize_t readt(int socket, void *data, const size_t length,
                     int setnonblocking, int timeout);
extern ssize_t writet(int socket, void *data, const size_t length,
                      int setnonblocking, int timeout);
extern const char *getip_string(const struct sockaddr *sa);
extern unsigned int getip_port(const struct sockaddr *sa);
extern void apply_ip_mask(struct sockaddr *ai, int maskbits);
extern int compare_ip(const struct sockaddr *sa1, const struct sockaddr *sa2);
extern int tokenize_ip_port(const char *ipurl, char **address, char **port);

/* Structures and functions dealing with dynamic pollfd arrays */

enum asev_fdtype {IPC_FD, LISTEN_FD, STATS_FD};

/*!
 * @brief atalk socket event data
 */
struct asev_data {
    enum asev_fdtype fdtype;  /*!< IPC fd or listening socket fd */
    void            *private; /*!< pointer to AFPconfig for listening socket and
                               * pointer to afp_child_t for IPC fd */
    int             protocol; /*!< protocol type ASP or DSI */
};

/*!
 * @brief atalk socket event
 */
struct asev {
    struct pollfd         *fdset; /*!< struct pollfd array for poll() */
    struct asev_data      *data;  /*!< associated array of data */
    int                    max;
    int                    used;
};

extern struct asev *asev_init(int max);
extern struct asev *asev_renew(struct asev *sev, int max);
extern void asev_free(struct asev *sev);
extern bool asev_add_fd(struct asev *sev, int fd, enum asev_fdtype fdtype,
                        void *private, int protocol);
extern bool asev_del_fd(struct asev *sev, int fd);

extern int send_fd(int sock, const void *data, size_t len, int fd,
                   int timeout);
extern ssize_t recv_with_fd(int sock, void *data, size_t len, int *fdp);
extern int recv_fd(int sock, void *data, size_t len, int timeout);

/******************************************************************
 * unix.c
 *****************************************************************/

extern const char *getcwdpath(void);
extern const char *fullpathname(const char *);
extern char *stripped_slashes_basename(char *p);
extern void strip_trailing_slashes(char *path);
extern int become_owner(uid_t uid, gid_t *egid);
extern void unbecome_owner(gid_t egid);
extern char *shell_quote(const char *s);
extern void randombytes(void *buf, int n);
extern int daemonize(void);
extern void closeall(int fd);
extern char *realpath_safe(const char *path);
extern const char *basename_safe(const char *path);
extern char *strtok_quote(char *s, const char *delim);
extern const char *tmpdir(void);
extern time_t coarse_time(void);
extern long long monotonic_ms(void);
extern int safe_atoi(const char *str, const char *param_name,
                     int min_val, int max_val, int default_val);

extern int ochdir(const char *dir, int options, int rootfd, const char *root);
extern int ochdir_root(const char *root);
extern int path_has_dot_component(const char *path, int dot);
extern int path_ignores_case(const char *path);
extern int path_probe_case(const char *dir);
extern int ascii_tolower(int c);
extern int path_at_or_below(const char *path, const char *dir);
extern int ostat(const char *path, struct stat *buf, int options);
extern int ostatat(int dirfd, const char *path, struct stat *st, int options);
extern int ochown(const char *path, uid_t owner, gid_t group, int options);
extern int ochmod(char *path, mode_t mode, const struct stat *st, int options);
extern int ofchmod(int fd, mode_t mode, int options);

/******************************************************************
 * cnid.c
 *****************************************************************/

extern bstring rel_path_in_vol(const char *path, const char *volpath);
extern cnid_t cnid_for_path(struct _cnid_db *cdb, const char *volpath,
                            const char *path, cnid_t *did);
extern char *uuid_strip_dashes(const char *uuid);

/******************************************************************
 * gettok.c
 *****************************************************************/

extern void initline(int, char *);
extern int  parseline(int, char *);

/******************************************************************
 * pathconv.c
 *****************************************************************/

extern char *convert_utf8_to_mac(const struct vol *vol, const char *upath);

#endif  /* _ATALK_UTIL_H */
