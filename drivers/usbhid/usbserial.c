#include "usbserial.h"

#include "config_save.h"
#include "pico/stdlib.h"
#include "tusb.h"
#include "host/hcd.h"
#include "usbhost_guard.h"

#if CFG_TUH_ENABLED && CFG_TUH_CDC

/*
 * TinyUSB finds and configures the USB-UART bridge; the data path is here.
 *
 * TinyUSB starts the next IN transfer from tuh_task() only. Core0 gets there
 * every few milliseconds, and not at all while native DOS or BIOS code works
 * on the SD card. The bridge has no flow control toward the modem (its RTS is
 * the ESP32 reset), so every byte that its own small buffer cannot hold until
 * then is lost. Therefore both bulk endpoints are driven by the USB interrupt
 * from the moment the bridge is mounted: a finished IN transfer goes to rx_ring
 * and the next one starts at once, a finished OUT transfer takes what follows
 * in tx_ring. The linker's --wrap (CMakeLists.txt) gives access to the three
 * TinyUSB functions this needs.
 *
 * An IN transfer is one packet long. TinyUSB asks for 64 bytes, and a CH340
 * sends packets of 32: a transfer that began with a full packet did not end
 * before the modem sent something more, so the end of a reply whose length was
 * a multiple of 32 did not arrive.
 */

static int cdc_idx = -1;
static uint32_t requested_baud = 1200;
static uint32_t applied_baud = 1200;
static bool baud_pending;
static uint8_t baud_retries;
static uint32_t com1_baud = 1200;

/* Whose the bridge is */
enum { OWNER_COM1 = 0, OWNER_NET, OWNER_FLASHER };
static uint8_t owner = OWNER_COM1;

/* One-shot physical reset for the CH340C-connected ZiModem.  This is kept
 * completely separate from the guest 8250 MCR. */
enum {
    MODEM_RESET_IDLE = 0,
    MODEM_RESET_ASSERT,
    MODEM_RESET_HOLD,
    MODEM_RESET_RELEASE
};
static uint8_t modem_reset_state = MODEM_RESET_IDLE;
static uint32_t modem_reset_deadline;
static uint32_t modem_start_ms;

/* ---- Data path -------------------------------------------------------- */

/* Free-running indices: the interrupt owns rx_head and tx_tail, the main
 * program rx_tail and tx_head. Sizes are powers of two. */
#if defined(NO_PAGING)
/* These builds have PSRAM, and COM1 gets its ring there: see
 * usbserial_set_rx_buffer(). This one is for the flasher without COM1. */
static uint8_t rx_sram[256];
#else
static uint8_t rx_sram[2048];
#endif
static uint8_t *rx_ring = rx_sram;
static uint32_t rx_size = sizeof(rx_sram);
static volatile uint32_t rx_head, rx_tail;

static uint8_t tx_ring[512];
static volatile uint32_t tx_head, tx_tail;

static struct {
    volatile uint8_t daddr;   /* 0: no bridge */
    uint8_t rhport;
    uint8_t ep_in, ep_out;
    uint8_t mps;              /* size of an IN packet */
    uint8_t skip;             /* FTDI: each IN packet starts with two status bytes */
    volatile bool rx_idle;    /* no IN transfer runs: rx_ring had no room */
    volatile uint8_t tx_len;  /* length of the OUT transfer that runs, or 0 */
    uint8_t *rx_buf;
    uint32_t tx_done_us;      /* when the bridge has sent all it was given */
} bridge;
static uint8_t bridge_wait;     /* address of a bridge whose endpoints are not known yet */

/* Bulk endpoint pairs in the order of opening */
static struct bulk_pair {
    uint8_t daddr, in, out, in_mps;
} bulk_pairs[4];
static uint8_t bulk_last;

bool __real_hcd_edpt_open(uint8_t rhport, uint8_t daddr, tusb_desc_endpoint_t const *desc);
bool __wrap_hcd_edpt_open(uint8_t rhport, uint8_t daddr, tusb_desc_endpoint_t const *desc);
bool __real_hcd_edpt_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep, uint8_t *buffer, uint16_t len);
bool __wrap_hcd_edpt_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep, uint8_t *buffer, uint16_t len);
void __real_hcd_event_handler(hcd_event_t const *event, bool in_isr);
void __wrap_hcd_event_handler(hcd_event_t const *event, bool in_isr);

/* Called while no IN transfer runs: from its interrupt, or with rx_idle set */
static void __not_in_flash_func(rx_start)(void)
{
    const bool room = rx_size - (rx_head - rx_tail) >= bridge.mps;
    bridge.rx_idle = !room;
    if (room && !__real_hcd_edpt_xfer(bridge.rhport, bridge.daddr, bridge.ep_in,
                                      bridge.rx_buf, bridge.mps))
        bridge.rx_idle = true;
}

