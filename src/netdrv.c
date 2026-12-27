/*
 * Network for DOS programs through the USB modem (ZiModem on an ESP32).
 *
 *   DOS program -- INT 60h, Ethernet frames -- this file -- PPP -- ZiModem
 *
 * To DOS this is a packet driver of class 1 (Ethernet), as in the PC/TCP packet
 * driver specification 1.09, so mTCP and other programs work with it unchanged.
 * There is no Ethernet behind it: the modem carries IP only and lends the PC
 * its own Wi-Fi address. Therefore the driver itself answers ARP (every host
 * has the same made-up hardware address) and DHCP (the address that PPP gave).
 *
 * The bytes go past COM1: usbserial.c hands them over in bulk, and the speed
 * is not limited to what a UART of the PC can do. Received frames are parsed
 * by netdrv_service(), which runs with the emulated devices. A complete one
 * raises IRQ 4 - COM1 does not need it while the driver has the modem - and
 * the handler calls the program's receiver, as the interrupt of a real card
 * would.
 *
 * HTTP is the exception, for WGET, WEB (web.c) and the programs that call the
 * API (net_api.c): TLS is too much for this side, but the modem has it in its
 * command mode. So the modem leaves PPP for them, and the DOS programs have no
 * network in that time.
 *
 * All buffers are in PSRAM, nothing here takes SRAM.
 */
#include <string.h>

#include "netdrv.h"
#include "timezone.h"
#include "misc.h"
#include "pc.h"
#include "mem.h"
#include "286/cpu.h"
#include "bios/bios.h"
#include "usbserial.h"

int snprintf(char *s, size_t n, const char *fmt, ...);
extern PC *pc;
/* fdos: synchronous guest far call; PSP of the running program */
extern void cpu_far_call(CPU *cpu, uint16_t seg, uint16_t off);
extern uint16_t fdos_dos_cu_psp(void);

#define NET_INT         0x60u
#define NET_IRQ         4u
#define NET_IRQ_INT     0x0Cu
#define NET_MTU         1500u
#define NET_HANDLES     8u
#define NET_CLASS       1u              /* DIX Ethernet */
#define NET_TYPE        1u
#define PROBE_PORT      0xC386u         /* our own questions: DNS, time and ping */
#define ADDRESSES       4u              /* of one name */
#define HOST_SIZE       120u            /* a name with its 0 */
#define TIME_COOKIE     0x6D333836u

/* Entry of INT 60h for the guest: a jump to the native stub, the signature that
 * programs look for at offset 3, the name and the statistics. The place is
 * free, between the BIOS name (F000:C600) and the stubs (F000:C700). */
#define GUEST_SEG       0xF000u
#define GUEST_ENTRY     0xC650u
#define GUEST_NAME      0xC660u
#define GUEST_STATS     0xC670u

#define TX_SIZE         8192u           /* a power of two */
#define ETH_HEADER      14u

enum { PPP_IP = 0x0021, PPP_IPCP = 0x8021, PPP_LCP = 0xC021 };
enum { CONF_REQ = 1, CONF_ACK, CONF_NAK, CONF_REJ, TERM_REQ, TERM_ACK,
       ECHO_REQ = 9, ECHO_REPLY };
enum { IPCP_IP = 3, IPCP_DNS = 129 };

/* What the bytes from the modem are */
enum { MODE_AT = 0, MODE_PPP };

/* The answer that the driver waits for */
enum { PROBE_NONE = 0, PROBE_DNS, PROBE_TIME, PROBE_PING };

enum { ICMP_REPLY = 0, ICMP_UNREACHABLE = 3, ICMP_ECHO = 8, ICMP_EXPIRED = 11 };

/* The parts of an HTTP answer. All but BODY and CHUNK consist of lines. */
enum { HEAD_STATUS = 0, HEAD_FIELDS, BODY, CHUNK_SIZE, CHUNK, CHUNK_END, TRAILER, COMPLETE };

struct handle {
    bool used;
    uint8_t type_len;
    uint8_t type[2];
    uint16_t seg, off;                  /* the program's receiver */
    uint16_t psp;
};

/* WGET, see there */
struct download {
    const dos_net_sink *sink;           /* or NULL: the answer is for WGET's file */
    struct netdrv_address to;
    char line[DOS_NET_URL_SIZE + 200u]; /* the request, then a line of the answer */
    char type[64];
    bool gzip;
    bool stale;                         /* the modem may be busy with the last request */
    uint8_t packet[256];                /* from the modem */
    uint8_t expected, number;           /* packets */
    uint32_t length, connection;
    bool closed;                        /* by the server */
    bool stopped;                       /* by the sink */
    bool lasts;                         /* the server takes more requests after this answer */
    bool open;                          /* the connection waits for one, to `peer` */
    bool reused;                        /* it did, and no answer has come to this one yet */
    uint32_t idle;                      /* since when it waits */
    uint8_t state;
    uint16_t status;
    bool moved, chunked, limited;
    bool head_only;                     /* HEAD: there is no body, whatever its length */
    uint32_t line_len;
    uint32_t left, total, received;     /* bytes of the file; left and total: if limited */
    uint32_t started;
    bool progress;                      /* the cursor is in the line about it */
    int file;                           /* the DOS handle, or -1 */
    union {
        char name[128];                 /* of the file */
        char peer[136];                 /* no file: https://host:port */
    };
};

static struct netdrv {
    uint8_t tx[TX_SIZE];                /* encoded frames on their way out */
    uint8_t rx[NET_MTU + 100u];         /* the frame that is being received */
    uint8_t local[640];                 /* Ethernet frame from the driver itself */
    char line[160];                     /* a line of the modem's answer */
    char text[80];                      /* the line before OK */
    char command[140];
    char ssid[36], version[24];

    uint32_t tx_head, tx_tail;          /* free-running */
    uint32_t rx_len, line_len, local_len;
    uint32_t ip_offset, ip_len;         /* packet in rx, while rx_ready */
    uint16_t rx_fcs;
    uint8_t rx_escape;                  /* 0x20 after the escape character */
    bool rx_ready;                      /* rx waits for the program's receiver */

    uint8_t mode;
    bool lcp_ours, ipcp_ours;
    bool answered;                      /* to the last IPCP request */
    uint8_t probing;
    uint8_t request_id;
    uint8_t ip[4], dns[4], mac[6];
    uint8_t modem_dns[4];               /* what the modem says, or 0.0.0.0 */
    uint32_t baud;

    uint16_t dns_id;                    /* of the last question */
    uint8_t address[ADDRESSES][4];      /* the answer */
    uint8_t addresses;                  /* how many */
    uint32_t time_asked, time_received; /* get_uticks() */
    uint32_t time_utc, time_fraction;   /* Unix time, and its 1/2^32 s */
    uint16_t ping_number;
    uint8_t ping_type, ping_from[4], ping_ttl;
    uint32_t ping_size;

    struct handle handles[NET_HANDLES];
    bool session;                       /* the modem is for HTTP ... */
    uint16_t owner;                     /* ... of this process */
    bool abandoned;                     /* it has ended without giving it back */
    uint16_t receive_mode;
    uint32_t packets_in, packets_out, bytes_in, bytes_out;
    uint32_t damaged, dropped;
    uint16_t old_vector[2][2];          /* INT 60h and INT 0Ch: offset, segment */

    struct download download;
} *net;

_Static_assert(sizeof(struct netdrv) <= NETDRV_MEMORY_SIZE, "netdrv memory");

volatile bool netdrv_active;

/* The hardware address of everybody else */
static const uint8_t peer_mac[6] = { 0x02, 0x4D, 0x33, 0x38, 0x36, 0x01 };

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v & 0xFFFFu); }

/* ---- PPP frames --------------------------------------------------------- */

/* CRC-16/X.25, one byte */
static uint16_t fcs_add(uint16_t fcs, uint8_t c)
{
    c ^= (uint8_t)fcs;
    c ^= (uint8_t)(c << 4);
    return (uint16_t)((fcs >> 8 | c << 8) ^ c >> 4 ^ c << 3);
}

static void tx_pump(void)
{
    while (net->tx_tail != net->tx_head) {
        const uint32_t offset = net->tx_tail % TX_SIZE;
        uint32_t len = net->tx_head - net->tx_tail;
        if (len > TX_SIZE - offset)
            len = TX_SIZE - offset;
        len = usbserial_net_write(net->tx + offset, len);
        if (!len)
            break;
        net->tx_tail += len;
    }
}

/* Every byte may need an escape. A full queue is up to 0.4 s of line time. */
static bool tx_room(uint32_t len)
{
    const uint32_t start = get_uticks();
    len = 2u * len + 16u;
    for (;;) {
        tx_pump();
        if (TX_SIZE - (net->tx_head - net->tx_tail) >= len)
            return true;
        if (!usbserial_net_link() || get_uticks() - start > 500000u)
            return false;
    }
}

static void tx_byte(uint8_t c)
{
    net->tx[net->tx_head++ % TX_SIZE] = c;
}

static uint16_t tx_data(uint16_t fcs, const uint8_t *data, uint32_t len)
{
    while (len--) {
        uint8_t c = *data++;
        fcs = fcs_add(fcs, c);
        if (c == 0x7E || c == 0x7D) {
            tx_byte(0x7D);
            c ^= 0x20;
        }
        tx_byte(c);
    }
    return fcs;
}

/* ZiModem accepts the long header only */
static uint16_t tx_begin(uint16_t protocol)
{
    const uint8_t header[4] = { 0xFF, 0x03, (uint8_t)(protocol >> 8), (uint8_t)protocol };
    tx_byte(0x7E);
    return tx_data(0xFFFF, header, 4);
}

static void tx_end(uint16_t fcs)
{
    const uint8_t tail[2] = { (uint8_t)~fcs, (uint8_t)(~fcs >> 8) };
    tx_data(0, tail, 2);
    tx_byte(0x7E);
    tx_pump();
}

static void send_control(uint16_t protocol, uint8_t code, uint8_t id,
                         const uint8_t *data, uint32_t len)
{
    const uint8_t header[4] = { code, id, (uint8_t)((len + 4u) >> 8), (uint8_t)(len + 4u) };
    if (!tx_room(len + 4u))
        return;
    uint16_t fcs = tx_begin(protocol);
    fcs = tx_data(fcs, header, 4);
    tx_end(tx_data(fcs, data, len));
}

static void request_lcp(void)
{
    /* The short header: protocol and address field compression */
    static const uint8_t options[4] = { 7, 2, 8, 2 };
    send_control(PPP_LCP, CONF_REQ, ++net->request_id, options, sizeof(options));
}

static void request_ipcp(void)
{
    /* 0.0.0.0 asks the modem for its value. Before version 4.0.3.4 it does not
     * know the DNS option and confirms that as it is. */
    uint8_t options[12] = { IPCP_IP, 6, 0, 0, 0, 0, IPCP_DNS, 6 };
    memcpy(options + 2, net->ip, 4);
    memcpy(options + 8, net->modem_dns, 4);
    /* ZiModem sends its LCP request only once, and passes no data until that is
     * confirmed. So one damaged byte must not be the end of it: this confirms
     * it again. The modem does not look at the number. */
    send_control(PPP_LCP, CONF_ACK, 0, NULL, 0);
    send_control(PPP_IPCP, CONF_REQ, ++net->request_id, options, sizeof(options));
}

static void rx_control(uint16_t protocol, const uint8_t *p, uint32_t len)
{
    if (len < 4 || get16(p + 2) < 4 || get16(p + 2) > len)
        return;
    len = get16(p + 2) - 4u;
    const uint8_t code = p[0], id = p[1];
    p += 4;

    if (code == CONF_REQ) {
        send_control(protocol, CONF_ACK, id, p, len);
    } else if (protocol == PPP_LCP) {
        if (code == CONF_ACK && id == net->request_id && !net->lcp_ours) {
            net->lcp_ours = true;
            request_ipcp();
        } else if (code == ECHO_REQ) {
            send_control(PPP_LCP, ECHO_REPLY, id, p, len);
        }
    } else if (id == net->request_id) {
        net->answered = true;
        if (code == CONF_ACK) {
            net->ipcp_ours = true;
        } else if (code == CONF_NAK) {
            while (len >= 6 && p[1] == 6) {
                if (p[0] == IPCP_IP)
                    memcpy(net->ip, p + 2, 4);
                else if (p[0] == IPCP_DNS)
                    memcpy(net->modem_dns, p + 2, 4);
                p += 6;
                len -= 6;
            }
            request_ipcp();
        }
    }
}

