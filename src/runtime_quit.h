// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef CACHYBORNE_RUNTIME_QUIT_H
#define CACHYBORNE_RUNTIME_QUIT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* Arm only after the player confirms our Exit to desktop question. */
void runtime_quit_confirmed(void);
void runtime_quit_cancel(void);
void runtime_quit_at_title(void);
/* Called after releasing the save-data mount lock. */
void runtime_quit_on_save_done(void);
int runtime_savedata_mounted(void);
/* Async-signal-safe external shutdown arming/request (SIGTERM/SIGHUP/SIGINT) and bounded save drain. */
void runtime_arm_shutdown(void);
int runtime_shutdown_armed(void);
void runtime_request_shutdown(void);
int runtime_shutdown_requested(void);
int runtime_wait_saves_for_shutdown(uint32_t timeout_ms);
#ifdef __cplusplus
}
#endif
#endif