static void __not_in_flash_func(rx_done)(uint32_t len)
{
    const uint32_t mask = rx_size - 1u;
    uint32_t head = rx_head;
    for (uint32_t i = bridge.skip; i < len; ++i)
        rx_ring[head++ & mask] = bridge.rx_buf[i];
    __compiler_memory_barrier();
    rx_head = head;
    rx_start();
}

/* Called while no OUT transfer runs. 63 bytes: the last packet is a short one. */
static void __not_in_flash_func(tx_start)(void)
{
    const uint32_t offset = tx_tail & (sizeof(tx_ring) - 1u);
    uint32_t len = tx_head - tx_tail;
    if (len > sizeof(tx_ring) - offset)
        len = sizeof(tx_ring) - offset;
    if (len > 63u)
        len = 63u;
    bridge.tx_len = (uint8_t)len;
    if (len && !__real_hcd_edpt_xfer(bridge.rhport, bridge.daddr, bridge.ep_out,
                                     tx_ring + offset, (uint16_t)len))
        bridge.tx_len = 0;
}

static void __not_in_flash_func(tx_done)(void)
{
    const uint32_t now = time_us_32();
    if ((int32_t)(bridge.tx_done_us - now) < 0)
        bridge.tx_done_us = now;
    bridge.tx_done_us += bridge.tx_len * 10000000u / applied_baud;
    tx_tail += bridge.tx_len;
    tx_start();
}

void __not_in_flash_func(__wrap_hcd_event_handler)(hcd_event_t const *event, bool in_isr)
{
    if (event->event_id == HCD_EVENT_XFER_COMPLETE && bridge.daddr &&
        event->dev_addr == bridge.daddr) {
        if (event->xfer_complete.ep_addr == bridge.ep_in) {
            rx_done(event->xfer_complete.len);
            return;
        }
        if (event->xfer_complete.ep_addr == bridge.ep_out) {
            tx_done();
            return;
        }
    }
    if (!usbhost_guard_event(event))
        __real_hcd_event_handler(event, in_isr);
}

bool __wrap_hcd_edpt_open(uint8_t rhport, uint8_t daddr, tusb_desc_endpoint_t const *desc)
{
    if (desc->bmAttributes.xfer == TUSB_XFER_BULK) {
        const uint8_t ep = desc->bEndpointAddress;
        const bool in = tu_edpt_dir(ep) == TUSB_DIR_IN;
        struct bulk_pair *p = &bulk_pairs[bulk_last];
        if (p->daddr != daddr || (in ? p->in : p->out)) {
            bulk_last = (bulk_last + 1u) % TU_ARRAY_SIZE(bulk_pairs);
            p = &bulk_pairs[bulk_last];
            *p = (struct bulk_pair){ .daddr = daddr };
        }
        if (in) {
            p->in = ep;
            p->in_mps = (uint8_t)tu_edpt_packet_size(desc);
        } else {
            p->out = ep;
        }
    }
    return __real_hcd_edpt_open(rhport, daddr, desc);
}

/* TinyUSB's CDC driver starts its first IN transfer right after
 * tuh_cdc_mount_cb(). That call tells which endpoints are the bridge's, and
 * from here on they belong to this file: TinyUSB never sees the transfer end. */
bool __wrap_hcd_edpt_xfer(uint8_t rhport, uint8_t daddr, uint8_t ep, uint8_t *buffer, uint16_t len)
{
    if (bridge_wait && daddr == bridge_wait) {
        for (unsigned i = 0; i < TU_ARRAY_SIZE(bulk_pairs); ++i) {
            const struct bulk_pair *p = &bulk_pairs[(bulk_last + TU_ARRAY_SIZE(bulk_pairs) - i) %
                                                    TU_ARRAY_SIZE(bulk_pairs)];
            if (p->daddr != daddr || p->in != ep || !p->out)
                continue;
            uint16_t vid = 0, pid = 0;
            tuh_vid_pid_get(daddr, &vid, &pid);
            bridge_wait = 0;
            bridge.rhport = rhport;
            bridge.ep_in = p->in;
            bridge.ep_out = p->out;
            bridge.mps = p->in_mps;
            bridge.skip = vid == 0x0403 ? 2u : 0u;
            bridge.rx_buf = buffer;
            bridge.tx_len = 0;
            bridge.tx_done_us = time_us_32();
            tx_tail = tx_head;
            bridge.daddr = daddr;
            rx_start();
            return true;
        }
    }
    return __real_hcd_edpt_xfer(rhport, daddr, ep, buffer, len);
}

