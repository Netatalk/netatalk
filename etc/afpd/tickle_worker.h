/*!
 * @file
 * @brief AFP session tickle worker interface
 */

#ifndef TICKLE_WORKER_H
#define TICKLE_WORKER_H

#include <stdint.h>

#include <atalk/afp.h>
#include <atalk/dsi.h>

extern void tw_init(DSI *dsi, int tickleval);
extern void tw_command_start(uint8_t function);
extern void tw_command_end(void);
extern int  tw_attention(void *dsi, AFPUserBytes flags);

#endif /* TICKLE_WORKER_H */
