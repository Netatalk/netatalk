/*
 * Copyright (C) 2026 Andy Lemin (andylemin)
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
 * @brief Fork lifetime and file locking component test entry points
 */

#ifndef SUBTESTS_LOCK_H
#define SUBTESTS_LOCK_H

#include <atalk/volume.h>

extern int utest_faultinject_selftest(const struct vol *vol);
extern int utest_openfork_no_fd_leak(const struct vol *vol);
extern int utest_shared_adouble_refcount_balance(const struct vol *vol);
extern int utest_adclose_underflow_aborts(const struct vol *vol);
extern int utest_ro_retry_strips_destructive_flags(const struct vol *vol);
extern int utest_ad2openflags_accmode(const struct vol *vol);
extern int utest_check_of_v2_meta_ro_retry(struct vol *vol);
extern int utest_v2_meta_ro_retry_no_probe(struct vol *vol);
extern int utest_check_of_fifo_refused(const struct vol *vol);
extern int utest_check_of_lease_retry(const struct vol *vol);
extern int utest_lease_retry_fifo_swap(const struct vol *vol);
extern int utest_delete_inhibit_fifo_without_ea(const struct vol *vol);
extern int utest_delete_fifo_does_not_block(const struct vol *vol);

extern int utest_testlock_range_clamp(const struct vol *vol);
extern int utest_testlock_whole(const struct vol *vol);
extern int utest_testlock_range_no_self_report(const struct vol *vol);
extern int utest_testlock_range_wrlck_sees_rdlck(const struct vol *vol);
extern int utest_of_get_locks_contract(const struct vol *vol);
extern int utest_of_get_locks_fastpath(const struct vol *vol);
extern int utest_of_get_locks_failclosed(const struct vol *vol);
extern int utest_deletefile_quirk_hazard(const struct vol *vol);
extern int utest_deletefile_quirk(struct vol *vol);
extern int utest_deletefile_nodelete(const struct vol *vol);

extern int utest_shared_rlock(const struct vol *vol);
extern int utest_overlap_strand(const struct vol *vol);
extern int utest_freelock_unlck_fail_logs(const struct vol *vol);
extern int utest_fork_setmode_fdeny(const struct vol *vol);
extern int utest_of_alloc_fifo(struct vol *vol);
extern int utest_of_breakdown(struct vol *vol);
extern int utest_tmplock_whole_file_meets_every_lock(const struct vol *vol);
extern int utest_departing_fork_frees_its_own_bytes(const struct vol *vol);
extern int utest_band_slot_overlap_released_per_fork(const struct vol *vol);

#endif /* SUBTESTS_LOCK_H */
