/*!
 * @file
 * @brief AFP session tickle thread interface
 */

#ifndef TICKLE_WORKER_H
#define TICKLE_WORKER_H

#include <atalk/dsi.h>

extern void tw_init(DSI *dsi);
extern void tw_busy_tickle_on(void);
extern void tw_busy_tickle_off(void);

#endif /* TICKLE_WORKER_H */