static void rx_resume(void)
{
    if (bridge.rx_idle && bridge.daddr)
        rx_start();
}

static void ring_discard(void)
{
    rx_tail = rx_head;
    rx_resume();
}

static bool ring_read(uint8_t *value)
{
    const uint32_t tail = rx_tail;
    const bool any = tail != rx_head;
    if (any) {
        *value = rx_ring[tail & (rx_size - 1u)];
        rx_tail = tail + 1u;
    }
    rx_resume();
    return any;
}

static uint32_t ring_write(const uint8_t *data, uint32_t len)
{
    const uint32_t room = sizeof(tx_ring) - (tx_head - tx_tail);
    uint32_t head = tx_head;
    if (len > room)
        len = room;
    for (uint32_t i = 0; i < len; ++i)
        tx_ring[head++ & (sizeof(tx_ring) - 1u)] = data[i];
    __compiler_memory_barrier();
    tx_head = head;
    /* The interrupt clears tx_len only when it finds the ring empty, and it
     * cannot miss the bytes above: they are there before this check. */
    if (!bridge.tx_len)
        tx_start();
    return len;
}

void usbserial_set_rx_buffer(void *buffer, uint32_t size)
{
    const uint32_t irq = save_and_disable_interrupts();
    rx_ring = buffer;
    rx_size = size;
    rx_tail = rx_head;
    restore_interrupts(irq);
}

/* ---- Interface to the emulated UART ----------------------------------- */

static bool usbserial_host_active(void)
{
    return config_get_usb_mode() == USB_MODE_HOST;
}

static bool usbserial_iface_ready(void)
{
    return bridge.daddr != 0 && usbserial_host_active();
}

bool usbserial_connected(void)
{
    return owner == OWNER_COM1 && usbserial_iface_ready();
}

bool __not_in_flash_func(usbserial_rx_waiting)(void)
{
    return rx_head != rx_tail;
}

bool usbserial_read_byte(uint8_t *value)
{
    /* What is here before a new speed is set was sent at the old one */
    if (!value || !usbserial_connected() || baud_pending)
        return false;

    return ring_read(value);
}

void usbserial_discard_input(void)
{
    if (usbserial_connected())
        ring_discard();
}

/* The ring bridges the pauses between the guest's interrupts and no more:
 * about 20 ms of line time. A full ring would be seconds at low speeds. */
bool usbserial_tx_ready(void)
{
    if (!usbserial_connected())
        return true;
    if (baud_pending)
        return false;

    uint32_t limit = applied_baud / 500u;
    if (limit < 8u)
        limit = 8u;
    if (limit > sizeof(tx_ring) - 32u)
        limit = sizeof(tx_ring) - 32u;
    return tx_head - tx_tail < limit;
}

bool usbserial_write_byte(uint8_t value)
{
    return usbserial_connected() && ring_write(&value, 1) == 1;
}

static void request_baud(uint32_t baudrate)
{
    requested_baud = baudrate;
    baud_pending = (requested_baud != applied_baud);
    baud_retries = 0;
}

void usbserial_set_baudrate(uint32_t baudrate)
{
    if (baudrate == 0)
        return;

    com1_baud = baudrate;
    if (owner != OWNER_NET)
        request_baud(baudrate);
}

void tuh_cdc_mount_cb(uint8_t idx)
{
    if (!usbserial_host_active())
        return;

    /* COM1 owns the first USB serial interface. */
    if (cdc_idx < 0)
        cdc_idx = idx;

    if (cdc_idx == idx) {
        tuh_itf_info_t info;
        if (tuh_cdc_itf_get_info(idx, &info))
            bridge_wait = info.daddr;
        applied_baud = 1200; /* CFG_TUH_CDC_LINE_CODING_ON_ENUM */
        request_baud(requested_baud);
        modem_reset_state = MODEM_RESET_ASSERT;
    }
}

void tuh_cdc_umount_cb(uint8_t idx)
{
    if (cdc_idx == idx) {
        cdc_idx = -1;
        bridge_wait = 0;
        bridge.daddr = 0;
        bridge.tx_len = 0;
        tx_head = tx_tail;
        modem_reset_state = MODEM_RESET_IDLE;
        if (owner == OWNER_NET) {
            owner = OWNER_COM1;
            requested_baud = com1_baud;
        }
    }
}

/* All that was written has left the bridge's UART */
static bool tx_drained(void)
{
    const uint32_t now = time_us_32();
    if (tx_head != tx_tail || bridge.tx_len || (int32_t)(now - bridge.tx_done_us) < 0)
        return false;
    bridge.tx_done_us = now; /* never older than half the timer's range */
    return true;
}

