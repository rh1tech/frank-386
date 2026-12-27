/*
 * Network for DOS programs through the USB modem: a packet driver at INT 60h
 * and the commands WIFI, PING and WGET of the native shell. WEB is in web.c, the
 * interface for programs in net_api.c.
 */
#ifndef NETDRV_H
#define NETDRV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "../apps/api/dos_net.h"

#ifdef __cplusplus
extern "C" {
#endif

struct CPU;

/* PSRAM for the driver's queues and state, reserved together with the modem's
 * receive ring. Without it there is no driver. */
#define NETDRV_MEMORY_SIZE (16u * 1024u)
void netdrv_set_memory(void *memory);

/* The driver has the modem: netdrv_service() is to be called with the devices */
extern volatile bool netdrv_active;
void netdrv_service(void);

/* The machine is reset */
void netdrv_reset(void);

/* The memory of a DOS process is freed, its receivers with it */
void netdrv_process_end(uint16_t psp);

struct netdrv_clock {
    uint16_t year;
    uint8_t month, day, hour, minute, second, hundredth;
};

/* What the commands need from the shell */
struct netdrv_shell {
    void *context;
    void (*print)(void *context, const char *text);
    /* Lets the devices run; true when the user wants to stop */
    bool (*wait)(void *context);
    /* Local date and time for DOS */
    bool (*set_clock)(void *context, const struct netdrv_clock *clock);
    const char *time_zone;              /* the variable TZ, or NULL */
    /* Files of DOS: a handle or a number of bytes, less than 0 after an error */
    int (*open)(void *context, const char *name, bool create);
    int (*read)(void *context, int handle, void *data, uint32_t len);
    int (*write)(void *context, int handle, const void *data, uint32_t len);
    void (*close)(void *context, int handle);
    void (*remove)(void *context, const char *name);
    /* For WEB: lets the devices run, then a key as INT 16h/AH=0 gives it, or 0 */
    uint16_t (*key)(void *context);
    /* INT 10h with these registers */
    void (*video)(void *context, uint16_t ax, uint16_t bx, uint16_t cx, uint16_t dx);
    /* INT 33h with AX, BX, CX and DX, which it changes */
    void (*mouse)(void *context, uint16_t registers[4]);
};
/* They return the ERRORLEVEL */
int netdrv_command(struct CPU *cpu, const struct netdrv_shell *shell, char *args);
int netdrv_ping(const struct netdrv_shell *shell, char *args);
int netdrv_download(const struct netdrv_shell *shell, char *args);

/* ---- HTTP, for WEB and for programs (net_api.c) ---- */

/* An address, and what it consists of */
struct netdrv_address {
    char url[DOS_NET_URL_SIZE];         /* all of it */
    char host[120];
    uint32_t path;                      /* its place in url */
    uint32_t port;
    bool secure;
};
/* Sets `to` to `link`, relative to `base`, or an address by itself if that is
 * NULL or "". The base may be to->url. False: it is not http or https. */
bool netdrv_url_join(struct netdrv_address *to, const char *base, const char *link);
void netdrv_file_name(char *name, const char *url);     /* 13 bytes: 8.3 */

void netdrv_state(dos_net_state *state);

/* The modem is for requests from here on, up to netdrv_http_end(). DOS_NET_*:
 * a message says why it is not. The process that runs now is the owner. */
int netdrv_http_begin(const struct netdrv_shell *shell);
/* DOS_NET_*. What fails is printed. The sink gets the context of the shell. */
int netdrv_http_get(const struct netdrv_shell *shell, const dos_net_request *request,
                    const dos_net_sink *sink);
void netdrv_http_progress(uint32_t *received, uint32_t *speed);
/* The modem returns to the packet driver */
void netdrv_http_end(const struct netdrv_shell *shell);
/* The same for a program that ended without that */
bool netdrv_abandoned(void);
void netdrv_recover(const struct netdrv_shell *shell);

#ifdef __cplusplus
}
#endif

#endif /* NETDRV_H */