/* Past a name: labels, and the end or a reference to another name */
static uint32_t dns_name(const uint8_t *p, uint32_t at, uint32_t len)
{
    while (at < len && p[at] && p[at] < 0xC0u)
        at += p[at] + 1u;
    return at + (at < len && p[at] ? 2u : 1u);
}

/* The addresses in the answer to ask_dns() */
static void rx_addresses(const uint8_t *p, uint32_t len)
{
    uint32_t at = dns_name(p, 12, len) + 4u;
    for (unsigned i = get16(p + 6); i && net->addresses < ADDRESSES; --i) {
        at = dns_name(p, at, len);
        if (at + 10u > len)
            return;
        const uint8_t *record = p + at;
        const uint32_t size = get16(record + 8);
        at += 10u + size;
        if (at > len)
            return;
        if (get16(record) == 1 && get16(record + 2) == 1 && size == 4)
            memcpy(net->address[net->addresses++], record + 10, 4);
    }
}

/* An answer of the time server: SNTP, RFC 4330 */
static void rx_time(const uint8_t *p, uint32_t len)
{
    /* No synchronous clock, or "ask somebody else": stratum 0 */
    if (len < 48 || (p[0] & 7u) != 4 || p[0] >> 6 == 3 || !p[1] || p[1] > 15 ||
        get32(p + 24) != TIME_COOKIE || get32(p + 28) != net->time_asked)
        return;
    /* Seconds since 1900; since 2036 they start again, and this still fits */
    net->time_utc = get32(p + 40) - 2208988800u;
    net->time_fraction = get32(p + 44);
    net->time_received = get_uticks();
    net->probing = PROBE_NONE;
}

/* The echo of our packet, or what a router says about it */
static bool rx_ping(const uint8_t *p, uint32_t len, uint32_t header)
{
    const uint8_t *icmp = p + header, *echo = icmp;
    len -= header;
    if (icmp[0] == ICMP_UNREACHABLE || icmp[0] == ICMP_EXPIRED) {
        /* It repeats the beginning of the packet */
        if (len < 8u + 20u + 8u)
            return false;
        echo = icmp + 8 + (icmp[8] & 15u) * 4u;
        if (icmp[8 + 9] != 1 || echo + 8 > icmp + len)
            return false;
    } else if (icmp[0] != ICMP_REPLY) {
        return false;
    }
    if (get16(echo + 4) != PROBE_PORT)
        return false;
    if (net->probing == PROBE_PING && get16(echo + 6) == net->ping_number) {
        net->time_received = get_uticks();
        net->ping_type = icmp[0];
        memcpy(net->ping_from, p + 12, 4);
        net->ping_ttl = p[8];
        net->ping_size = len - 8u;
        net->probing = PROBE_NONE;
    }
    return true;
}

/* What the driver itself has asked for */
static bool rx_probe(const uint8_t *p, uint32_t len)
{
    const uint32_t header = (p[0] & 15u) * 4u;
    if (net->probing == PROBE_NONE || (get16(p + 6) & 0x3FFFu) || len < header + 8u)
        return false;
    if (p[9] == 1)
        return rx_ping(p, len, header);
    const uint8_t *udp = p + header;
    if (p[9] != 17 || len < header + 20u || get16(udp + 2) != PROBE_PORT)
        return false;
    const uint16_t port = get16(udp);
    udp += 8;
    len -= header + 8u;
    if (port == 53 && net->probing == PROBE_DNS && get16(udp) == net->dns_id) {
        const uint8_t result = udp[3] & 15u;
        if (result == 0 || result == 3) {
            memcpy(net->dns, p + 12, 4);
            rx_addresses(udp, len);
            net->probing = PROBE_NONE;
        }
    } else if (port == 123 && net->probing == PROBE_TIME) {
        rx_time(udp, len);
    }
    return true;
}

static bool handles_open(void)
{
    for (unsigned i = 0; i < NET_HANDLES; ++i)
        if (net->handles[i].used)
            return true;
    return false;
}

static void rx_frame(void)
{
    uint32_t len = net->rx_len;
    const uint8_t *p = net->rx;
    if (len < 5 || len > sizeof(net->rx) || net->rx_fcs != 0xF0B8) {
        /* Between frames, and before the first one, there may be anything */
        if (len && net->ipcp_ours)
            net->damaged++;
        return;
    }
    len -= 2;
    if (p[0] == 0xFF && p[1] == 0x03) {
        p += 2;
        len -= 2;
    }
    uint16_t protocol = *p++;
    len--;
    if (!(protocol & 1u) && len) {
        protocol = (uint16_t)(protocol << 8 | *p++);
        len--;
    }

    if (protocol == PPP_LCP || protocol == PPP_IPCP) {
        rx_control(protocol, p, len);
        return;
    }
    if (protocol != PPP_IP || len < 20 || p[0] >> 4 != 4)
        return;
    if (get16(p + 2) < len)
        len = get16(p + 2);
    if (len < 20 || len > NET_MTU || rx_probe(p, len))
        return;
    net->packets_in++;
    net->bytes_in += len + ETH_HEADER;
    if (!handles_open())
        return;
    net->ip_offset = (uint32_t)(p - net->rx);
    net->ip_len = len;
    net->rx_ready = true;
}

/* Up to the next packet for a DOS program: rx holds one, the others wait in
 * the ring of usbserial.c. */
static void rx_decode(void)
{
    const uint8_t *data;
    uint32_t count;
    while (!net->rx_ready && (count = usbserial_net_rx(&data)) != 0) {
        uint32_t i = 0;
        while (i < count && !net->rx_ready) {
            uint8_t c = data[i++];
            if (c == 0x7E) {
                rx_frame();
                net->rx_len = 0;
                net->rx_fcs = 0xFFFF;
                net->rx_escape = 0;
            } else if (c == 0x7D) {
                net->rx_escape = 0x20;
            } else {
                c ^= net->rx_escape;
                net->rx_escape = 0;
                net->rx_fcs = fcs_add(net->rx_fcs, c);
                if (net->rx_len < sizeof(net->rx))
                    net->rx[net->rx_len] = c;
                net->rx_len++;
            }
        }
        usbserial_net_rx_done(i);
    }
}

void netdrv_service(void)
{
    if (!usbserial_net_link())
        return;
    tx_pump();
    if (net->mode != MODE_PPP)
        return;
    rx_decode();
    if (net->rx_ready || net->local_len) {
        /* The PIC sees edges only */
        i8259_set_irq(pc->pic, NET_IRQ, 0);
        i8259_set_irq(pc->pic, NET_IRQ, 1);
    }
}

/* ---- Answers of the driver itself --------------------------------------- */

static uint16_t ip_checksum(const uint8_t *p, unsigned len)
{
    uint32_t sum = 0;
    for (unsigned i = 0; i < len; i += 2)
        sum += get16(p + i);
    while (sum >> 16)
        sum = (sum & 0xFFFFu) + (sum >> 16);
    return (uint16_t)~sum;
}

/* The router, for programs that want to know one. Where it is does not matter:
 * a packet for the router's hardware address goes to the modem like any other,
 * and the modem knows the real one. */
static void router_address(uint8_t router[4])
{
    memcpy(router, net->dns, 4);
    if (memcmp(net->dns, net->ip, 3)) {
        memcpy(router, net->ip, 3);
        router[3] = net->ip[3] == 1 ? 254 : 1;
    }
}

/* net->local holds a request of `len` bytes; makes the reply of it */
static void answer_arp(uint32_t len)
{
    uint8_t *arp = net->local + ETH_HEADER;
    static const uint8_t request[8] = { 0, 1, 8, 0, 6, 4, 0, 1 };
    /* Nobody else has our address: programs ask for it to find that out */
    if (len < ETH_HEADER + 28u || memcmp(arp, request, 8) || !memcmp(arp + 24, net->ip, 4))
        return;
    uint8_t target[4];
    memcpy(target, arp + 24, 4);
    memcpy(net->local, arp + 8, 6);
    memcpy(net->local + 6, peer_mac, 6);
    arp[7] = 2;
    memcpy(arp + 18, arp + 8, 10);      /* the sender becomes the target */
    memcpy(arp + 8, peer_mac, 6);
    memcpy(arp + 14, target, 4);
    net->local_len = ETH_HEADER + 28u;
}

static uint8_t *dhcp_option(uint8_t *p, uint8_t code, const uint8_t *value, uint8_t len)
{
    *p++ = code;
    *p++ = len;
    memcpy(p, value, len);
    return p + len;
}

static void answer_dhcp(uint32_t len)
{
    uint8_t *ip = net->local + ETH_HEADER;
    uint8_t *udp = ip + 20;
    uint8_t *bootp = udp + 8;
    static const uint8_t magic[4] = { 99, 130, 83, 99 };
    static const uint8_t mask[4] = { 255, 255, 255, 0 };
    static const uint8_t lease[4] = { 0, 1, 0x51, 0x80 };   /* a day */
    static const uint8_t ip_header[12] = { 0x45, 0, 0, 0, 0, 0, 0, 0, 64, 17, 0, 0 };
    const uint8_t *end = net->local + len;
    if (bootp + 240 > end || bootp[0] != 1 || memcmp(bootp + 236, magic, 4))
        return;

    uint8_t type = 0;
    for (const uint8_t *p = bootp + 240; p + 2 < end && *p != 255; ) {
        if (*p == 0) {
            ++p;
            continue;
        }
        if (*p == 53)
            type = p[2];
        p += 2u + p[1];
    }
    /* DISCOVER: OFFER; REQUEST: ACK */
    if ((type != 1 && type != 3) || !net->ip[0])
        return;
    type = type == 1 ? 2 : 5;

    uint8_t router[4];
    router_address(router);

    /* The transaction, the flags and the client's hardware address stay */
    bootp[0] = 2;
    bootp[3] = 0;
    memset(bootp + 8, 0, 2);
    memcpy(bootp + 16, net->ip, 4);
    memcpy(bootp + 20, router, 4);
    memset(bootp + 24, 0, 4);
    memset(bootp + 44, 0, 192);
    memcpy(bootp + 236, magic, 4);
    uint8_t *p = dhcp_option(bootp + 240, 53, &type, 1);
    p = dhcp_option(p, 54, router, 4);
    p = dhcp_option(p, 51, lease, 4);
    p = dhcp_option(p, 1, mask, 4);
    p = dhcp_option(p, 3, router, 4);
    if (net->dns[0])
        p = dhcp_option(p, 6, net->dns, 4);
    *p++ = 255;

    memset(net->local, 0xFF, 6);
    memcpy(net->local + 6, peer_mac, 6);
    memcpy(ip, ip_header, sizeof(ip_header));
    memcpy(ip + 12, router, 4);
    memset(ip + 16, 0xFF, 4);
    put16(ip + 2, (unsigned)(p - ip));
    put16(ip + 10, ip_checksum(ip, 20));
    put16(udp, 67);
    put16(udp + 2, 68);
    put16(udp + 4, (unsigned)(p - udp));
    put16(udp + 6, 0);                  /* no checksum */
    net->local_len = (uint32_t)(p - net->local);
}

/* ---- INT 60h ------------------------------------------------------------- */

enum { BAD_HANDLE = 1, NO_CLASS, NO_TYPE, NO_NUMBER, BAD_TYPE, NO_MULTICAST,
       CANT_TERMINATE, BAD_MODE, NO_SPACE, TYPE_INUSE, BAD_COMMAND, CANT_SEND };

