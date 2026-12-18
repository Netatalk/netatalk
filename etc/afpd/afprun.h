/*!
 * @file
 * @brief Run preexec, postexec and FCE notify as the session's user
 */

#ifndef AFPD_AFPRUN_H
#define AFPD_AFPRUN_H

#include <signal.h>
#include <stdint.h>

/* the most bytes of a command a worker hands its watching parent */
#define AFPRUN_CMD_MAX 65536

/* a worker's request to its watching parent, which the command's bytes
 * follow; with wait set the parent answers with an int32_t exit status */
struct afprun_request {
    uint32_t len;
    uint32_t wait;
};

extern void afprun_via(int fd, const volatile sig_atomic_t *ending);
extern int  afprun(char *cmd, int *outfd);
extern int  afprun_bg(char *cmd);
extern void afprun_exec(const char *cmd);

#endif /* AFPD_AFPRUN_H */
