/*
 * What stops the board for good, without a word, in TinyUSB's host driver for
 * the RP2350:
 *
 * - it enables the interrupt "a device wakes the host" and answers it, as any
 *   it does not know, with panic(); it does the same after a data packet with
 *   the wrong toggle. Both are up to the other end of the cable: a PC (a second
 *   host on the line), a device that kept its state over our reset, noise.
 *   So these two interrupts stay off: a transfer that suffers is lost, no more;
 * - a device that goes and comes back in the middle of a control transfer
 *   leaves the buffer armed, and the next transfer panics about that. If
 *   TinyUSB saw it go, it has no panic but takes that transfer for a running
 *   one ever after, and no device on the port is found any more;
 * - every connect costs tuh_task() half a second, and it does not return as
 *   long as there are events: with a contact that bounces faster it never does.
 *   So it gets one connect a pass, the rest wait for the next usbhid_task().
 *
 * And what makes a keyboard, a mouse, a pad or a hub silent for good: the
 * controller drops a packet with the wrong data toggle and does not acknowledge
 * it. A device that missed one ACK sends that packet again and again, with the
 * toggle it had, and is never heard. So an interrupt IN endpoint that is silent
 * for a while listens to the other toggle for two of its polls: listen_task().
 * What a device in step sends just then is dropped, too, but it is not lost: the
 * device sends it again when we are back.
 */
#include "usbhost_guard.h"

#include "hardware/structs/usb.h"
#include "hardware/structs/usb_dpram.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"
#include "portable/raspberrypi/rp2040/rp2040_usb.h"

#if CFG_TUH_ENABLED

void __real_hcd_event_handler(hcd_event_t const *event, bool in_isr);

static volatile bool connect_given, connect_waits, gone;
static hcd_event_t waiting;
#if FAST16_STATS
uint32_t usbhost_guard_seen[4];
#endif

/* The toggle of an armed endpoint is changed only while the controller does not
 * poll it: its bit in INT_EP_CTRL is off, and has been for a frame. */
enum { HOME, LEAVING, AWAY, RETURNING };
static struct {
    struct hw_endpoint *ep;     /* 0: this one is not listened to */
    uint32_t since;             /* ms: when it was armed, or came to this state */
    uint8_t state;
    bool again;                 /* the other toggle was silent, too */
} listen[USB_HOST_INTERRUPT_ENDPOINTS];

static uint32_t now_ms(void) { return to_ms_since_boot(get_absolute_time()); }

void __real_hw_endpoint_xfer_start(struct hw_endpoint *ep, uint8_t *buffer, uint16_t length);
void __wrap_hw_endpoint_xfer_start(struct hw_endpoint *ep, uint8_t *buffer, uint16_t length)
{
    const bool ours = ep->rx && ep->transfer_type == TUSB_XFER_INTERRUPT;
    const uint n = ep->interrupt_num;
    if (ours) {
#ifdef USB_LOSE_ACK     /* a test, -DUSB_LOSE_ACK=3000: every 3 s a device gets out of step */
        static uint32_t lost;
        if (now_ms() - lost >= USB_LOSE_ACK) {
            lost = now_ms();
            ep->next_pid ^= 1u;
        }
#endif
#if FAST16_STATS
        usbhost_guard_seen[3] += listen[n].ep && (listen[n].state == AWAY || listen[n].state == RETURNING);
#endif
        listen[n].ep = ep;
        listen[n].since = now_ms();
        listen[n].state = HOME;
        listen[n].again = false;
    }
    __real_hw_endpoint_xfer_start(ep, buffer, length);
    if (ours)
        hw_set_bits(&usb_hw->int_ep_ctrl, 2u << n);
}

static void listen_task(void)
{
    const uint32_t now = now_ms();
    for (uint n = 0; n < count_of(listen); ++n) {
        struct hw_endpoint *const ep = listen[n].ep;
        if (!ep)
            continue;
        if (!ep->configured) {          /* the device is gone */
            listen[n].ep = NULL;
            continue;
        }
        if (!ep->active)                /* heard: TinyUSB arms it again */
            continue;
        const uint32_t poll = 1u + ((*ep->endpoint_control >> EP_CTRL_HOST_INTERRUPT_INTERVAL_LSB) & 0x3FFu);
        const uint32_t passed = now - listen[n].since;
        if (listen[n].state == HOME || listen[n].state == AWAY) {
            const uint32_t stay = listen[n].state == AWAY ? 2u + 2u * poll :
                                  listen[n].again ? 1000u + 4u * poll : 200u + 2u * poll;
            if (passed < stay)
                continue;
            hw_clear_bits(&usb_hw->int_ep_ctrl, 2u << n);
        } else {
            if (passed < 2u)
                continue;
            const uint32_t irq = save_and_disable_interrupts();
            const bool armed = ep->active && (*ep->buffer_control & USB_BUF_CTRL_AVAIL);
            if (armed) {
                *ep->buffer_control ^= USB_BUF_CTRL_DATA1_PID;
                ep->next_pid ^= 1u;
            }
            restore_interrupts(irq);
            if (!armed)
                continue;
            listen[n].again = listen[n].state == RETURNING;
            hw_set_bits(&usb_hw->int_ep_ctrl, 2u << n);
        }
        listen[n].state = (listen[n].state + 1u) & 3u;
        listen[n].since = now;
    }
}

void usbhost_guard_init(uint8_t rhport)
{
    const uint32_t irq = save_and_disable_interrupts();
    tuh_init(rhport);
    hw_clear_bits(&usb_hw->inte, USB_INTE_HOST_RESUME_BITS | USB_INTE_ERROR_DATA_SEQ_BITS);
    restore_interrupts(irq);
}

bool __not_in_flash_func(usbhost_guard_event)(hcd_event_t const *event)
{
    const bool connect = event->event_id == HCD_EVENT_DEVICE_ATTACH;
    if ((!connect && event->event_id != HCD_EVENT_DEVICE_REMOVE) || event->connection.hub_addr)
        return false;
    usbh_dpram->epx_buf_ctrl = 0;
    connect_waits = connect && (connect_given || gone);
    gone |= !connect;
    if (connect_waits)
        waiting = *event;
    else
        connect_given |= connect;
    return connect_waits;
}

void usbhost_guard_task(void)
{
    if (!tuh_inited())
        return;
#if FAST16_STATS
    const uint32_t seen = usb_hw->sie_status & (USB_SIE_STATUS_RESUME_BITS | USB_SIE_STATUS_DATA_SEQ_ERROR_BITS);
    if (seen) {
        hw_clear_bits(&usb_hw->sie_status, seen);
        usbhost_guard_seen[0] += !!(seen & USB_SIE_STATUS_RESUME_BITS);
        usbhost_guard_seen[1] += !!(seen & USB_SIE_STATUS_DATA_SEQ_ERROR_BITS);
    }
    usbhost_guard_seen[2] += connect_waits;
#endif
    const uint32_t irq = save_and_disable_interrupts();
    if (gone) {
        gone = false;
        for (unsigned device = 0; device <= CFG_TUH_DEVICE_MAX + CFG_TUH_HUB; ++device)
            tuh_edpt_abort_xfer((uint8_t)device, 0);    /* of the one whose transfer it is */
    }
    connect_given = connect_waits;
    if (connect_waits) {
        connect_waits = false;
        __real_hcd_event_handler(&waiting, true);
    }
    restore_interrupts(irq);
    listen_task();
}

#endif