/* Returns 0 or an error */
static uint8_t net_send(uint32_t address, uint32_t len)
{
    uint8_t part[64];
    if (len < ETH_HEADER || len > ETH_HEADER + NET_MTU || !usbserial_net_link() ||
        net->mode != MODE_PPP)
        return CANT_SEND;
    guest_read_block(address, part, len < sizeof(part) ? len : sizeof(part));
    const uint16_t type = get16(part + 12);
    const uint8_t *ip = part + ETH_HEADER;
    const uint8_t *udp = ip + (ip[0] & 15u) * 4u;
    const bool dhcp = type == 0x0800 && len >= ETH_HEADER + 28u && ip[0] == 0x45 &&
                      ip[9] == 17 && get16(udp + 2) == 67;

    if (type == 0x0806 || dhcp) {
        /* If the last answer still waits, this request is asked again */
        if (!net->local_len) {
            if (len > sizeof(net->local))
                len = sizeof(net->local);
            guest_read_block(address, net->local, len);
            if (dhcp)
                answer_dhcp(len);
            else
                answer_arp(len);
        }
        return 0;
    }
    /* Nobody else would hear it */
    if (type != 0x0800 || len < ETH_HEADER + 20u)
        return 0;

    address += ETH_HEADER;
    len -= ETH_HEADER;
    if (get16(ip + 2) < len)
        len = get16(ip + 2);            /* without the padding of a short frame */
    if (!tx_room(len))
        return CANT_SEND;
    net->packets_out++;
    net->bytes_out += len + ETH_HEADER;
    uint16_t fcs = tx_begin(PPP_IP);
    while (len) {
        const uint32_t n = len < sizeof(part) ? len : sizeof(part);
        guest_read_block(address, part, n);
        fcs = tx_data(fcs, part, n);
        address += n;
        len -= n;
    }
    tx_end(fcs);
    return 0;
}

static uint8_t net_access(CPU *cpu)
{
    if (CPU_AL != NET_CLASS)
        return NO_CLASS;
    if (CPU_BX != 0xFFFF && CPU_BX != NET_TYPE)
        return NO_TYPE;
    if (CPU_DL != 0)
        return NO_NUMBER;
    /* Longer types are those of IEEE 802.3, which do not come from here */
    if (CPU_CX > 8)
        return BAD_TYPE;
    struct handle h = { .used = true, .type_len = CPU_CX > 2 ? 2 : (uint8_t)CPU_CX,
                        .seg = CPU_ES, .off = CPU_DI, .psp = fdos_dos_cu_psp() };
    guest_read_block(((uint32_t)CPU_DS << 4) + CPU_SI, h.type, h.type_len);
    struct handle *place = NULL;
    for (unsigned i = NET_HANDLES; i--; ) {
        struct handle *other = &net->handles[i];
        if (!other->used)
            place = other;
        else if (!memcmp(other->type, h.type,
                         other->type_len < h.type_len ? other->type_len : h.type_len))
            return TYPE_INUSE;
    }
    if (!place)
        return NO_SPACE;
    *place = h;
    CPU_AX = (uint16_t)(place - net->handles + 1);
    return 0;
}

static uint8_t net_call(CPU *cpu)
{
    struct handle *h = CPU_BX - 1u < NET_HANDLES && net->handles[CPU_BX - 1u].used
        ? &net->handles[CPU_BX - 1u] : NULL;

    switch (CPU_AH) {
    case 1:     /* driver_info */
        if (CPU_AL != 0xFF)
            return BAD_COMMAND;
        CPU_BX = 1;
        CPU_CX = NET_CLASS << 8;
        CPU_DX = NET_TYPE;
        SET_DS(GUEST_SEG);
        CPU_SI = GUEST_NAME;
        CPU_AL = 2;                     /* basic and extended functions */
        return 0;
    case 2:
        return net_access(cpu);
    case 4:
        return net_send(((uint32_t)CPU_DS << 4) + CPU_SI, CPU_CX);
    case 3: case 5: case 6: case 7: case 20: case 21: case 24:
        break;
    default:
        return BAD_COMMAND;
    }

    if (!h)
        return BAD_HANDLE;
    switch (CPU_AH) {
    case 3:     /* release_type */
        h->used = false;
        return 0;
    case 5:     /* terminate: WIFI OFF does it */
        return CANT_TERMINATE;
    case 6:     /* get_address */
        if (CPU_CX < 6)
            return NO_SPACE;
        guest_note_write_range(((uint32_t)CPU_ES << 4) + CPU_DI, 6);
        guest_write_block(((uint32_t)CPU_ES << 4) + CPU_DI, net->mac, 6);
        CPU_CX = 6;
        return 0;
    case 20:    /* set_rcv_mode: whatever it is, the modem sends what is for us */
        if (CPU_CX < 1 || CPU_CX > 6)
            return BAD_MODE;
        net->receive_mode = CPU_CX;
        return 0;
    case 21:    /* get_rcv_mode */
        CPU_AX = net->receive_mode;
        return 0;
    case 24: {  /* get_statistics */
        const uint32_t stats[7] = { net->packets_in, net->packets_out, net->bytes_in,
                                    net->bytes_out, net->damaged, 0, net->dropped };
        guest_write_block((GUEST_SEG << 4) + GUEST_STATS, stats, sizeof(stats));
        SET_DS(GUEST_SEG);
        CPU_SI = GUEST_STATS;
        return 0;
    }
    default:    /* reset_interface */
        return 0;
    }
}

static bool net_int(CPU *cpu)
{
    const uint8_t error = netdrv_active ? net_call(cpu) : CANT_SEND;
    const uint32_t flags = ((uint32_t)CPU_SS << 4) + (uint16_t)(CPU_SP + 4u);
    uint16_t value = readw86(flags) & (uint16_t)~1u;
    if (error) {
        CPU_DH = error;
        value |= 1u;
    }
    writew86(flags, value);
    return true;
}

/* ---- IRQ 4 --------------------------------------------------------------- */

static void deliver(CPU *cpu, const uint8_t *header, const uint8_t *data, uint32_t len)
{
    const struct handle *h = NULL;
    for (unsigned i = 0; i < NET_HANDLES && !h; ++i)
        if (net->handles[i].used &&
            !memcmp(net->handles[i].type, header + 12, net->handles[i].type_len))
            h = &net->handles[i];
    if (!h) {
        net->dropped++;
        return;
    }

    const uint16_t handle = (uint16_t)(h - net->handles + 1), seg = h->seg, off = h->off;
    const uint16_t ss = CPU_SS;
    CPU_regs regs;
    cpu_save_regs(cpu, &regs);

    /* AX=0: a buffer, please. AX=1: it is filled. */
    CPU_AX = 0;
    CPU_BX = handle;
    CPU_CX = (uint16_t)(len + ETH_HEADER);
    SET_ES(0);                          /* the call does not run if the program ends */
    CPU_DI = 0;
    cpu_far_call(cpu, seg, off);
    const uint16_t buffer_seg = CPU_ES, buffer_off = CPU_DI;
    if (buffer_seg | buffer_off) {
        const uint32_t buffer = ((uint32_t)buffer_seg << 4) + buffer_off;
        guest_note_write_range(buffer, len + ETH_HEADER);
        guest_write_block(buffer, header, ETH_HEADER);
        guest_write_block(buffer + ETH_HEADER, data, len);
        CPU_AX = 1;
        CPU_BX = handle;
        CPU_CX = (uint16_t)(len + ETH_HEADER);
        SET_DS(buffer_seg);
        CPU_SI = buffer_off;
        cpu_far_call(cpu, seg, off);
    } else {
        net->dropped++;
    }

    SET_SS(ss);
    cpu_restore_regs(cpu, &regs);
}

static bool net_irq(CPU *cpu)
{
    if (netdrv_active) {
        if (net->local_len) {
            deliver(cpu, net->local, net->local + ETH_HEADER, net->local_len - ETH_HEADER);
            net->local_len = 0;
        }
        /* More of them raise the interrupt again */
        for (unsigned i = 0; i < 4 && net->rx_ready; ++i) {
            uint8_t header[ETH_HEADER];
            memcpy(header, net->mac, 6);
            memcpy(header + 6, peer_mac, 6);
            put16(header + 12, 0x0800);
            deliver(cpu, header, net->rx + net->ip_offset, net->ip_len);
            net->rx_ready = false;
            rx_decode();
        }
    }
    cpu_portout8(0x20, 0x20);
    return true;
}

/* ---- Installation -------------------------------------------------------- */

static void swap_vector(unsigned intno, uint16_t *off, uint16_t *seg)
{
    const uint16_t old_off = pload16(intno * 4u), old_seg = pload16(intno * 4u + 2u);
    pstore16(intno * 4u, *off);
    pstore16(intno * 4u + 2u, *seg);
    *off = old_off;
    *seg = old_seg;
}

static void install(CPU *cpu)
{
    static const char signature[] = "PKT DRVR", name[] = "ZiModem";
    const uint32_t entry = (GUEST_SEG << 4) + GUEST_ENTRY;
    pstore8(entry, 0xE9);               /* JMP NEAR to the native stub */
    pstore16(entry + 1, (uint16_t)(NATIVE_BIOS_STUB_OFF_FOR(NET_INT) - (GUEST_ENTRY + 3u)));
    guest_write_block(entry + 3, signature, sizeof(signature));
    guest_write_block((GUEST_SEG << 4) + GUEST_NAME, name, sizeof(name));

    handlers[NET_INT] = net_int;
    handlers[NET_IRQ_INT] = net_irq;
    net->old_vector[0][0] = GUEST_ENTRY;
    net->old_vector[0][1] = GUEST_SEG;
    net->old_vector[1][0] = NATIVE_BIOS_STUB_OFF_FOR(NET_IRQ_INT);
    net->old_vector[1][1] = NATIVE_BIOS_STUB_SEG;
    swap_vector(NET_INT, &net->old_vector[0][0], &net->old_vector[0][1]);
    swap_vector(NET_IRQ_INT, &net->old_vector[1][0], &net->old_vector[1][1]);
    cpu_portout8(0x21, cpu_portin8(0x21) & (uint8_t)~(1u << NET_IRQ));
}

static bool connected(void)
{
    return netdrv_active && net->ipcp_ours;
}

static void stop(void)
{
    if (!netdrv_active)
        return;
    /* Unless they were not set, or a program has taken them since */
    if (pload32(NET_INT * 4u) == (GUEST_SEG << 16 | GUEST_ENTRY))
        swap_vector(NET_INT, &net->old_vector[0][0], &net->old_vector[0][1]);
    if (pload32(NET_IRQ_INT * 4u) ==
        (NATIVE_BIOS_STUB_SEG << 16 | NATIVE_BIOS_STUB_OFF_FOR(NET_IRQ_INT)))
        swap_vector(NET_IRQ_INT, &net->old_vector[1][0], &net->old_vector[1][1]);
    netdrv_active = false;
    usbserial_net_end();
}

void netdrv_set_memory(void *memory)
{
    net = memory;
}

void netdrv_reset(void)
{
    netdrv_active = false;
    usbserial_net_end();
}

void netdrv_process_end(uint16_t psp)
{
    if (!netdrv_active)
        return;
    for (unsigned i = 0; i < NET_HANDLES; ++i)
        if (net->handles[i].psp == psp)
            net->handles[i].used = false;
    if (net->session && net->owner == psp) {
        net->session = false;
        net->abandoned = true;
    }
}

/* ---- The WIFI command ---------------------------------------------------- */

enum { DONE = 0, FAILED, TIMEOUT, CANCELLED, GONE };

static uint32_t deadline(uint32_t ms) { return get_uticks() + ms * 1000u; }
static bool expired(uint32_t when) { return (int32_t)(get_uticks() - when) >= 0; }

#define print(text) shell->print(shell->context, (text))
#define print_format(...) \
    do { snprintf(net->line, sizeof(net->line), __VA_ARGS__); print(net->line); } while (0)

static int pause_ms(const struct netdrv_shell *shell, uint32_t ms)
{
    const uint32_t end = deadline(ms);
    while (!expired(end))
        if (shell->wait(shell->context))
            return CANCELLED;
    return DONE;
}

/* A line of the modem's answer, in net->line */
static bool next_line(void)
{
    const uint8_t *data;
    uint32_t count, i;
    while ((count = usbserial_net_rx(&data)) != 0) {
        for (i = 0; i < count; ) {
            const char c = (char)data[i++];
            if (c == '\r' || c == '\n') {
                net->line[net->line_len] = 0;
                net->line_len = 0;
                usbserial_net_rx_done(i);
                return true;
            }
            if (net->line_len < sizeof(net->line) - 1u)
                net->line[net->line_len++] = c;
        }
        usbserial_net_rx_done(i);
    }
    return false;
}

