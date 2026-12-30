/*
 * TinyUSB's host driver for the RP2350 and drivers/usbhid/usbhost_guard.c on
 * the host, with the registers of the USB controller in memory and, behind
 * them, a controller and interrupt endpoints of devices that miss some ACKs.
 *
 * The controller drops a packet with the wrong data toggle and does not
 * acknowledge it: a device that missed an ACK sends the same packet for ever.
 *
 *   usb_test [seconds] [seed]
 */
#include "usbhost_guard.h"
#include "hardware/structs/usb_dpram.h"
#include "portable/raspberrypi/rp2040/rp2040_usb.h"
#include <sys/mman.h>

uint32_t test_us;
static uint32_t rng = 1;
static uint32_t rnd(void) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return rng; }
static uint32_t below(uint32_t n) { return rnd() % n; }
static void fail(const char *what, uint n) { printf("%u.%03u s, endpoint %u: %s\n", test_us / 1000000u, test_us / 1000u % 1000u, n, what); exit(1); }

/* What the last write to a set or clear alias did */
static void settle(void)
{
    uint32_t *const r = (uint32_t *)USBCTRL_REGS_BASE;
    uint32_t *const set = r + 0x2000 / 4, *const clear = r + 0x3000 / 4;
    for (unsigned k = 0; k < 0x400; ++k) if (set[k] | clear[k]) { r[k] = (r[k] & ~clear[k]) | set[k]; set[k] = clear[k] = 0; }
}

/* The devices */
enum { DEVICES = 5 };
static struct device {
    uint8_t interval, bytes, toggle;
    bool open, gone;
    uint32_t made, sent;            /* packets it had to send; those acknowledged */
    uint32_t next, since;           /* us: of the next packet; since when the last one waits */
    uint32_t heard, worst, twice, losses;
    uint32_t to_arm;                /* us: when the program asks for more, 0: it need not */
    uint8_t buffer[64];
} device[DEVICES] = { { 10, 8, 0 }, { 1, 4, 0 }, { 255, 1, 0 }, { 4, 32, 0 }, { 8, 5, 0 } };

bool tuh_inited(void) { return true; }
bool tuh_edpt_abort_xfer(uint8_t a, uint8_t e) { (void)a; (void)e; return true; }
bool hcd_init(uint8_t rhport, const tusb_rhport_init_t *init);
#undef tuh_init
bool tuh_rhport_init(uint8_t rhport, const tusb_rhport_init_t *init) { return hcd_init(rhport, init); }
tusb_speed_t tuh_speed_get(uint8_t a) { (void)a; return TUSB_SPEED_FULL; }

void __real_hcd_event_handler(hcd_event_t const *e, bool in_isr)
{
    (void)in_isr;
    if (e->event_id != HCD_EVENT_XFER_COMPLETE) return;
    struct device *const d = &device[e->dev_addr - 1u];
    uint32_t n;
    if (e->xfer_complete.len != d->bytes) fail("a packet of a wrong length", e->dev_addr);
    memcpy(&n, d->buffer, d->bytes < 4 ? 1 : 4);
    if (d->bytes < 4) n = d->heard + (uint8_t)(n - d->heard);
    if (n == d->heard && d->heard) ++d->twice;
    else if (n != d->heard + 1u && !d->gone) fail("a packet is missing", e->dev_addr);
    d->gone = false;
    d->heard = n;
    d->to_arm = test_us + 1u + below(4000);
}
void hcd_event_handler(hcd_event_t const *e, bool in_isr) { if (!usbhost_guard_event(e)) __real_hcd_event_handler(e, in_isr); }

/* The controller: one endpoint after another, after each SOF */
static unsigned at, lose;
static struct { bool on; uint32_t control, until; } now;
static void controller(void)
{
    if (test_us % 1000u == 0) { ++*(io_rw_32 *)&usb_hw->sof_rd; at = 0; now.on = false; }
    if (now.on) {
        struct device *const d = &device[at];
        io_rw_32 *const buffer = &usbh_dpram->int_ep_buffer_ctrl[at].ctrl;
        if (*buffer != now.control) fail("changed while the controller works on it", at + 1u);
        if (test_us < now.until) return;
        now.on = false;
        if (d->made != d->sent && d->toggle == !!(now.control & USB_BUF_CTRL_DATA1_PID)) {
            uint8_t data[64] = { 0 };
            const uint32_t n = d->sent + 1u;
            memcpy(data, &n, d->bytes < 4 ? 1 : 4);
            memcpy((void *)&usbh_dpram->epx_data[64 * (at + 2)], data, 64);
            *buffer = (now.control & ~(USB_BUF_CTRL_AVAIL | USB_BUF_CTRL_LEN_MASK)) | USB_BUF_CTRL_FULL | d->bytes;
            usb_hw->buf_status |= 1u << 2u * (at + 1u);
            if (lose && !below(lose)) ++d->losses;
            else {
                if (test_us - d->since > d->worst) d->worst = test_us - d->since;
                d->toggle ^= 1u; ++d->sent;
            }
        }
        ++at;
    }
    for (; at < DEVICES; ++at) {
        const uint32_t control = usbh_dpram->int_ep_ctrl[at].ctrl, armed = usbh_dpram->int_ep_buffer_ctrl[at].ctrl;
        const uint32_t interval = 1u + (control >> EP_CTRL_HOST_INTERRUPT_INTERVAL_LSB & 0x3FFu);
        if (!(usb_hw->int_ep_ctrl & 2u << at) || usb_hw->sof_rd % interval) continue;
        if (!(armed & USB_BUF_CTRL_AVAIL) || (armed & USB_BUF_CTRL_FULL)) continue;
        now.on = true; now.control = armed; now.until = test_us + 50u + 50u * below(3);
        return;
    }
}

