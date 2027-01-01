/*
 * C wrapper boundary for the Spotlight Xapian backend.
 *
 * The implementation is C++ because libxapian exposes a C++ API.  All
 * functions here catch C++ exceptions before returning to C callers.
 *
 * The indexes live in a directory that only their owner, root, can enter.
 * The wrapper makes every libxapian call as that owner and reads the files
 * it indexes as the session; the C side provides the owner switch.
 */

/*!
 * @file
 * @brief Xapian index maintenance and Spotlight query interface
 */

#ifndef SL_XAPIAN_H
#define SL_XAPIAN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifndef __cplusplus
#include <atalk/spotlight.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/*! Result codes returned across the C/C++ Xapian boundary */
typedef enum {
    SL_XAPIAN_OK = 0,
    SL_XAPIAN_BUSY = 1,
    SL_XAPIAN_PARTIAL = 2,
    SL_XAPIAN_NOT_READY = 3,
    SL_XAPIAN_IDENTITY_MISMATCH = 4,
    SL_XAPIAN_ERROR = -1
} sl_xapian_status_t;

/*! Coverage state recorded on a completed baseline scan */
typedef enum {
    SL_XAPIAN_COVERAGE_NONE = 0,
    SL_XAPIAN_COVERAGE_PARTIAL = 1,
    SL_XAPIAN_COVERAGE_COMPLETE = 2
} sl_xapian_coverage_t;

/*! Shared metadata snapshot read from a volume's Xapian database */
typedef struct sl_xapian_index_info {
    bool has_baseline;
    bool identity_mismatch;
    sl_xapian_coverage_t coverage;
    uint64_t generation;
    time_t last_scan_time;
    uint64_t root_dev;
    uint64_t root_ino;
    bool has_root_id;
} sl_xapian_index_info_t;

/*! Optional fault-injection hooks (NULL/0 in production, used by tests) */
typedef struct sl_xapian_fault_hooks {
    void (*before_commit)(void *ctx);
    void (*after_commit_before_ack)(void *ctx);
    void *hook_ctx;
    const char *walk_fail_suffix;
    int walk_fail_errno;
    int publish_fail_errno;
    int fsync_fail_errno;
} sl_xapian_fault_hooks_t;

typedef struct sl_xapian_writer sl_xapian_writer_t;
typedef bool (*sl_xapian_path_filter_fn)(const char *path, void *ctx);

void sl_xapian_become_index_owner(void);
void sl_xapian_unbecome_index_owner(void);
void sl_xapian_set_fault_hooks(const sl_xapian_fault_hooks_t *hooks);
const sl_xapian_fault_hooks_t *sl_xapian_get_fault_hooks(void);

/* Read-only inspection and queries */
sl_xapian_status_t sl_xapian_inspect_index(const char *db_path,
                                           const char *volume_path,
                                           const char *volume_uuid,
                                           sl_xapian_index_info_t *info,
                                           char *errbuf,
                                           size_t errlen);
int sl_xapian_index_belongs_to(const char *db_path,
                               const char *volume_path,
                               const char *volume_uuid);
sl_xapian_status_t sl_xapian_query(const char *db_path,
                                   const char *scope,
                                   const char *qstring,
                                   size_t offset,
                                   size_t limit,
                                   sl_xapian_path_filter_fn filter_cb,
                                   void *filter_ctx,
                                   char ***paths,
                                   size_t *count,
                                   int *more,
                                   char *errbuf,
                                   size_t errlen);

/* Writer-scoped transactional mutation API */
sl_xapian_status_t sl_xapian_writer_open(const char *db_path,
                                         const char *volume_path,
                                         const char *volume_uuid,
                                         bool create_if_missing,
                                         sl_xapian_writer_t **writer_out,
                                         char *errbuf,
                                         size_t errlen);
sl_xapian_status_t sl_xapian_writer_upsert_path(sl_xapian_writer_t *writer,
                                                const char *path,
                                                char *errbuf,
                                                size_t errlen);
sl_xapian_status_t sl_xapian_writer_delete_path(sl_xapian_writer_t *writer,
                                                const char *path,
                                                char *errbuf,
                                                size_t errlen);
sl_xapian_status_t sl_xapian_writer_delete_prefix(sl_xapian_writer_t *writer,
                                                  const char *path,
                                                  char *errbuf,
                                                  size_t errlen);
sl_xapian_status_t sl_xapian_writer_move_file(sl_xapian_writer_t *writer,
                                              const char *oldpath,
                                              const char *newpath,
                                              char *errbuf,
                                              size_t errlen);
sl_xapian_status_t sl_xapian_writer_move_dir(sl_xapian_writer_t *writer,
                                             const char *oldpath,
                                             const char *newpath,
                                             char *errbuf,
                                             size_t errlen);
sl_xapian_status_t sl_xapian_writer_reconcile(sl_xapian_writer_t *writer,
                                              bool *partial_out,
                                              char *errbuf,
                                              size_t errlen);
sl_xapian_status_t sl_xapian_writer_commit(sl_xapian_writer_t *writer,
                                           char *errbuf,
                                           size_t errlen);
void sl_xapian_writer_close(sl_xapian_writer_t *writer);

int sl_xapian_cleanup_stale_index_at(const char *index_root,
                                     const char *db_id,
                                     const char *volume_path,
                                     const char *volume_uuid);
void sl_xapian_free_paths(char **paths, size_t count);

#ifndef __cplusplus
/* Coordinated per-volume maintenance engine (used by sl_xapian.c and tests) */
sl_xapian_status_t sl_xapian_engine_ensure_ready(const char *vol_state_dir,
                                                 const char *volume_path,
                                                 const char *volume_uuid,
                                                 bool multi_protocol,
                                                 time_t scan_age_sec,
                                                 time_t retry_interval_sec,
                                                 unsigned int init_wait_ms,
                                                 char *errbuf,
                                                 size_t errlen);
sl_xapian_status_t sl_xapian_engine_event(const char *vol_state_dir,
                                          const char *volume_path,
                                          const char *volume_uuid,
                                          sl_index_event_t event,
                                          const char *path,
                                          const char *oldpath,
                                          char *errbuf,
                                          size_t errlen);
sl_xapian_status_t sl_xapian_engine_query(const char *vol_state_dir,
                                          const char *volume_path,
                                          const char *volume_uuid,
                                          bool multi_protocol,
                                          const char *scope,
                                          const char *qstring,
                                          size_t offset,
                                          size_t limit,
                                          sl_xapian_path_filter_fn filter_cb,
                                          void *filter_ctx,
                                          char ***paths,
                                          size_t *count,
                                          int *more,
                                          char *errbuf,
                                          size_t errlen);
#endif

#ifdef __cplusplus
}
#endif

#endif /* SL_XAPIAN_H */
