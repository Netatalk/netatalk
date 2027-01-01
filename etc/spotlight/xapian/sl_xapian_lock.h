/*
 * Interprocess maintenance lock for the Spotlight Xapian backend.
 *
 * Copyright (C) 2026 Daniel Markstedt <daniel@mindani.net>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, see <https://www.gnu.org/licenses/>.
 */

/*!
 * @file
 * @brief Per-volume interprocess maintenance lock for Xapian index ownership
 */

#ifndef SL_XAPIAN_LOCK_H
#define SL_XAPIAN_LOCK_H

#include <stddef.h>

#include "etc/spotlight/xapian/sl_xapian.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! Handle for an acquired per-volume Xapian maintenance lock */
typedef struct sl_xapian_lock {
    int fd; /*!< Open descriptor holding the lock, or -1 when released */
} sl_xapian_lock_t;

#define SL_XAPIAN_LOCK_INIT { .fd = -1 }

sl_xapian_status_t sl_xapian_lock_try(const char *vol_state_dir,
                                      sl_xapian_lock_t *lock,
                                      char *errbuf,
                                      size_t errlen);
void sl_xapian_lock_release(sl_xapian_lock_t *lock);
const char *sl_xapian_lock_mechanism(void);

#ifdef __cplusplus
}
#endif

#endif /* SL_XAPIAN_LOCK_H */
