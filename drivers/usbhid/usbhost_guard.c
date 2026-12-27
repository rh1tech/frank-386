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
 */
#include "usbhost_guard.h"

#include "hardware/structs/usb.h"
#include "hardware/structs/usb_dpram.h"
#include "hardware/sync.h"
#include "pico/stdlib.h"

#if CFG_TUH_ENABLED

void __real_hcd_event_handler(hcd_event_t const *event, bool in_isr);

static volatile bool connect_given, connect_waits, gone;
static hcd_event_t waiting;
#if FAST16_STATS
uint32_t usbhost_guard_seen[3];
#endif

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
}

#endif
