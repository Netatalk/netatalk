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

/* Descriptors passed to a session; a message without one is a refusal */
#define IPC_PASS_HANDOFF     1  /*!< the new session's end of a reconnect pair */
#define IPC_PASS_TAKEOVER    2  /*!< the old session's end of that pair */

struct ipc_pass {
    uint16_t kind;       /*!< one of the IPC_PASS_* values */
    uint16_t requestID;  /*!< of the reconnect request, for IPC_PASS_TAKEOVER */
};

/* One side's ends of a session's channels */
struct ipc_ends {
    int ipc;   /*!< messages from the session */
    int pass;  /*!< descriptors for the session */
    int hint;  /*!< cache hints for the session */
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

extern int  ipc_channels_open(struct ipc_ends *own, struct ipc_ends *session);
extern void ipc_ends_close(const struct ipc_ends *ends);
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