/* Sends net->command and reads the answer up to OK or ERROR. The modem may
 * echo the command. `list` prints every other line, otherwise the last one
 * stays in net->text. ATC with a host has answers of its own, and ATC alone,
 * which tells whether the connection is still there. */
static int at_command(const struct netdrv_shell *shell, uint32_t ms, bool list)
{
    const uint32_t end = deadline(ms);
    const char *command = net->command;
    const char *echo = command + (*command == '\r');
    const bool dial = !strncmp(command, "ATC", 3), check = !strcmp(command, "ATC\r");
    uint32_t left = (uint32_t)strlen(command);
    net->text[0] = 0;
    net->line_len = 0;
    for (;;) {
        if (left) {
            const uint32_t n = usbserial_net_write((const uint8_t *)command, left);
            command += n;
            left -= n;
        }
        while (next_line()) {
            const size_t len = strlen(net->line);
            if (!strcmp(net->line, "OK") || (dial && !strncmp(net->line, "CONNECT", 7)))
                return DONE;
            if (!strcmp(net->line, "ERROR") || (dial && !strcmp(net->line, "NO ANSWER")) ||
                (check && !strncmp(net->line, "NO CARRIER", 10)))
                return FAILED;
            if (!len || (!strncmp(net->line, echo, len) && echo[len] == '\r'))
                continue;
            if (list) {
                print("  ");
                print(net->line);
                print("\n");
            } else if (len < sizeof(net->text)) {
                memcpy(net->text, net->line, len + 1);
            }
        }
        if (!usbserial_net_link() || expired(end))
            return TIMEOUT;
        if (shell->wait(shell->context))
            return CANCELLED;
    }
}

#define AT(ms, ...) \
    (snprintf(net->command, sizeof(net->command), __VA_ARGS__), at_command(shell, (ms), false))

/* What the modem still says to earlier questions must not pass for the answer
 * to the next one: waits until it is silent */
static int until_silence(const struct netdrv_shell *shell)
{
    const uint32_t end = deadline(5000);
    uint32_t silent = deadline(200);
    while (!expired(silent) && !expired(end)) {
        const uint8_t *data;
        const uint32_t count = usbserial_net_rx(&data);
        if (count) {
            usbserial_net_rx_done(count);
            silent = deadline(200);
        }
        if (shell->wait(shell->context))
            return CANCELLED;
    }
    return DONE;
}

/* The modem answers at this speed. The first CR ends what a try at another
 * speed has left in its command line; Q0 and V1 are for words as answers. */
static int try_speed(const struct netdrv_shell *shell, uint32_t baud)
{
    usbserial_net_set_baudrate(baud);
    const uint32_t end = deadline(1000);
    while (!usbserial_net_ready() && !expired(end))
        if (shell->wait(shell->context))
            return CANCELLED;
    /* At 1200 the echo and the answer alone take 0.2 s, and the modem may
     * still have its greeting to send */
    const uint32_t ms = baud < 9600u ? 1200u : 350u;
    int result = AT(ms, "\rATQ0V1\r");
    if (result == FAILED) {             /* that was for the garbage */
        net->command[0] = 0;
        result = at_command(shell, ms, false);
    }
    if (result == DONE)
        return until_silence(shell);
    return result == CANCELLED ? result : FAILED;
}

static int find_modem(const struct netdrv_shell *shell)
{
    /* 1200 after a reset, or what AT&W has stored; the others are what a
     * program or this driver has left */
    static const uint32_t speeds[] = { 1200, 115200, 230400, 9600, 57600 };
    for (unsigned pass = 0; pass < 2; ++pass) {
        unsigned round = 0;
        /* After a reset the modem first joins the network that it has stored,
         * and does not answer until then */
        do {
            for (unsigned i = 0; i < sizeof(speeds) / sizeof(speeds[0]); ++i) {
                const int result = try_speed(shell, speeds[i]);
                if (result != FAILED) {
                    net->baud = speeds[i];
                    return result;
                }
                if (!usbserial_net_link())
                    return FAILED;
            }
        } while (++round < 2 || usbserial_modem_uptime() < 20000u);
        if (!pass)
            usbserial_modem_reset();
    }
    return FAILED;
}

/* The modem gives a network 10 s, for the address, too. With a weak signal the
 * first try is sometimes not enough. ATC joins the network that is stored: the
 * modem has done that at its start, and repeats it only a minute later. */
static int join(const struct netdrv_shell *shell, const char *name, const char *password)
{
    int result = FAILED;
    for (unsigned i = 0; i < 2 && result == FAILED; ++i) {
        if (i)
            print("No connection yet, trying once more...\n");
        result = name ? AT(20000, "ATW\"%s,%s\"\r", name, password) : AT(20000, "ATC\r");
    }
    return result;
}

static int start_ppp(const struct netdrv_shell *shell)
{
    int result = AT(400, "AT+PPP\r");
    if (result == FAILED || result == CANCELLED)
        return result;
    /* It throws away what comes in the first second */
    if (pause_ms(shell, 1100))
        return CANCELLED;
    net->rx_len = 0;
    net->rx_fcs = 0xFFFF;
    net->rx_escape = 0;
    net->mode = MODE_PPP;
    const uint32_t end = deadline(10000);
    uint32_t again = get_uticks();
    while (!net->ipcp_ours) {
        if (!usbserial_net_link() || expired(end))
            return FAILED;
        if (expired(again)) {
            again = deadline(1000);
            if (net->lcp_ours)
                request_ipcp();
            else
                request_lcp();
        }
        if (shell->wait(shell->context))
            return CANCELLED;
    }
    return net->ip[0] ? DONE : FAILED;
}

/* UDP and ICMP: both have a header of 8 bytes */
static void send_ip(const uint8_t to[4], uint8_t protocol, const uint8_t header[8],
                    const uint8_t *data, uint32_t len)
{
    uint8_t p[20 + 8] = { 0x45 };
    put16(p + 2, sizeof(p) + len);
    p[8] = 64;
    p[9] = protocol;
    memcpy(p + 12, net->ip, 4);
    memcpy(p + 16, to, 4);
    put16(p + 10, ip_checksum(p, 20));
    memcpy(p + 20, header, 8);
    if (tx_room(sizeof(p) + len))
        tx_end(tx_data(tx_data(tx_begin(PPP_IP), p, sizeof(p)), data, len));
}

static void send_udp(const uint8_t to[4], uint16_t port, const uint8_t *data, uint32_t len)
{
    uint8_t header[8] = { 0 };
    put16(header, PROBE_PORT);
    put16(header + 2, port);
    put16(header + 4, 8 + len);
    send_ip(to, 17, header, data, len);
}

/* Asks for the addresses of a name that valid_host() accepts */
static void ask_dns(const uint8_t server[4], const char *name)
{
    uint8_t question[12 + HOST_SIZE + 5] = { 0, 0, 1, 0, 0, 1 };
    uint32_t n = 12;
    put16(question, net->dns_id);
    for (;;) {
        const uint32_t len = (uint32_t)strcspn(name, ".");
        question[n++] = (uint8_t)len;
        if (!len)
            break;
        memcpy(question + n, name, len);
        n += len;
        name += len + (name[len] == '.');
    }
    put16(question + n, 1);
    put16(question + n + 2, 1);
    send_udp(server, 53, question, n + 4u);
}

/* An older modem does not tell its DNS server. At home that is mostly the
 * router, and the router is the first address or the last one. If the server
 * does not answer, the public ones 1.1.1.1 and 8.8.8.8 are left. */
static int find_dns(const struct netdrv_shell *shell, const uint8_t wanted[4], const char *name)
{
    net->addresses = 0;
    ++net->dns_id;
    net->probing = PROBE_DNS;
    for (unsigned i = 0; i < 4 && net->probing; ++i) {
        for (unsigned j = 0; j < 2; ++j) {
            uint8_t server[4];
            if (wanted[0]) {
                memcpy(server, wanted, 4);
            } else if (i < 2 && net->modem_dns[0]) {
                memcpy(server, net->modem_dns, 4);
            } else if (i < 2) {
                memcpy(server, net->ip, 3);
                server[3] = j ? 254 : 1;
            } else {
                memset(server, j ? 8 : 1, 4);
            }
            if (memcmp(server, net->ip, 4))
                ask_dns(server, name);
        }
        const uint32_t end = deadline(1000);
        while (net->probing && !expired(end))
            if (shell->wait(shell->context))
                return CANCELLED;
    }
    const bool found = !net->probing;
    net->probing = PROBE_NONE;
    if (!found)
        memcpy(net->dns, wanted[0] ? wanted : net->modem_dns, 4);
    return found ? DONE : FAILED;
}

/* Any name shows whether a DNS server is there. This one's addresses are of use:
 * the time servers. */
static const char time_name[] = "pool.ntp.org";

/* Sets the clock of the PC. Right after connecting the time servers are known
 * from find_dns(). */
static bool set_clock(const struct netdrv_shell *shell)
{
    int32_t offset;
    if (!shell->time_zone || !*shell->time_zone) {
        print("The clock is not set: the variable TZ is to name the time zone.\n"
              "UTC+2 with summer time is SET TZ=EET-2EEST, without it SET TZ=EET-2.\n");
        return false;
    }
    if (!timezone_offset(shell->time_zone, 0, &offset)) {
        print("The clock is not set: TZ is not a time zone like EET-2EEST.\n");
        return false;
    }
    if (!net->addresses) {
        uint8_t dns[4];
        memcpy(dns, net->dns, 4);
        if (find_dns(shell, dns, time_name) == CANCELLED)
            return false;
    }

    const unsigned servers = net->addresses;
    net->addresses = 0;
    net->time_received = 0;
    net->probing = servers ? PROBE_TIME : PROBE_NONE;
    for (unsigned i = 0; i < 3 && net->probing; ++i) {
        uint8_t request[48] = { 0x23 };             /* version 4, a client */
        net->time_asked = get_uticks();
        put32(request + 40, TIME_COOKIE);           /* the answer repeats them */
        put32(request + 44, net->time_asked);
        send_udp(net->address[i % servers], 123, request, sizeof(request));
        const uint32_t end = deadline(1000);
        while (net->probing && !expired(end))
            if (shell->wait(shell->context)) {
                net->probing = PROBE_NONE;
                print("The clock is not set.\n");
                return false;
            }
    }
    const bool answered = servers && !net->probing;
    net->probing = PROBE_NONE;
    if (!answered) {
        print("No time server answers. The clock is not set.\n");
        return false;
    }

    /* Half of the way there and back, and what has passed since */
    const uint32_t microseconds = (uint32_t)((uint64_t)net->time_fraction * 1000000u >> 32) +
                                  (net->time_received - net->time_asked) / 2u +
                                  (get_uticks() - net->time_received);
    const uint32_t utc = net->time_utc + microseconds / 1000000u;
    timezone_offset(shell->time_zone, utc, &offset);
    const int64_t local = (int64_t)utc + offset;
    const uint32_t second = (uint32_t)(local % 86400);
    struct netdrv_clock clock = {
        .hour = (uint8_t)(second / 3600u), .minute = (uint8_t)(second / 60u % 60u),
        .second = (uint8_t)(second % 60u),
        .hundredth = (uint8_t)(microseconds % 1000000u / 10000u)
    };
    int32_t year;
    uint32_t month, day;
    rtc_civil_from_days((int32_t)(local / 86400), &year, &month, &day);
    clock.year = (uint16_t)year;
    clock.month = (uint8_t)month;
    clock.day = (uint8_t)day;
    if (!shell->set_clock(shell->context, &clock)) {
        print("DOS does not take the time.\n");
        return false;
    }
    const uint32_t minutes = (uint32_t)(offset < 0 ? -offset : offset) / 60u;
    print_format("The clock is set: %04u-%02u-%02u %02u:%02u:%02u, UTC%c%02u:%02u.\n",
                 clock.year, clock.month, clock.day, clock.hour, clock.minute, clock.second,
                 offset < 0 ? '-' : '+', (unsigned)(minutes / 60u), (unsigned)(minutes % 60u));
    return true;
}