static void open(unsigned n)
{
    struct device *const d = &device[n];
    const tusb_desc_endpoint_t e = { .bLength = 7, .bDescriptorType = TUSB_DESC_ENDPOINT, .bEndpointAddress = (uint8_t)(0x81u + n % 2u),
        .bmAttributes = { .xfer = TUSB_XFER_INTERRUPT }, .wMaxPacketSize = d->bytes, .bInterval = d->interval };
    d->toggle = !below(8);          /* some begin with the wrong one */
    d->open = true; d->gone = true; d->to_arm = test_us + below(20000);
    if (!hcd_edpt_open(0, (uint8_t)(n + 1u), &e)) fail("cannot be opened", n + 1u);
    settle();
}

int main(int argc, char **argv)
{
    const uint32_t seconds = argc > 1 ? (uint32_t)atoi(argv[1]) : 600u;
    rng = argc > 2 ? (uint32_t)atoi(argv[2]) * 2654435761u + 1u : 1u;
    if (mmap((void *)USBCTRL_DPRAM_BASE, 0x20000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) fail("mmap", 0);
    usb_hw->sie_status = 2u << USB_SIE_STATUS_SPEED_LSB;
    test_us = 1000;
    usbhost_guard_init(0);
    settle();
    usb_hw->sie_status = 2u << USB_SIE_STATUS_SPEED_LSB;
    lose = 20;
    for (unsigned n = 0; n < DEVICES; ++n) open(n);
    uint32_t task = 0, isr = 0, plug = 3000000;
    for (; test_us < seconds * 1000000u; test_us += 50u) {
        for (unsigned n = 0; n < DEVICES; ++n) {
            struct device *const d = &device[n];
            if (d->open && d->made == d->sent && test_us >= d->next) {
                ++d->made; d->since = test_us;
                d->next = test_us + (below(3) ? below(30000) : below(3000000));
            }
        }
        controller();
        if (usb_hw->buf_status && !isr) isr = test_us + below(40);
        if (isr && test_us >= isr) {
            const uint32_t all = usb_hw->buf_status;
            *(io_rw_32 *)&usb_hw->ints = USB_INTS_BUFF_STATUS_BITS;
            for (uint32_t bit = 1; bit; bit <<= 1)      /* one by one, because of settle() */
                if (all & bit) {
                    usb_hw->buf_status = bit;
                    hcd_int_handler(0, true);
                    settle();
                    if (usb_hw->buf_status) fail("an interrupt without an answer", 0);
                }
            *(io_rw_32 *)&usb_hw->ints = 0;
            isr = 0;
        }
        if (test_us < task) continue;
        /* the program: now and then it does not come for a while */
        task = test_us + (below(200) ? 50u + below(4000) : below(150000));
        usbhost_guard_task();
        settle();
        for (unsigned n = 0; n < DEVICES; ++n)
            if (device[n].open && device[n].to_arm && test_us >= device[n].to_arm) {
                device[n].to_arm = 0;
                hcd_edpt_xfer(0, (uint8_t)(n + 1u), (uint8_t)(0x81u + n % 2u), device[n].buffer, device[n].bytes);
                settle();
            }
        if (test_us >= plug && !now.on && !usb_hw->buf_status) {      /* one goes and comes back */
            const unsigned n = below(DEVICES);
            plug = test_us + below(20000000);
            hcd_device_close(0, (uint8_t)(n + 1u));
            settle();
            device[n].open = false;
            open(n);
        }
    }
    unsigned bad = 0;
    for (unsigned n = 0; n < DEVICES; ++n) {
        const struct device *const d = &device[n];
        const uint32_t waits = d->made == d->sent ? 0 : test_us - d->since, limit = 2500000u + 8000u * d->interval;
        printf("every %3u ms: %6u packets, %5u ACKs lost, %5u heard twice, the longest wait %4u ms%s\n", d->interval, d->heard, d->losses, d->twice,
               (d->worst > waits ? d->worst : waits) / 1000u, waits > limit || d->worst > limit ? ": SILENT" : "");
        bad += waits > limit || d->worst > limit;
    }
    return !!bad;
}
