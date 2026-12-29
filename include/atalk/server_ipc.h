/*!
 * @file
 * @brief Parent and child IPC message types and cache hint interface
 */

#ifndef ATALK_SERVER_IPC_H
#define ATALK_SERVER_IPC_H

#include <stdint.h>

#include <atalk/cnid.h>
#include <atalk/globals.h>
#include <atalk/server_child.h>

/* IPC wire format constants — moved from server_ipc.c so receivers (Eg dircache.c)
 * can parse the wire format. 14-byte header: cmd(2) + pid(4) + uid(4) + len(4) */
#define IPC_HEADERLEN  14
#define IPC_MAXMSGSIZE 90

/* Remember to add IPC commands to server_ipc.c:ipc_cmd_str[] */
#define IPC_DISCOLDSESSION   0
#define IPC_GETSESSION       1
#define IPC_STATE            2  /*!< pass AFP session state */
#define IPC_VOLUMES          3  /*!< pass list of open volumes */
#define IPC_LOGINDONE        4
#define IPC_CACHE_HINT       5  /*!< Cross-process dircache invalidation hint */
#define IPC_SESSIONTOKEN     6  /*!< pass opaque reconnect token */
#define IPC_CHANGEPW         7  /*!< ask for a password change's socket */

/* What the main process passes a session over its descriptor socket: a struct
 * ipc_pass with the descriptor it names, or with none for a refusal */
#define IPC_PASS_HANDOFF     1  /*!< a reconnect's new session: its end of a
                                     pair to the old session */
#define IPC_PASS_TAKEOVER    2  /*!< the old session's end of that pair */
#define IPC_PASS_CHANGEPW    3  /*!< the session's end of its helper's socket */

struct ipc_pass {
    uint16_t kind;       /*!< one of the IPC_PASS_* values */
    uint16_t requestID;  /*!< for IPC_PASS_TAKEOVER, the reconnect request's
                              ID as the request carried it */
};

/* A session's channels with the main process: a message pipe, a socket pair
 * for the descriptors the main process passes, and the hint pipe */
struct ipc_channels {
    int ipc[2];   /*!< [0] the main process reads, [1] the session writes */
    int pass[2];  /*!< [0] the main process's end, [1] the session's */
    int hint[2];  /*!< [0] the session reads, [1] the main process writes */
};

/* Cache hint types — carried in struct ipc_cache_hint_payload.event */
#define CACHE_HINT_REFRESH          0  /*!< ostat + dir_modify(DCMOD_STAT) */
#define CACHE_HINT_DELETE           1  /*!< direct dir_remove() by CNID */
#define CACHE_HINT_DELETE_CHILDREN  2  /*!< dircache_remove_children() + remove/refresh parent */
#define CACHE_HINT_VOLUME_RESET     3  /*!< volume CNID table reset; cnid carries cnid_volume_tag() */
#define CACHE_HINT_COUNT            4  /*!< number of CACHE_HINT_* event types */

/* Hint payload — sent inside standard IPC wire header framing.
 * Packed to guarantee sizeof == 8. vid and cnid in network byte order. */
struct __attribute__((packed)) ipc_cache_hint_payload {
    uint8_t   event;       /* Hint type: one of the CACHE_HINT_* values */
    uint8_t   reserved;    /* Alignment padding (could be version field in future) */
    uint16_t  vid;         /* Volume ID — network byte order (matches vol->v_vid) */
    cnid_t    cnid;        /* CNID of affected file/dir — network byte order */
};

_Static_assert(sizeof(struct ipc_cache_hint_payload) == 8,
               "Hint payload must be exactly 8 bytes");

/* Every event is validated against CACHE_HINT_COUNT, then used as an index */
_Static_assert(CACHE_HINT_REFRESH < CACHE_HINT_COUNT
               && CACHE_HINT_DELETE < CACHE_HINT_COUNT
               && CACHE_HINT_DELETE_CHILDREN < CACHE_HINT_COUNT
               && CACHE_HINT_VOLUME_RESET < CACHE_HINT_COUNT,
               "CACHE_HINT_COUNT must cover every CACHE_HINT_* value");

/* Hint buffer capacity; a full buffer is due at once */
#define HINT_BUF_SIZE           128

/* Longest a buffered hint waits for its batch to go out */
#define HINT_FLUSH_INTERVAL_MS  50

extern int  ipc_channels_open(struct ipc_channels *ch);
extern void ipc_channels_close(struct ipc_channels *ch);
extern int  ipc_pass(int sock, uint16_t kind, uint16_t requestID, int fd);
extern int  ipc_passed(const AFPObj *obj, uint16_t kind, uint16_t *requestID,
                       bool wait);
extern int ipc_server_read(server_child_t *children, afp_child_t *child);
extern int ipc_child_write(AFPObj *obj, uint16_t command, size_t len,
                           const void *token);
extern int ipc_child_state(AFPObj *obj, uint16_t state);

extern int ipc_send_cache_hint(const AFPObj *obj, uint16_t vid, cnid_t cnid,
                               uint8_t event);
extern unsigned long long ipc_get_hints_sent(void);
extern unsigned long long ipc_get_hints_dropped(void);

/* Poll-driven hint flush API (parent-side only, single-threaded) */
extern int  hint_flush_pending(server_child_t *children);
extern int  hint_flush_timeout(void);

#endif /* ATALK_SERVER_IPC_H */