/* ZiModem confirms our address at any time, or tells the one it has now:
 * 0.0.0.0 without Wi-Fi. (It has no answer to an LCP echo.) */
static bool modem_answers(const struct netdrv_shell *shell)
{
    net->answered = false;
    for (unsigned i = 0; i < 3 && !net->answered && usbserial_net_link(); ++i) {
        request_ipcp();
        const uint32_t end = deadline(500);
        while (!net->answered && !expired(end))
            if (shell->wait(shell->context))
                return false;
    }
    return net->answered;
}

static int show_state(const struct netdrv_shell *shell)
{
    if (!connected()) {
        print("Not connected. WIFI /? shows how to connect.\n");
        return 1;
    }
    const bool alive = modem_answers(shell);
    print_format("Network: %s\n", net->ssid);
    print_format("IP address: %u.%u.%u.%u\n", net->ip[0], net->ip[1], net->ip[2], net->ip[3]);
    if (net->dns[0])
        print_format("DNS server: %u.%u.%u.%u\n",
                     net->dns[0], net->dns[1], net->dns[2], net->dns[3]);
    print_format("Packet driver: INT 60h, %02X:%02X:%02X:%02X:%02X:%02X\n",
                 net->mac[0], net->mac[1], net->mac[2], net->mac[3], net->mac[4], net->mac[5]);
    print_format("Modem: ZiModem %s, %u baud\n", net->version, (unsigned)net->baud);
    print_format("Packets: %u in, %u out, %u damaged, %u dropped\n",
                 (unsigned)net->packets_in, (unsigned)net->packets_out,
                 (unsigned)net->damaged, (unsigned)net->dropped);
    if (!alive)
        print("The modem does not answer any more. Connect again.\n");
    else if (!net->ip[0])
        print("The modem has lost the Wi-Fi network.\n");
    return alive && net->ip[0] ? 0 : 1;
}

struct options {
    const char *name, *password;        /* no name: the stored network */
    bool list, store, clock;
    uint8_t dns[4];
    uint32_t baud;
};

static int connect(const struct netdrv_shell *shell, const struct options *o, uint32_t baud)
{
    print("Looking for the modem... ESC stops.\n");
    int result = find_modem(shell);
    if (result) {
        if (result == FAILED)
            print("The modem does not answer. It needs ZiModem: Win+F12, USB modem.\n");
        return result;
    }
    if (AT(1000, "ATI4\r") == DONE)
        snprintf(net->version, sizeof(net->version), "%.23s", net->text);
    print_format("ZiModem %s\n", net->version);

    if (o->list) {
        snprintf(net->command, sizeof(net->command), "ATW\r");
        result = at_command(shell, 30000, true);
        if (result == DONE || result == CANCELLED)
            return result;
        print("The modem cannot list the networks.\n");
        return FAILED;
    }

    if (o->name) {
        print_format("Joining \"%s\"...\n", o->name);
        result = join(shell, o->name, o->password);
    } else {
        result = AT(1000, "ATI3\r");
        if (result == DONE && !net->text[0]) {
            print("The modem has no network stored: WIFI name password /S\n");
            return FAILED;
        }
        snprintf(net->ssid, sizeof(net->ssid), "%.35s", net->text);
        print_format("Joining \"%s\"...\n", net->ssid);
        if (result == DONE)
            result = AT(1000, "ATI2\r");
        if (result == DONE && !strcmp(net->text, "0.0.0.0"))
            result = join(shell, NULL, NULL);
    }
    if (result == CANCELLED)
        return result;
    if (result) {
        print("No connection. Check the name, the password and the signal (WIFI /L).\n");
        return FAILED;
    }
    /* Before the speed changes: AT&W stores that, too */
    if (o->store && (result = AT(10000, "AT&W\r")) != DONE) {
        if (result == CANCELLED)
            return result;
        print("The modem could not store the network.\n");
    }

    if (net->baud != baud) {
        /* It changes its speed half a second later, then says OK */
        if (AT(200, "ATB%u\r", (unsigned)baud) == CANCELLED || pause_ms(shell, 500))
            return CANCELLED;
        result = FAILED;
        for (unsigned i = 0; i < 6 && result == FAILED; ++i)
            result = try_speed(shell, baud);
        if (result == FAILED)
            return TIMEOUT;
        if (result)
            return result;
        net->baud = baud;
    }

    result = start_ppp(shell);
    if (result) {
        if (result != CANCELLED)
            print("The modem does not start PPP.\n");
        return result == CANCELLED ? result : FAILED;
    }
    net->mac[0] = 0x02;
    net->mac[1] = 0x4D;
    memcpy(net->mac + 2, net->ip, 4);
    print_format("Connected at %u baud, IP address %u.%u.%u.%u.\n", (unsigned)baud,
                 net->ip[0], net->ip[1], net->ip[2], net->ip[3]);

    result = find_dns(shell, o->dns, time_name);
    if (result == DONE)
        print_format("DNS server %u.%u.%u.%u.\n",
                     net->dns[0], net->dns[1], net->dns[2], net->dns[3]);
    else if (result == FAILED)
        print(net->dns[0] ? "The DNS server does not answer.\n"
                        : "No DNS server found. Give its address: /D:address\n");
    return result == CANCELLED ? result : DONE;
}

/* Takes the modem from COM1 and starts with a clean state */
static bool begin(const struct netdrv_shell *shell)
{
    const uint32_t end = deadline(4000);
    while (!usbserial_net_begin()) {
        if (expired(end)) {
            print("There is no USB modem.\n");
            return false;
        }
        if (shell->wait(shell->context))
            return false;
    }
    memset(net, 0, sizeof(*net));
    net->receive_mode = 3;
    netdrv_active = true;
    return true;
}

static void disconnect(const struct netdrv_shell *shell)
{
    if (netdrv_active && net->mode == MODE_PPP && usbserial_net_link()) {
        send_control(PPP_LCP, TERM_REQ, ++net->request_id, NULL, 0);
        pause_ms(shell, 100);
    }
    stop();
}

/* A word, or a text in quotes. Returns its end, and whether it was in quotes. */
static char *next_word(char *p, char **word, bool *quoted)
{
    while (*p == ' ' || *p == '\t')
        ++p;
    *quoted = *p == '"';
    if (*quoted)
        ++p;
    *word = p;
    while (*p && (*quoted ? *p != '"' : *p != ' ' && *p != '\t'))
        ++p;
    if (*p)
        *p++ = 0;
    return p;
}

static bool parse_number(const char **p, uint32_t max, uint32_t *value)
{
    uint64_t v = 0;
    const char *start = *p;
    while (**p >= '0' && **p <= '9' && v <= max)
        v = v * 10u + (uint32_t)(*(*p)++ - '0');
    *value = (uint32_t)v;
    return *p != start && v <= max;
}

static bool parse_address(const char *p, uint8_t address[4])
{
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t value;
        if ((i && *p++ != '.') || !parse_number(&p, 255, &value))
            return false;
        address[i] = (uint8_t)value;
    }
    return !*p;
}

static bool parse_option(const char *p, struct options *o)
{
    const char option = (char)(p[1] & ~0x20);
    if (option == 'S' && !p[2])
        return o->store = true;
    if (option == 'L' && !p[2])
        return o->list = true;
    if (option == 'T' && !p[2])
        return o->clock = true;
    if (p[1] == 0 || (p[2] != ':' && p[2] != '='))
        return false;
    p += 3;
    if (option == 'B')
        return parse_number(&p, 230400, &o->baud) && !*p && o->baud >= 1200;
    return option == 'D' && parse_address(p, o->dns) && o->dns[0];
}

/* Or a program that has been interrupted for this one has it */
static bool busy(const struct netdrv_shell *shell)
{
    if (!netdrv_active || !net->session)
        return false;
    print("Another program has the network. Close it first.\n");
    return true;
}

static bool not_connected(const struct netdrv_shell *shell)
{
    netdrv_recover(shell);
    if (busy(shell))
        return true;
    if (connected())
        return false;
    print("Not connected. WIFI /? shows how to connect.\n");
    return true;
}

int netdrv_command(CPU *cpu, const struct netdrv_shell *shell, char *args)
{
    struct options o = { .baud = 230400 };
    bool on = false, off = false, valid = true;
    for (;;) {
        char *word;
        bool quoted;
        args = next_word(args, &word, &quoted);
        if (!*word && !quoted)
            break;
        if (!quoted && *word == '/')
            valid = parse_option(word, &o) && valid;
        else if (!quoted && !o.name && !on && !strcasecmp(word, "ON"))
            on = true;
        else if (!quoted && !o.name && !off && !strcasecmp(word, "OFF"))
            off = true;
        else if (!o.name)
            o.name = word;
        else if (!o.password)
            o.password = word;
        else
            valid = false;
    }
    if (!o.password)
        o.password = "";
    /* The modem's command is ATW"name,password" */
    if (!valid || on + off + o.list + (o.name != NULL) > 1 || (o.store && !o.name) ||
        (o.clock && (off || o.list)) ||
        (o.name && (!*o.name || strlen(o.name) > 32 || strlen(o.password) > 64 ||
                    strpbrk(o.name, ",\"") || strchr(o.password, '"')))) {
        print("Invalid parameters. WIFI /? shows them.\n");
        return 1;
    }
    if (!net) {
        print("Set the USB modem to COM1 in the settings, Win+F11. It needs PSRAM.\n");
        return 1;
    }
    netdrv_recover(shell);
    if (!off && busy(shell))
        return 1;
    if (off) {
        disconnect(shell);
        print("Disconnected. COM1 has the modem again.\n");
        return 0;
    }
    if (!on && !o.list && !o.name) {
        if (o.clock && connected() && modem_answers(shell) && net->ip[0])
            return set_clock(shell) ? 0 : 1;
        return show_state(shell);
    }
    if (o.list && connected()) {
        print("Disconnect first: WIFI OFF\n");
        return 1;
    }
    if (on && connected() && modem_answers(shell) && net->ip[0]) {
        const int result = show_state(shell);
        if (o.clock)
            set_clock(shell);
        return result;
    }

    int result;
    uint32_t baud = o.baud;
    for (;;) {
        disconnect(shell);
        if (!begin(shell))
            return 1;
        result = connect(shell, &o, baud);
        if (result != TIMEOUT || baud <= 115200u)
            break;
        /* Lost at the high speed: only a reset brings it back */
        baud = 115200;
        print("No answer at the high speed, trying 115200.\n");
    }
    if (result == DONE && !o.list) {
        if (o.name)
            snprintf(net->ssid, sizeof(net->ssid), "%.35s", o.name);
        install(cpu);
        print("The packet driver is at INT 60h.\n");
        if (o.clock)
            set_clock(shell);
        net->addresses = 0;             /* others the next time */
        return 0;
    }
    if (result == TIMEOUT)
        print("The modem is lost after the change of speed. Try /B:57600.\n");
    if (result == CANCELLED)
        print("Stopped.\n");
    stop();                             /* it resets the modem */
    return result == DONE ? 0 : 1;
}

/* A name or an address: for DNS, and for the modem's command line */
static bool valid_host(const char *name)
{
    uint32_t label = 0;
    for (uint32_t i = 0; i < HOST_SIZE; ++i) {
        const char c = name[i];
        if (c == '.' || !c) {
            if (!label || label > 63)
                return false;
            if (!c)
                return true;
            label = 0;
        } else if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                   (c >= 'A' && c <= 'Z') || c == '-' || c == '_') {
            ++label;
        } else {
            return false;
        }
    }
    return false;
}

/* ---- The PING command ---------------------------------------------------- */

#define PING_MAX (NET_MTU - 20u - 8u)

static void send_ping(const uint8_t to[4], uint32_t size)
{
    uint8_t *packet = (uint8_t *)net->download.line;
    memset(packet, 0, 8);
    packet[0] = ICMP_ECHO;
    put16(packet + 4, PROBE_PORT);
    put16(packet + 6, ++net->ping_number);
    for (uint32_t i = 0; i < size; ++i)
        packet[8 + i] = (uint8_t)('a' + i % 23u);
    packet[8 + size] = 0;               /* the sum is of whole words */
    put16(packet + 2, ip_checksum(packet, 8 + size));
    net->probing = PROBE_PING;
    net->time_asked = get_uticks();
    send_ip(to, 1, packet, packet + 8, size);
}

