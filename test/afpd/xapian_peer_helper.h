/*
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
 * @brief Forked-peer lock helpers for Xapian Spotlight component tests
 */

#ifndef XAPIAN_PEER_HELPER_H
#define XAPIAN_PEER_HELPER_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/*! A forked helper process holding a Xapian writer or maintenance lock */
struct xapian_peer {
    pid_t pid;
    int to_child;
    int from_child;
};

int xapian_peer_hold_writer(struct xapian_peer *p, const char *db_path);
int xapian_peer_hold_maint_lock(struct xapian_peer *p,
                                const char *vol_state_dir);
int xapian_peer_try_maint_lock(const char *vol_state_dir);
void xapian_peer_release(struct xapian_peer *p);

#ifdef __cplusplus
}
#endif

#endif /* XAPIAN_PEER_HELPER_H */