void usbserial_task(void)
{
    if (!usbserial_iface_ready() || owner == OWNER_FLASHER)
        return;

    /*
     * Reset ZiModem once when COM1's USB serial interface is mounted.
     * TinyUSB line-state bit 1 is RTS.  On the CH340C/ESP32 auto-reset
     * circuit, asserted RTS holds ESP32 EN low; DTR stays inactive so GPIO0
     * remains in normal-boot state.  Keep the USB pump non-blocking.
     */
    if (modem_reset_state == MODEM_RESET_ASSERT) {
        if (tuh_cdc_set_control_line_state((uint8_t)cdc_idx, 0x02, NULL, 0)) {
            modem_reset_deadline = time_us_32() + 100000u;
            modem_reset_state = MODEM_RESET_HOLD;
        }
        return;
    }

    if (modem_reset_state == MODEM_RESET_HOLD) {
        if ((int32_t)(time_us_32() - modem_reset_deadline) >= 0)
            modem_reset_state = MODEM_RESET_RELEASE;
        else
            return;
    }

    if (modem_reset_state == MODEM_RESET_RELEASE) {
        if (tuh_cdc_set_control_line_state((uint8_t)cdc_idx, 0x00, NULL, 0)) {
            modem_reset_state = MODEM_RESET_IDLE;
            modem_start_ms = to_ms_since_boot(get_absolute_time());
        }
        return;
    }

    /* Baud changes are deferred for the same reason: never initiate a USB
     * control transfer from guest OUT handling or a CDC callback.  What the
     * guest wrote before the change still goes out at the old speed, and what
     * came in before it is not for the program that sets the new one.  A speed
     * that the bridge refuses is given up: the guest's transmitter waits.
     */
    if (tx_drained() && baud_pending) {
        if (tuh_cdc_set_baudrate((uint8_t)cdc_idx, requested_baud, NULL, 0) ||
            ++baud_retries >= 25u) {
            applied_baud = requested_baud;
            baud_pending = false;
            ring_discard();
        }
    }
}

/* ---- Interface to the network driver ----------------------------------- */

bool usbserial_net_begin(void)
{
    if (!usbserial_connected())
        return false;
    owner = OWNER_NET;
    ring_discard();
    return true;
}

void usbserial_net_end(void)
{
    if (owner != OWNER_NET)
        return;
    owner = OWNER_COM1;
    request_baud(com1_baud);
    usbserial_modem_reset();
}

bool usbserial_net_link(void)
{
    return owner == OWNER_NET && usbserial_iface_ready();
}

bool usbserial_net_ready(void)
{
    return !baud_pending && modem_reset_state == MODEM_RESET_IDLE;
}

void usbserial_net_set_baudrate(uint32_t baudrate)
{
    if (owner == OWNER_NET)
        request_baud(baudrate);
}

uint32_t usbserial_net_rx(const uint8_t **data)
{
    const uint32_t offset = rx_tail & (rx_size - 1u);
    uint32_t len = rx_head - rx_tail;
    if (!usbserial_net_link() || baud_pending)
        return 0;
    if (len > rx_size - offset)
        len = rx_size - offset;
    *data = rx_ring + offset;
    return len;
}

void usbserial_net_rx_done(uint32_t count)
{
    rx_tail += count;
    rx_resume();
}

uint32_t usbserial_net_write(const uint8_t *data, uint32_t len)
{
    return usbserial_net_link() && !baud_pending ? ring_write(data, len) : 0;
}

void usbserial_modem_reset(void)
{
    if (bridge.daddr)
        modem_reset_state = MODEM_RESET_ASSERT;
}

uint32_t usbserial_modem_uptime(void)
{
    return modem_reset_state == MODEM_RESET_IDLE
        ? to_ms_since_boot(get_absolute_time()) - modem_start_ms : 0;
}

static void usbserial_program_pump_once(void)
{
    tuh_task();
}

void usbserial_program_delay_ms(uint32_t delay_ms)
{
    absolute_time_t deadline = make_timeout_time_ms(delay_ms);
    while (!time_reached(deadline)) {
        usbserial_program_pump_once();
        sleep_us(100);
    }
}

bool usbserial_program_begin(uint32_t wait_ms)
{
    absolute_time_t deadline = make_timeout_time_ms(wait_ms);
    while (!usbserial_iface_ready()) {
        if (time_reached(deadline))
            return false;
        usbserial_program_pump_once();
        sleep_ms(1);
    }

    owner = OWNER_FLASHER;
    modem_reset_state = MODEM_RESET_IDLE;
    return true;
}