int netdrv_ping(const struct netdrv_shell *shell, char *args)
{
    uint32_t count = 4, size = 32, timeout = 2000;
    bool endless = false, valid = true;
    const char *name = NULL;
    for (;;) {
        char *word, *number;
        bool quoted;
        args = next_word(args, &word, &quoted);
        if (!*word)
            break;
        if (*word != '-' && *word != '/') {
            valid = valid && !name && valid_host(word);
            name = word;
            continue;
        }
        const char option = word[1] ? (char)(word[1] & ~0x20) : 0;
        valid = valid && option && !word[2];
        if (option == 'T') {
            endless = true;
            continue;
        }
        uint32_t *value = option == 'N' ? &count : option == 'L' ? &size :
                          option == 'W' ? &timeout : NULL;
        args = next_word(args, &number, &quoted);
        const char *p = number;
        valid = valid && value && parse_number(&p, 60000, value) && !*p;
    }
    if (!valid || !name || !count || size > PING_MAX) {
        print("Invalid parameters. PING /? shows them.\n");
        return 1;
    }
    if (not_connected(shell))
        return 1;

    uint8_t to[4];
    if (!parse_address(name, to)) {
        uint8_t dns[4];
        memcpy(dns, net->dns, 4);
        const int result = find_dns(shell, dns, name);
        if (result || !net->addresses) {
            print(result == CANCELLED ? "Stopped.\n" :
                  result ? "The DNS server does not answer.\n" :
                           "The DNS server does not know this name.\n");
            return 1;
        }
        memcpy(to, net->address[0], 4);
        net->addresses = 0;
        print_format("%.119s has the address ", name);
    }
    print_format("%u.%u.%u.%u, %u bytes of data:\n",
                 to[0], to[1], to[2], to[3], (unsigned)size);

    uint32_t sent = 0, received = 0, shortest = ~0u, longest = 0, sum = 0;
    bool stopped = false;
    while (!stopped && (endless || sent < count) && usbserial_net_link()) {
        const uint32_t next = deadline(1000), end = deadline(timeout);
        send_ping(to, size);
        while (net->probing && !expired(end) && !stopped)
            stopped = shell->wait(shell->context);
        const bool answered = !net->probing;
        net->probing = PROBE_NONE;
        if (stopped && !answered)
            break;
        ++sent;
        const uint8_t *from = net->ping_from;
        const uint32_t ms = (net->time_received - net->time_asked + 500u) / 1000u;
        if (!answered) {
            print("No answer.\n");
        } else if (net->ping_type != ICMP_REPLY) {
            print_format("%u.%u.%u.%u: %s\n", from[0], from[1], from[2], from[3],
                         net->ping_type == ICMP_EXPIRED ? "TTL expired on the way"
                                                        : "destination not reachable");
        } else {
            print_format("%u.%u.%u.%u: %u bytes, %u ms, TTL %u\n", from[0], from[1], from[2],
                         from[3], (unsigned)net->ping_size, (unsigned)ms, net->ping_ttl);
            ++received;
            sum += ms;
            if (ms < shortest)
                shortest = ms;
            if (ms > longest)
                longest = ms;
        }
        while (!stopped && !expired(next) && (endless || sent < count))
            stopped = shell->wait(shell->context);
    }

    print_format("Sent %u, received %u, lost %u.\n", (unsigned)sent, (unsigned)received,
                 (unsigned)(sent - received));
    if (received)
        print_format("Shortest %u ms, longest %u ms, average %u ms.\n", (unsigned)shortest,
                     (unsigned)longest, (unsigned)(sum / received));
    else if (!stopped && !modem_answers(shell))
        print("The modem does not answer any more. Connect again.\n");
    else if (!stopped && !net->ip[0])
        print("The modem has lost the Wi-Fi network.\n");
    return received ? 0 : 1;
}

/* ---- The WGET command ----------------------------------------------------
 *
 * The modem's command mode: ATCS"host:443" opens a TLS connection (it does not
 * check the certificate), ATC"host:80" a plain one, ATS42=<CRC-8>T<n> sends the
 * n bytes that follow. ATF3 lets the modem send only what it is asked for: for every
 * XON a packet
 *
 *     [ connection number length CRC-8 ] CR LF, the bytes
 *
 * of S40 bytes at most, with length 0 if there is nothing yet. ATL repeats the
 * last one, or the one before. So nothing is lost on the way, whatever happens
 * to a byte, and the file is written at the speed that the disk has. */

#define PACKET_SIZE     255u            /* the modem's CRC-8 is of 255 bytes at most */
#define PACKETS_AHEAD   2u              /* what ATL can repeat */
#define REDIRECTS       8u
#define KEEP_TIME       120u            /* seconds without a request, then a new connection */

static uint8_t crc8(const uint8_t *p, uint32_t len)
{
    uint8_t crc = 0;
    while (len--) {
        crc ^= *p++;
        for (unsigned i = 0; i < 8; ++i)
            crc = crc & 1u ? crc >> 1 ^ 0x8Cu : crc >> 1;
    }
    return crc;
}

/* /a/./b/../c is /a/c */
static void remove_dots(char *path)
{
    char *to = path;
    const char *from = path;
    while (*from == '/') {
        const uint32_t len = 1u + (uint32_t)strcspn(from + 1, "/?");
        const bool up = len == 3 && from[1] == '.' && from[2] == '.';
        while (up && to > path && *--to != '/') {}
        if (!up && !(len == 2 && from[1] == '.')) {
            memmove(to, from, len);
            to += len;
        } else if (from[len] != '/') {
            *to++ = '/';
        }
        from += len;
    }
    memmove(to, from, strlen(from) + 1u);
}

/* What follows the first `at` characters of the path. What a request cannot
 * contain, like a space or a letter that is not ASCII, becomes %XX. */
static bool set_path(struct netdrv_address *a, uint32_t at, const char *path)
{
    at += a->path;
    if (at == a->path && *path != '/')
        a->url[at++] = '/';
    for (; *path && *path != '#'; ++path) {
        const uint8_t c = (uint8_t)*path;
        if (at + 4u > sizeof(a->url))
            return false;
        if (c > ' ' && c < 0x7F)
            a->url[at++] = (char)c;
        else
            at += (uint32_t)snprintf(a->url + at, 4, "%%%02X", c);
    }
    a->url[at] = 0;
    remove_dots(a->url + a->path);
    return true;
}

/* host, host:port, and the path */
static bool set_host(struct netdrv_address *a, const char *text, bool secure)
{
    const uint32_t len = (uint32_t)strcspn(text, ":/?#");
    char port[8] = "";
    if (len >= sizeof(a->host))
        return false;
    memcpy(a->host, text, len);
    a->host[len] = 0;
    text += len;
    a->secure = secure;
    a->port = secure ? 443 : 80;
    if (*text == ':') {
        ++text;
        if (!parse_number(&text, 65535, &a->port) || !a->port)
            return false;
    }
    if (!valid_host(a->host) || (*text && !strchr("/?#", *text)))
        return false;
    if (a->port != (secure ? 443u : 80u))
        snprintf(port, sizeof(port), ":%u", (unsigned)a->port);
    a->path = (uint32_t)snprintf(a->url, sizeof(a->url), "http%s://%s%s", secure ? "s" : "",
                                 a->host, port);
    return set_path(a, 0, text);
}

static bool set_url(struct netdrv_address *a, const char *url)
{
    if (!strncasecmp(url, "http://", 7))
        return set_host(a, url + 7, false);
    return set_host(a, strncasecmp(url, "https://", 8) ? url : url + 8, true);
}

/* Another address, or one relative to the last: a link, or where the server
 * sends us */
static bool follow(struct netdrv_address *a, const char *to)
{
    if (!strncasecmp(to, "http://", 7) || !strncasecmp(to, "https://", 8))
        return set_url(a, to);
    if (to[0] == '/' && to[1] == '/')
        return set_host(a, to + 2, a->secure);
    if (to[strcspn(to, ":/?#")] == ':')
        return false;                   /* neither http nor https */
    if (!*to || *to == '#')
        return true;
    const char *const path = a->url + a->path;
    uint32_t keep = 0;
    if (*to != '/') {
        keep = (uint32_t)strcspn(path, "?");
        if (*to != '?')
            while (path[keep - 1u] != '/')
                --keep;
    }
    return set_path(a, keep, to);
}

bool netdrv_url_join(struct netdrv_address *to, const char *base, const char *link)
{
    if (!base || !*base)
        return set_url(to, link);
    return (base == to->url || set_url(to, base)) && follow(to, link);
}

/* The name for the file, 8.3, from the end of the path */
void netdrv_file_name(char *name, const char *url)
{
    const char *path = strstr(url, "://");
    path = path ? path + 3 : url;
    path += strcspn(path, "/?#");
    const uint32_t end = (uint32_t)strcspn(path, "?#");
    uint32_t start = end, dot = end;
    while (start && path[start - 1u] != '/')
        --start;
    if (start == end) {
        strcpy(name, "INDEX.HTM");
        return;
    }
    for (uint32_t i = start + 1u; i < end; ++i)
        if (path[i] == '.')
            dot = i;
    for (uint32_t i = start; i < end; ++i) {
        const char c = path[i];
        if (i == dot)
            *name++ = '.';
        else if (i < dot ? i < start + 8u : i < dot + 4u)
            *name++ = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || c == '-' ? c :
                      c >= 'a' && c <= 'z' ? (char)(c - 0x20) : '_';
    }
    *name = 0;
}

static int send_bytes(const struct netdrv_shell *shell, const void *data, uint32_t len)
{
    const uint8_t *p = data;
    const uint32_t end = deadline(3000);
    while (len) {
        const uint32_t n = usbserial_net_write(p, len);
        p += n;
        len -= n;
        if (!usbserial_net_link() || expired(end))
            return TIMEOUT;
        if (len && shell->wait(shell->context))
            return CANCELLED;
    }
    return DONE;
}

/* The modem leaves PPP, or whatever else it is doing, and listens to commands */
static int command_mode(const struct netdrv_shell *shell, uint32_t ms)
{
    const uint32_t end = deadline(ms);
    int result;
    do {
        net->mode = MODE_PPP;
        send_control(PPP_LCP, TERM_REQ, ++net->request_id, NULL, 0);
        if (pause_ms(shell, 100))
            return CANCELLED;
        net->mode = MODE_AT;
        net->ipcp_ours = net->lcp_ours = false;
        result = try_speed(shell, net->baud);
    } while (result == FAILED && !expired(end) && usbserial_net_link());
    return result;
}

/* "[ connection number length CRC-8 ]". The number may be -1 for 255. */
static bool parse_packet(const char *p, uint32_t *crc)
{
    struct download *d = &net->download;
    uint32_t connection, number;
    if (strncmp(p, "[ ", 2))
        return false;
    p += 2;
    if (!parse_number(&p, 0xFFFFFF, &connection) || connection != d->connection || *p++ != ' ')
        return false;
    const bool negative = *p == '-';
    p += negative;
    if (!parse_number(&p, 255, &number) || *p++ != ' ' ||
        !parse_number(&p, 255, &d->length) || *p++ != ' ' || !parse_number(&p, 255, crc))
        return false;
    d->number = (uint8_t)(negative ? 0u - number : number);
    return !strcmp(p, " ]");
}

static int read_packet(const struct netdrv_shell *shell)
{
    struct download *d = &net->download;
    const uint32_t end = deadline(1500);
    uint32_t crc = 0, have = 0;
    bool header = false;
    net->line_len = 0;
    for (;;) {
        while (!header && next_line()) {
            header = parse_packet(net->line, &crc);
            if (!strncmp(net->line, "NO CARRIER", 10))
                d->closed = true;
        }
        /* The line ends with CR. LF is still to come. */
        const uint8_t *data;
        uint32_t count;
        while (header && have <= d->length && (count = usbserial_net_rx(&data)) != 0) {
            if (!have) {
                count = 1;
            } else {
                if (count > d->length + 1u - have)
                    count = d->length + 1u - have;
                memcpy(d->packet + have - 1u, data, count);
            }
            have += count;
            usbserial_net_rx_done(count);
        }
        if (header && have > d->length)
            return crc8(d->packet, d->length) == crc ? DONE : FAILED;
        if (!usbserial_net_link() || expired(end))
            return TIMEOUT;
        if (shell->wait(shell->context))
            return CANCELLED;
    }
}

