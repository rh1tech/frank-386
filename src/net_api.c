/*
 * The network for programs: slot 126 of the table, see apps/api/dos_net.h.
 *
 * What the commands use is here with the program's callbacks in place of the
 * shell's. There is no state: it is in netdrv.c, for the one that has called
 * open().
 */
#include <stddef.h>
#include <string.h>

#include "netdrv.h"
#include "html.h"
#include "inflate.h"
#include "pc.h"
#include "286/cpu.h"
#include "bios/bios.h"

#define WAIT_US 10000u                  /* the program is called back so often */

extern CPU *cpu;
extern uint32_t arm_elf_yield(void);
extern bool terminate_requested(void);

/* The context of the shell's callbacks and of the sink */
struct call {
    const dos_net_host *host;
    const dos_net_request *request;
    const dos_net_sink *sink;
    uint32_t waited;
    bool to_the_end;                    /* the program cannot stop this */
};

static void call_print(void *context, const char *text)
{
    const dos_net_host *host = ((const struct call *)context)->host;
    if (host->print)
        host->print(host->context, text);
}

static bool call_wait(void *context)
{
    struct call *c = context;
    const uint32_t now = arm_elf_yield();
    if (terminate_requested())
        return true;
    if (!c->host->wait || now - c->waited < WAIT_US)
        return false;
    const bool stop = c->host->wait(c->host->context) != 0;
    c->waited = get_uticks();
    return stop && !c->to_the_end;
}

static bool call_set_clock(void *context, const struct netdrv_clock *clock)
{
    (void)context;
    CPU_CX = clock->year;
    CPU_DH = clock->month;
    CPU_DL = clock->day;
    CPU_AH = 0x2B;
    bios_intcall(cpu, 0x21, "network API: date");
    if (CPU_AL)
        return false;
    CPU_CH = clock->hour;
    CPU_CL = clock->minute;
    CPU_DH = clock->second;
    CPU_DL = clock->hundredth;
    CPU_AH = 0x2D;
    bios_intcall(cpu, 0x21, "network API: time");
    return CPU_AL == 0;
}

static struct netdrv_shell shell_for(struct call *c)
{
    const dos_net_host *host = c->host;
    const struct netdrv_shell shell = {
        .context = c, .print = call_print, .wait = call_wait, .set_clock = call_set_clock,
        .time_zone = host->size >= sizeof(*host) ? host->time_zone : NULL
    };
    c->waited = get_uticks();
    return shell;
}

/* ---- The connection ----------------------------------------------------- */

static int run_command(const dos_net_host *host, const char *arguments, bool wifi)
{
    struct call c = { .host = host };
    const struct netdrv_shell shell = shell_for(&c);
    char line[160];                     /* it is taken apart in place */
    const uint32_t len = arguments ? (uint32_t)strlen(arguments) : 0;
    if (len >= sizeof(line))
        return 1;
    memcpy(line, arguments, len);
    line[len] = 0;
    return wifi ? netdrv_command(cpu, &shell, line) : netdrv_ping(&shell, line);
}

static int api_wifi(const dos_net_host *host, const char *arguments)
{
    return run_command(host, arguments, true);
}

static int api_ping(const dos_net_host *host, const char *arguments)
{
    return run_command(host, arguments, false);
}

static int api_open(const dos_net_host *host)
{
    struct call c = { .host = host };
    const struct netdrv_shell shell = shell_for(&c);
    return netdrv_http_begin(&shell);
}

static void api_close(const dos_net_host *host)
{
    struct call c = { .host = host, .to_the_end = true };
    const struct netdrv_shell shell = shell_for(&c);
    netdrv_http_end(&shell);
}

/* ---- A request ---------------------------------------------------------- */

static int call_begin(void *context, const dos_net_answer *answer)
{
    const struct call *c = context;
    return !c->sink->begin || c->sink->begin(c->host->context, answer);
}

static int call_data(void *context, const uint8_t *data, uint32_t len)
{
    const struct call *c = context;
    return !c->sink->data || c->sink->data(c->host->context, data, len);
}

static int call_field(void *context, const char *url, const char *line)
{
    const struct call *c = context;
    return !c->sink->field || c->sink->field(c->host->context, url, line);
}

static const char *call_fields(void *context, const char *url)
{
    const struct call *c = context;
    return c->request->fields ? c->request->fields(c->host->context, url) : NULL;
}

static int api_request(const dos_net_host *host, const dos_net_request *request,
                       const dos_net_sink *sink)
{
    static const dos_net_sink own = { call_begin, call_data, call_field };
    struct call c = { .host = host, .request = request, .sink = sink };
    const struct netdrv_shell shell = shell_for(&c);
    dos_net_request r = { 0 };
    memcpy(&r, request, request->size < sizeof(r) ? request->size : sizeof(r));
    r.fields = call_fields;
    return netdrv_http_get(&shell, &r, &own);
}

static int api_url_join(char *to, const char *base, const char *link)
{
    struct netdrv_address a;
    if (!netdrv_url_join(&a, base, link))
        return 0;
    strcpy(to, a.url);
    return 1;
}

/* ---- The table ---------------------------------------------------------- */

static uint32_t api_inflate_size(void) { return sizeof(struct inflate); }
static uint32_t api_html_size(void) { return sizeof(struct html); }

static const dos_net_api api = {
    .version = DOS_NET_API_VERSION,
    .size = sizeof(dos_net_api),
    .state = netdrv_state,
    .wifi = api_wifi,
    .ping = api_ping,
    .open = api_open,
    .close = api_close,
    .request = api_request,
    .progress = netdrv_http_progress,
    .url_join = api_url_join,
    .url_file_name = netdrv_file_name,
    .inflate_size = api_inflate_size,
    .inflate_start = inflate_start,
    .inflate_feed = inflate_feed,
    .html_size = api_html_size,
    .html_start = html_start,
    .html_feed = html_feed,
    .html_end = html_end,
    .html_attribute = html_attribute,
    .html_skip = html_skip,
    .html_charset = html_charset,
    .charset_of = html_charset_of,
    .to_unicode = html_to_unicode,
    .utf8_put = html_utf8_put,
    .utf8_get = html_utf8_get,
    .html_open = html_open,
    .html_attributes = html_attributes
};

const dos_net_api *dos_api_net(void) { return &api; }