void usbserial_program_end(void)
{
    owner = OWNER_COM1;
    request_baud(com1_baud);
    ring_discard();
}

bool usbserial_program_set_baudrate(uint32_t baudrate)
{
    if (owner != OWNER_FLASHER || !usbserial_iface_ready() || baudrate == 0)
        return false;

    if (!tuh_cdc_set_baudrate((uint8_t)cdc_idx, baudrate, NULL, 0))
        return false;
    usbserial_program_delay_ms(20);
    applied_baud = baudrate;
    return true;
}

bool usbserial_program_set_control_lines(uint8_t line_state)
{
    if (owner != OWNER_FLASHER || !usbserial_iface_ready())
        return false;

    if (!tuh_cdc_set_control_line_state((uint8_t)cdc_idx, line_state & 0x03, NULL, 0))
        return false;
    usbserial_program_delay_ms(20);
    return true;
}

void usbserial_program_flush_input(void)
{
    if (owner != OWNER_FLASHER || !usbserial_iface_ready())
        return;

    uint8_t scratch;
    absolute_time_t quiet = make_timeout_time_ms(20);
    absolute_time_t hard_deadline = make_timeout_time_ms(100);
    while (!time_reached(quiet) && !time_reached(hard_deadline)) {
        usbserial_program_pump_once();
        if (ring_read(&scratch))
            quiet = make_timeout_time_ms(20);
        else
            sleep_us(100);
    }
}

bool usbserial_program_write(const uint8_t *data, size_t len, uint32_t timeout_ms)
{
    if (owner != OWNER_FLASHER || !usbserial_iface_ready() || (!data && len))
        return false;

    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    size_t done = 0;
    while (done < len) {
        usbserial_program_pump_once();
        if (!usbserial_iface_ready())
            return false;
        uint32_t wrote = ring_write(data + done, (uint32_t)(len - done));
        if (wrote) {
            done += wrote;
            continue;
        }
        if (time_reached(deadline))
            return false;
        sleep_us(100);
    }

    usbserial_program_pump_once();
    return true;
}

bool usbserial_program_read_byte(uint8_t *value, uint32_t timeout_ms)
{
    if (owner != OWNER_FLASHER || !usbserial_iface_ready() || !value)
        return false;

    absolute_time_t deadline = make_timeout_time_ms(timeout_ms);
    do {
        usbserial_program_pump_once();
        if (ring_read(value))
            return true;
        sleep_us(100);
    } while (!time_reached(deadline));
    return false;
}


#else

void usbserial_set_rx_buffer(void *buffer, uint32_t size) { (void)buffer; (void)size; }
bool usbserial_connected(void) { return false; }
bool usbserial_read_byte(uint8_t *value) { (void)value; return false; }
bool usbserial_rx_waiting(void) { return false; }
void usbserial_discard_input(void) {}
bool usbserial_tx_ready(void) { return true; }
bool usbserial_write_byte(uint8_t value) { (void)value; return false; }
void usbserial_set_baudrate(uint32_t baudrate) { (void)baudrate; }
void usbserial_task(void) {}
bool usbserial_net_begin(void) { return false; }
void usbserial_net_end(void) {}
bool usbserial_net_link(void) { return false; }
bool usbserial_net_ready(void) { return false; }
void usbserial_net_set_baudrate(uint32_t baudrate) { (void)baudrate; }
uint32_t usbserial_net_rx(const uint8_t **data) { (void)data; return 0; }
void usbserial_net_rx_done(uint32_t count) { (void)count; }
uint32_t usbserial_net_write(const uint8_t *data, uint32_t len) { (void)data; (void)len; return 0; }
void usbserial_modem_reset(void) {}
uint32_t usbserial_modem_uptime(void) { return 0; }
bool usbserial_program_begin(uint32_t wait_ms) { (void)wait_ms; return false; }
void usbserial_program_end(void) {}
bool usbserial_program_set_baudrate(uint32_t baudrate) { (void)baudrate; return false; }
bool usbserial_program_set_control_lines(uint8_t line_state) { (void)line_state; return false; }
void usbserial_program_flush_input(void) {}
bool usbserial_program_write(const uint8_t *data, size_t len, uint32_t timeout_ms)
{ (void)data; (void)len; (void)timeout_ms; return false; }
bool usbserial_program_read_byte(uint8_t *value, uint32_t timeout_ms)
{ (void)value; (void)timeout_ms; return false; }
void usbserial_program_delay_ms(uint32_t delay_ms) { (void)delay_ms; }

#endif