/* The last packet once more, or the one before it */
static int repeat_packet(const struct netdrv_shell *shell, bool before)
{
    int result = until_silence(shell);
    if (result)
        return result;
    snprintf(net->command, sizeof(net->command), "\rATL%s%u\r", before ? "0" : "",
             (unsigned)net->download.connection);
    result = send_bytes(shell, net->command, (uint32_t)strlen(net->command));
    return result ? result : read_packet(shell);
}

static void end_progress(const struct netdrv_shell *shell)
{
    if (net->download.progress)
        print("\n");
    net->download.progress = false;
}

static void tell(const struct netdrv_shell *shell, const char *text)
{
    end_progress(shell);
    print(text);
}

static bool put_data(const struct netdrv_shell *shell, const uint8_t *data, uint32_t len)
{
    struct download *d = &net->download;
    if (d->sink) {
        d->received += len;
        d->stopped = !d->sink->data(shell->context, data, len);
        return !d->stopped;
    }
    if (shell->write(shell->context, d->file, data, len) != (int)len) {
        end_progress(shell);
        print_format("%.100s cannot be written. Is the disk full?\n", d->name);
        return false;
    }
    d->received += len;
    return true;
}

/* The value of a field in the answer's head, or NULL */
static const char *field(const char *line, const char *name)
{
    const size_t len = strlen(name);
    if (strncasecmp(line, name, len) || line[len] != ':')
        return NULL;
    line += len + 1;
    while (*line == ' ' || *line == '\t')
        ++line;
    return line;
}

/* The head of the answer is complete */
static bool begin_file(const struct netdrv_shell *shell)
{
    struct download *d = &net->download;
    if (d->status < 200) {              /* the real one follows */
        d->state = HEAD_STATUS;
        return true;
    }
    if (d->moved) {
        d->state = COMPLETE;
        d->lasts = false;               /* there may be a page that says so */
        return true;
    }
    if (d->chunked)
        d->limited = false;
    if (d->sink) {
        const dos_net_answer answer = {
            .status = d->status, .type = d->type, .url = d->to.url, .length = d->left,
            .limited = d->limited, .gzip = d->gzip
        };
        if (!d->sink->begin(shell->context, &answer)) {
            d->stopped = true;
            return false;
        }
        if (d->status == 204 || d->status == 304 || d->head_only) {
            d->chunked = false;
            d->limited = true;
            d->left = 0;
        }
    } else if (d->status != 200) {
        print("The server does not say where the file is.\n");
        return false;
    } else {
        d->file = shell->open(shell->context, d->name, true);
        if (d->file < 0) {
            print_format("%.100s cannot be created.\n", d->name);
            return false;
        }
    }
    d->started = get_uticks();
    d->total = d->left;
    d->state = d->chunked ? CHUNK_SIZE : d->limited && !d->left ? COMPLETE : BODY;
    if (!d->chunked && !d->limited)
        d->lasts = false;               /* its end is the answer's */
    return true;
}

static bool take_line(const struct netdrv_shell *shell)
{
    struct download *d = &net->download;
    const char *line = d->line, *value;
    uint32_t n = 0;
    switch (d->state) {
    case HEAD_STATUS:
        d->moved = d->chunked = d->limited = d->gzip = false;
        d->type[0] = 0;
        d->left = 0;
        if (strncmp(line, "HTTP/1.", 7) || strlen(line) < 12) {
            if (!d->reused)
                print("This is not a web server.\n");
            return false;
        }
        d->lasts = d->sink && line[7] == '1';
        value = line + 9;
        parse_number(&value, 999, &n);
        if (d->reused && n == 408)      /* it says so and closes what was idle for long */
            return false;
        d->reused = false;
        d->status = (uint16_t)n;
        if ((n >= 100 && n <= 200) || d->sink)
            ;
        else if (n != 301 && n != 302 && n != 303 && n != 307 && n != 308) {
            print_format("The server answers: %.100s\n", line + 9);
            return false;
        }
        d->state = HEAD_FIELDS;
        return true;
    case HEAD_FIELDS:
        if (!*line)
            return begin_file(shell);
        if (d->sink && d->sink->field && !d->sink->field(shell->context, d->to.url, line)) {
            d->stopped = true;
            return false;
        }
        if (d->status / 100u == 3 && (value = field(line, "Location")) != NULL) {
            if (!follow(&d->to, value)) {
                print("The server sends us to an address that is not http or https.\n");
                return false;
            }
            d->moved = true;
        } else if ((value = field(line, "Content-Length")) != NULL) {
            /* DOS has no longer files */
            if (!parse_number(&value, 0x7FFFFFFF, &d->left)) {
                print("The file is too long.\n");
                return false;
            }
            d->limited = true;
        } else if ((value = field(line, "Transfer-Encoding")) != NULL) {
            d->chunked = !strncasecmp(value, "chunked", 7);
        } else if ((value = field(line, "Connection")) != NULL) {
            for (; *value; ++value)
                if (!strncasecmp(value, "close", 5))
                    d->lasts = false;
        } else if ((value = field(line, "Content-Encoding")) != NULL) {
            d->gzip = !strncasecmp(value, "gzip", 4) || !strncasecmp(value, "x-gzip", 6);
        } else if ((value = field(line, "Content-Type")) != NULL) {
            snprintf(d->type, sizeof(d->type), "%s", value);
        }
        return true;
    case CHUNK_SIZE:
        for (; *line; ++line) {
            const char c = (char)(*line | 0x20);
            if (*line >= '0' && *line <= '9')
                n = n << 4 | (uint32_t)(*line - '0');
            else if (c >= 'a' && c <= 'f')
                n = n << 4 | (uint32_t)(c - 'a' + 10);
            else
                break;
        }
        if (line == d->line)
            break;
        d->left = n;
        d->state = n ? CHUNK : TRAILER;
        return true;
    case CHUNK_END:
        if (*line)
            break;
        d->state = CHUNK_SIZE;
        return true;
    default:                            /* TRAILER */
        if (!*line)
            d->state = COMPLETE;
        return true;
    }
    tell(shell, "The answer of the server is damaged.\n");
    return false;
}

static bool take_packet(const struct netdrv_shell *shell)
{
    struct download *d = &net->download;
    const uint8_t *p = d->packet;
    uint32_t len = d->length;
    while (len && d->state != COMPLETE) {
        if (d->state == BODY || d->state == CHUNK) {
            const bool limited = d->limited || d->state == CHUNK;
            const uint32_t n = limited && len > d->left ? d->left : len;
            if (!put_data(shell, p, n))
                return false;
            p += n;
            len -= n;
            if (limited && !(d->left -= n))
                d->state = d->state == CHUNK ? CHUNK_END : COMPLETE;
            continue;
        }
        const char c = (char)*p++;
        --len;
        if (c == '\n') {
            d->line[d->line_len] = 0;
            d->line_len = 0;
            if (!take_line(shell))
                return false;
        } else if (c != '\r' && d->line_len < sizeof(d->line) - 1u) {
            d->line[d->line_len++] = c;
        }
    }
    if (len)                            /* more than the answer */
        d->lasts = false;
    return true;
}

static uint32_t download_speed(void)    /* bytes in a second */
{
    const uint32_t ms = (get_uticks() - net->download.started) / 1000u;
    return (uint32_t)((uint64_t)net->download.received * 1000u / (ms ? ms : 1u));
}

static void show_progress(const struct netdrv_shell *shell)
{
    struct download *d = &net->download;
    char total[24] = "";
    if (d->limited)
        snprintf(total, sizeof(total), " of %u", (unsigned)(d->total / 1024u));
    print_format("\r%u%s KB, %u KB/s   ", (unsigned)(d->received / 1024u), total,
                 (unsigned)(download_speed() / 1024u));
    d->progress = true;
}

/* A byte was damaged. The modem has sent up to PACKETS_AHEAD packets since the
 * last good one, or none, if it has not heard the question. Asking for new ones
 * before that is clear would push the lost one out of its memory.
 * After DONE the packet is the expected one, or the last good one: then nothing
 * was lost. `repeat` tells that the one after it has been sent, too. */
static int repair(const struct netdrv_shell *shell, bool *repeat)
{
    const struct download *d = &net->download;
    int result = FAILED;
    for (unsigned i = 0; i < 8 && result != CANCELLED && usbserial_net_link(); ++i) {
        result = repeat_packet(shell, false);
        if (result != DONE)
            continue;
        if (d->number == d->expected || d->number == (uint8_t)(d->expected - 1u))
            return DONE;
        result = repeat_packet(shell, true);
        if (result != DONE)
            continue;
        *repeat = d->number == d->expected;
        if (*repeat)
            return DONE;
        result = FAILED;
    }
    return result == CANCELLED ? result : FAILED;
}

/* Asks for packets until the answer is complete. GONE: the connection was there
 * for an earlier request, and the server has closed it instead of an answer. */
static int receive(const struct netdrv_shell *shell)
{
    static const uint8_t xon = 0x11;
    struct download *d = &net->download;
    uint32_t end = deadline(d->reused ? 15000 : 30000), shown = deadline(1000);
    unsigned asked = 0, repairs = 0;
    bool idle = false;                  /* the server has sent nothing yet */
    bool repeat = false;                /* the modem has sent the next one before */
    while (d->state != COMPLETE) {
        int result = DONE;
        while (!repeat && asked < PACKETS_AHEAD && !(idle && asked) && !result) {
            result = send_bytes(shell, &xon, 1);
            ++asked;
        }
        if (!result)
            result = repeat ? repeat_packet(shell, false) : read_packet(shell);
        repeat = false;
        asked -= asked != 0;
        if (result == CANCELLED)
            return result;
        if (result == DONE && d->number != d->expected)
            result = FAILED;
        if (result == DONE) {
            repairs = 0;
        } else {
            asked = 0;
            result = ++repairs > 8 ? FAILED : repair(shell, &repeat);
            if (result == CANCELLED)
                return result;
            if (result) {
                tell(shell, usbserial_net_link() ?
                     "Too many errors on the line to the modem. Try WIFI ON /B:115200.\n" :
                     "The modem is gone.\n");
                return FAILED;
            }
            if (d->number != d->expected)
                continue;
        }
        d->expected++;
        if (d->length) {
            idle = false;
            end = deadline(30000);
            if (!take_packet(shell))
                return d->reused ? GONE : FAILED;
        } else if (d->closed) {
            if (d->state == BODY && !d->limited)
                break;
            if (d->reused)
                return GONE;
            tell(shell, "The server has closed the connection too early.\n");
            return FAILED;
        } else if (expired(end)) {
            if (d->reused)
                return GONE;
            tell(shell, "The server does not send any more.\n");
            return FAILED;
        } else {
            idle = true;
            if (pause_ms(shell, 10))
                return CANCELLED;
        }
        if (d->file >= 0 && expired(shown)) {
            shown = deadline(500);
            show_progress(shell);
        }
    }
    /* The modem answers for each packet that it was asked for, now with empty ones */
    d->lasts = d->lasts && !repeat && !d->closed;
    for (; d->lasts && asked; --asked)
        d->lasts = read_packet(shell) == DONE && d->number == d->expected++ && !d->length && !d->closed;
    return DONE;
}

/* To the server, in pieces that the modem checks */
static int send_data(const struct netdrv_shell *shell, const char *p, uint32_t left)
{
    unsigned failures = 0;
    while (left) {
        const uint32_t n = left < PACKET_SIZE ? left : PACKET_SIZE;
        snprintf(net->command, sizeof(net->command), "ATS42=%uT%u\r",
                 crc8((const uint8_t *)p, n), (unsigned)n);
        int result = send_bytes(shell, net->command, (uint32_t)strlen(net->command));
        if (!result)
            result = send_bytes(shell, p, n);
        net->command[0] = 0;
        if (!result)
            result = at_command(shell, 10000, false);
        if (result == DONE) {
            p += n;
            left -= n;
            failures = 0;
        } else if (result == CANCELLED || until_silence(shell)) {
            return CANCELLED;
        } else if (net->download.reused) {
            return GONE;
        } else if (++failures > 2) {
            print("The server does not take the request.\n");
            return FAILED;
        }
    }
    return DONE;
}

