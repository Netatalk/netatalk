/*
 * Persistent recovery request queue for the Spotlight Xapian backend.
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
 * @brief Persistent per-volume pending/claimed recovery requests and state
 */

#ifndef SL_XAPIAN_QUEUE_H
#define SL_XAPIAN_QUEUE_H

#include <stdbool.h>
#include <stddef.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SL_XAPIAN_PRODUCER_ID_LEN 33 /* 32 hex chars + NUL (128-bit random) */

/*! Claimed batch list owned by a single maintenance lock holder */
typedef struct sl_xapian_claim {
    char **batches;      /*!< Names of claimed/batch-* subdirectories */
    size_t count;        /*!< Number of batches claimed */
    bool had_abandoned;  /*!< True if an earlier owner left a claimed batch */
} sl_xapian_claim_t;

void sl_xapian_get_producer_id(char out[SL_XAPIAN_PRODUCER_ID_LEN]);
int sl_xapian_queue_publish(const char *vol_state_dir,
                            char *errbuf,
                            size_t errlen);
bool sl_xapian_queue_has_work(const char *vol_state_dir);
int sl_xapian_queue_claim(const char *vol_state_dir,
                          sl_xapian_claim_t *claim,
                          char *errbuf,
                          size_t errlen);
int sl_xapian_queue_ack(const char *vol_state_dir,
                        sl_xapian_claim_t *claim,
                        char *errbuf,
                        size_t errlen);
void sl_xapian_claim_free(sl_xapian_claim_t *claim);

int sl_xapian_state_record_failure(const char *vol_state_dir, time_t when);
int sl_xapian_state_clear_failure(const char *vol_state_dir);
time_t sl_xapian_state_last_failure(const char *vol_state_dir);

#ifdef __cplusplus
}
#endif

#endif /* SL_XAPIAN_QUEUE_H */
