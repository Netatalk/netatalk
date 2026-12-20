/*!
 * @file
 * @brief Operation table declarations for available Spotlight backends
 *
 * Declarations for pluggable Spotlight search backend ops instances.
 * Include this header wherever a backend ops pointer is needed.
 */

#ifndef SPOTLIGHT_BACKENDS_H
#define SPOTLIGHT_BACKENDS_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include <atalk/spotlight.h>

#ifdef SPOTLIGHT_BACKEND_CNID
extern const sl_backend_ops sl_cnid_ops;
#endif

#ifdef SPOTLIGHT_BACKEND_LOCALSEARCH
extern const sl_backend_ops sl_localsearch_ops;
#endif

#ifdef SPOTLIGHT_BACKEND_XAPIAN
/* the Spotlight state the master makes and sessions check */
#define SL_XAPIAN_STATE_ROOT _PATH_STATEDIR "spotlight"

extern const sl_backend_ops sl_xapian_ops;
extern int sl_xapian_state_dirs(const char *root, bool create, gid_t gid,
                                char *errbuf, size_t errlen);
#endif

#endif /* SPOTLIGHT_BACKENDS_H */