static int send_request(const struct netdrv_shell *shell, const char *p)
{
    return send_data(shell, p, (uint32_t)strlen(p));
}

/* The head of the request, in pieces: what the program adds may be long.
 * redirected: it is a GET now, whatever it was. */
static int send_head(const struct netdrv_shell *shell, const dos_net_request *request,
                     const char *body, uint32_t length, bool redirected)
{
    struct download *d = &net->download;
    const struct netdrv_address *a = &d->to;
    const char *const host = strstr(a->url, "://") + 3;
    const bool sink = d->sink != NULL;
    const char *fields = request && request->fields ? request->fields(shell->context, a->url) :
                         NULL;
    const char *const method = body ? "POST" : "GET";
    uint32_t n = (uint32_t)snprintf(d->line, sizeof(d->line), "%.16s %s HTTP/1.1\r\nHost: %.*s\r\n",
                                    request && request->method && !redirected ? request->method :
                                    method, a->url + a->path, (int)(a->url + a->path - host), host);
    int result = send_request(shell, d->line);
    n = (uint32_t)snprintf(d->line, sizeof(d->line), "User-Agent: %s\r\nAccept: %.200s\r\n%s",
                           sink ? "Mozilla/5.0 (compatible; murm386)" : "murm386",
                           request && request->accept ? request->accept : "*/*",
                           sink ? "Accept-Encoding: gzip\r\n" : "");
    if (body)
        n += (uint32_t)snprintf(d->line + n, sizeof(d->line) - n,
                                "Content-Type: %.120s\r\nContent-Length: %lu\r\n",
                                request && request->type ? request->type :
                                "application/x-www-form-urlencoded", (unsigned long)length);
    n += (uint32_t)snprintf(d->line + n, sizeof(d->line) - n, "Connection: %s\r\n%s",
                            sink ? "keep-alive" : "close", fields ? "" : "\r\n");
    if (!result)
        result = send_request(shell, d->line);
    if (!result && fields) {
        result = send_request(shell, fields);
        if (!result)
            result = send_request(shell, "\r\n");
    }
    return result;
}

/* One request and its answer. body: the fields of a form for POST, or NULL.
 * d->reused: through the connection that is there. GONE: it is not any more. */
static int fetch(const struct netdrv_shell *shell, const dos_net_request *request,
                 const char *body, bool redirected)
{
    struct download *d = &net->download;
    const uint32_t length = !body ? 0 : request && request->length ? request->length :
                            (uint32_t)strlen(body);
    d->closed = false;
    d->state = HEAD_STATUS;
    d->line_len = 0;
    int result = d->reused ? AT(1000, "ATC\r") :
                 AT(60000, "ATC%s\"%s:%u\"\r", d->to.secure ? "S" : "", d->to.host,
                    (unsigned)d->to.port);
    if (result == CANCELLED)
        return result;
    if (result) {
        if (d->reused)
            return GONE;
        print("No connection.\n");
        return result;
    }
    /* CONNECT or CONNECTED, and the number */
    const char *p = net->line + strcspn(net->line, " ");
    uint32_t number = 0;
    p += *p == ' ';
    parse_number(&p, 0xFFFFFF, &number);
    if (!d->reused)
        d->expected = 1;
    else if (number != d->connection)
        return GONE;
    d->connection = number;

    result = send_head(shell, request, body, length, redirected);
    if (!result && length)
        result = send_data(shell, body, length);
    if (result)
        return result;
    return receive(shell);
}

/* From PPP, or from a request that was given up, to the commands above */
static int leave_ppp(const struct netdrv_shell *shell)
{
    const bool stale = net->download.stale;
    int result = command_mode(shell, stale ? 0 : 3000);
    if (result == FAILED && stale && usbserial_net_link()) {
        print("The modem is still busy with the connection. ESC gives it up.\n");
        result = command_mode(shell, 60000);
    }
    if (result == DONE)
        result = AT(1000, "ATE0X1R1F3S40=%uS45=4\r", PACKET_SIZE);
    if (result == DONE && stale)
        AT(5000, "ATH\r");
    if (result && result != CANCELLED)
        print("The modem does not answer.\n");
    return result;
}

/* Back to the packet driver */
static void enter_ppp(const struct netdrv_shell *shell)
{
    int result = leave_ppp(shell);
    if (result == DONE) {
        AT(5000, "ATHF4\r");
        result = start_ppp(shell);
    }
    if (result) {
        print("The connection of the modem is lost. WIFI /? shows how to connect.\n");
        stop();
    }
}

/* The modem is without a connection from here on */
static int hang_up(const struct netdrv_shell *shell)
{
    if (net->mode == MODE_AT && !net->download.stale) {
        const int result = AT(3000, "\rATH\r");
        if (result == DONE || result == CANCELLED)
            return result;
        net->download.stale = true;
    }
    return leave_ppp(shell);
}

/* The connection stays for the next request, if that is to the same server: a
 * new one costs a second or more with https. The server may close it at any
 * time, then the request is sent again through a new one. What may change
 * something there must not be sent twice, so it always gets a new one. */
int netdrv_http_get(const struct netdrv_shell *shell, const dos_net_request *request,
                    const dos_net_sink *sink)
{
    struct download *d = &net->download;
    const char *body = request->body;
    bool redirected = false;
    if (!netdrv_active || !net->session || !usbserial_net_link()) {
        print("The modem is gone.\n");
        return DOS_NET_FAILED;
    }
    if (!set_url(&d->to, request->url)) {
        print("This is not an address like https://host/path.\n");
        return DOS_NET_FAILED;
    }
    d->head_only = request->method && !strcmp(request->method, "HEAD");
    d->reused = d->open && !d->stale && net->mode == MODE_AT && !body &&
                (d->head_only || !request->method || !strcmp(request->method, "GET")) &&
                strlen(d->peer) == d->to.path && !memcmp(d->peer, d->to.url, d->to.path) &&
                get_uticks() - d->idle < KEEP_TIME * 1000000u;
    d->open = d->lasts = false;
    int result = d->reused ? DONE : hang_up(shell);
    d->stale = true;
    d->stopped = false;
    d->sink = sink;
    d->file = -1;
    d->received = 0;
    for (unsigned i = 0; result == DONE; ++i) {
        result = fetch(shell, request, body, redirected);
        if (result == GONE) {
            d->reused = d->stale = false;
            result = hang_up(shell);
            d->stale = true;
            if (!result)
                result = fetch(shell, request, body, redirected);
        }
        d->reused = false;
        if (result || !d->moved)
            break;
        if (i == REDIRECTS) {
            print("The server sends us in a circle.\n");
            result = FAILED;
            break;
        }
        if (d->status < 307 && !d->head_only) {
            body = NULL;                /* the answer is at the other address */
            redirected = true;
        }
        print_format("Connecting to %.119s... ESC stops.\n", d->to.host);
        AT(5000, "ATH\r");
    }
    d->sink = NULL;
    d->stale = result != DONE;
    if (result == DONE && d->lasts) {
        d->open = true;
        d->idle = get_uticks();
        snprintf(d->peer, sizeof(d->peer), "%.*s", (int)d->to.path, d->to.url);
    }
    return result == DONE ? DOS_NET_DONE :
           result == CANCELLED || d->stopped ? DOS_NET_CANCELLED : DOS_NET_FAILED;
}

void netdrv_http_progress(uint32_t *received, uint32_t *speed)
{
    *received = net ? net->download.received : 0;
    *speed = net && net->download.started ? download_speed() : 0;
}

int netdrv_http_begin(const struct netdrv_shell *shell)
{
    if (not_connected(shell))
        return netdrv_active && net->session ? DOS_NET_BUSY : DOS_NET_OFFLINE;
    memset(&net->download, 0, sizeof(net->download));
    net->session = true;
    net->owner = fdos_dos_cu_psp();
    return DOS_NET_DONE;
}

void netdrv_http_end(const struct netdrv_shell *shell)
{
    if (!netdrv_active)
        return;
    net->session = false;
    if (net->mode == MODE_AT)
        enter_ppp(shell);
}

bool netdrv_abandoned(void) { return netdrv_active && net->abandoned; }

void netdrv_recover(const struct netdrv_shell *shell)
{
    if (!netdrv_abandoned())
        return;
    net->abandoned = false;
    net->download.stale = true;         /* it may have ended in the middle */
    netdrv_http_end(shell);
}

void netdrv_state(dos_net_state *state)
{
    const uint32_t size = state->size;
    memset(state, 0, size);
    state->size = size;
    state->modem = net != NULL;
    if (!netdrv_active)
        return;
    state->busy = net->session;
    state->connected = net->ipcp_ours || net->session || net->abandoned;
    memcpy(state->ip, net->ip, 4);
    memcpy(state->dns, net->dns, 4);
    state->baud = net->baud;
    snprintf(state->network, sizeof(state->network), "%s", net->ssid);
    snprintf(state->version, sizeof(state->version), "%s", net->version);
}

int netdrv_download(const struct netdrv_shell *shell, char *args)
{
    char *url = NULL, *name = NULL;
    bool overwrite = false, valid = true;
    for (;;) {
        char *word;
        bool quoted;
        args = next_word(args, &word, &quoted);
        if (!*word)
            break;
        if (!quoted && !strcasecmp(word, "/Y"))
            overwrite = true;
        else if (!url)
            url = word;
        else if (!name)
            name = word;
        else
            valid = false;
    }
    if (!valid || !url || *url == '/') {
        print("Invalid parameters. WGET /? shows them.\n");
        return 1;
    }
    if (not_connected(shell))
        return 1;

    struct download *d = &net->download;
    memset(d, 0, sizeof(*d));
    d->file = -1;
    if (*url == '@') {
        /* Longer than a line of DOS */
        const int file = shell->open(shell->context, url + 1, false);
        const int len = file < 0 ? 0 :
                        shell->read(shell->context, file, d->line, sizeof(d->line) - 1u);
        if (file >= 0)
            shell->close(shell->context, file);
        if (len <= 0) {
            print_format("%.100s cannot be read.\n", url + 1);
            return 1;
        }
        d->line[strcspn(d->line, " \t\r\n\x1A")] = 0;
        url = d->line;
    }
    if (!set_url(&d->to, url)) {
        print("This is not an address like https://host/path.\n");
        return 1;
    }
    const size_t len = name ? strlen(name) : 0;
    if (len + 13u > sizeof(d->name)) {
        print("The name of the file is too long.\n");
        return 1;
    }
    memcpy(d->name, name ? name : "", len + 1u);
    if (!len || strchr("\\/:", name[len - 1u]))
        netdrv_file_name(d->name + len, d->to.url);
    const int file = overwrite ? -1 : shell->open(shell->context, d->name, false);
    if (file >= 0) {
        shell->close(shell->context, file);
        print_format("%.100s exists. /Y overwrites it.\n", d->name);
        return 1;
    }

    print_format("Connecting to %.119s... ESC stops.\n", d->to.host);
    int result = leave_ppp(shell);
    d->stale = true;
    for (unsigned i = 0; result == DONE; ++i) {
        result = fetch(shell, NULL, NULL, false);
        if (result || !d->moved)
            break;
        if (i == REDIRECTS) {
            print("The server sends us in a circle.\n");
            result = FAILED;
            break;
        }
        print_format("The file is at %.119s...\n", d->to.host);
        AT(5000, "ATH\r");
    }
    if (d->file >= 0) {
        const uint32_t speed = download_speed();
        shell->close(shell->context, d->file);
        end_progress(shell);
        if (result) {
            shell->remove(shell->context, d->name);
            print_format("%.100s was not complete and is deleted.\n", d->name);
        } else {
            print_format("%.100s is complete: %u bytes, %u KB/s.\n", d->name,
                         (unsigned)d->received, (unsigned)(speed / 1024u));
        }
    }
    if (result == CANCELLED)
        print("Stopped.\n");

    enter_ppp(shell);
    return result == DONE ? 0 : 1;
}
