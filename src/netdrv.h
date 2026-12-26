/*
 * Network for DOS programs through the USB modem: a packet driver at INT 60h
 * and the commands WIFI, PING and WGET of the native shell. WEB is in web.c.
 */
#ifndef NETDRV_H
#define NETDRV_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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
};
/* They return the ERRORLEVEL */
int netdrv_command(struct CPU *cpu, const struct netdrv_shell *shell, char *args);
int netdrv_ping(const struct netdrv_shell *shell, char *args);
int netdrv_download(const struct netdrv_shell *shell, char *args);

/* HTTP for WEB. The address of a request, http or https, is set first. A link
 * is relative to the last address, which is the one after all redirections. */
#define NETDRV_URL_SIZE 2200u
bool netdrv_url_set(const char *url);
bool netdrv_url_follow(const char *link);
void netdrv_url(char *to);              /* NETDRV_URL_SIZE */
const char *netdrv_url_host(void);
void netdrv_file_name(char *name);      /* 13 bytes: 8.3, from the address */

struct netdrv_answer {
    unsigned status;
    const char *type;                   /* the field Content-Type, or "" */
    bool gzip;                          /* the data is compressed */
    bool limited;                       /* `length` is known */
    uint32_t length;
};
/* The answer comes to these. False: no more of it. */
struct netdrv_sink {
    bool (*begin)(void *context, const struct netdrv_answer *answer);
    bool (*data)(void *context, const uint8_t *data, uint32_t len);
};
enum { NETDRV_HTTP_DONE = 0, NETDRV_HTTP_FAILED, NETDRV_HTTP_CANCELLED };

/* False: there is no connection, and a message says so */
bool netdrv_http_begin(const struct netdrv_shell *shell);
/* body: the fields of a form for POST, or NULL. What fails is printed. */
int netdrv_http_get(const struct netdrv_shell *shell, const struct netdrv_sink *sink,
                    const char *body);
void netdrv_http_progress(uint32_t *received, uint32_t *speed);
/* The modem returns to the packet driver */
void netdrv_http_end(const struct netdrv_shell *shell);

#ifdef __cplusplus
}
#endif

#endif /* NETDRV_H */
