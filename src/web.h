/* WEB: a text browser of the native shell, through the USB modem */
#ifndef WEB_H
#define WEB_H

#include "netdrv.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Returns the ERRORLEVEL */
int web_command(const struct netdrv_shell *shell, char *args);

#ifdef __cplusplus
}
#endif

#endif
