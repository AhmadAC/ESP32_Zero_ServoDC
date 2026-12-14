#pragma once
// Text command interpreter shared by: BLE UART (web app), serial console, joystick buttons.
// All commands are executed on ONE task, so configuration changes never race.

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*cmd_reply_fn)(void *ctx, const char *line);

void cmd_init(void);

// Queue a command line. `fn` may be NULL (no replies wanted). Returns false if the queue is full.
bool cmd_post(const char *line, cmd_reply_fn fn, void *ctx);

#ifdef __cplusplus
}
#endif
