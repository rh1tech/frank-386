/*
 * HSTX DVI scanout for the VGA/TV hybrid driver.
 *
 * Derived from DnCraptor/frank-quake2, drivers/hdmi/psx_video.c,
 * commit 5d865a098f7e927e826c2ae9879e422854495669, itself derived from
 * pico_hdmi by fliperama86 (public domain / Unlicense).
 * See LICENSE.pico_hdmi. This version keeps the BGR555 TMDS serializer and
 * line pipeline, replaces resource/lifecycle handling, and supports HDMI
 * audio data islands when HDMI_SOUND is enabled.
 * VGA serializer, probe and RAW packets from xrip/pico-286 (572890a, MIT).
 */
#include "hstx_video.h"
#include "../video_timing.h"
#if defined(HDMI_SOUND)
#include "hstx_audio.h"
#endif

#include <assert.h>
#include <stddef.h>

#include <pico.h>
#include <pico/platform.h>
#include <pico/time.h>
#include <hardware/clocks.h>
#include <hardware/dma.h>
#include <hardware/gpio.h>
#include <hardware/irq.h>
#include <hardware/resets.h>
#include <hardware/sync.h>
#include <hardware/structs/hstx_ctrl.h>
#include <hardware/structs/hstx_fifo.h>
#include <hardware/structs/pads_bank0.h>
#include <hardware/structs/dma_debug.h>
#if defined(BOARD_PC)
#include "board_config.h"
#endif

#if !PICO_RP2350
#error "The HSTX backend requires RP2350"
#endif
#if defined(GRAPHICS_PC_EMULATOR)
extern volatile uint8_t port3DA;
#endif

extern volatile uint8_t video_phys_target, video_phys_cur;

// The clock slice has only an integer divider. Both VBE 102h timings
// use 50.4 MHz; the 60 Hz variant extends blanking to get 60 Hz at that
// clock (1344 x 625), while 72 uses the same geometry as PIO HDMI.
#define HSTX_ROW(p, w, h, fp, hs, bp, vf, vs, vb, pos, div) \
    { w, h, fp, hs, bp, vf, vs, vb, pos, div }
static const hstx_timing_t timings[] __not_in_flash("hstx_timings") = {
    MURM_TIMING_640_HSTX(HSTX_ROW),
    MURM_TIMING_800_72(HSTX_ROW),
    MURM_TIMING_800_60_HSTX(HSTX_ROW),
#if defined(M2P2_HSTX_AUDIO) && !defined(MURM_EXT_SLAVE)
    MURM_TIMING_720_HDMI(HSTX_ROW),
    MURM_TIMING_800_60_VGA(HSTX_ROW),
    MURM_TIMING_720_VGA(HSTX_ROW),
#endif
};
#undef HSTX_ROW
/* video_phys_target: the rows above. The last two replace 1-2 and 3 for VGA. */
#if defined(M2P2_HSTX_AUDIO) && !defined(MURM_EXT_SLAVE)
enum { HSTX_MODES = 4, HSTX_ROW_800_VGA = 4, HSTX_ROW_720_VGA = 5 };
#else
enum { HSTX_MODES = 3 };
#endif
static const hstx_timing_t *timing = &timings[0];

extern void hdmi_hstx_prepare_lines(const hstx_timing_t *timing);

/* Blank and active packets end with payload words that last to the end of
 * the line. Their DMA completion points therefore agree, including active/blank edges.
 * Nine-word blank lists would reintroduce a sub-line rearm deadline there. */
#if defined(HSTX_COMPACT_SCANOUT) && defined(HDMI_SOUND)
#error "Compact SVGA scanout initially supports DVI/VGA without HDMI audio"
#endif
#if defined(HSTX_COMPACT_SCANOUT)
/* One packet per DMA slot, shared by active, blank and recovery lines.
 * The IRQ disables and checks the completed channel before overwriting it. */
static hstx_video_packet_t compact_packets[2];
#elif defined(HDMI_SOUND)
/* Each line carries its own data island, so blank and black lines cannot
 * share a packet. Two are enough: when the IRQ writes the line after next,
 * the DMA has read all of the line before (it has completed) and is on the
 * next one, which has the other packet. */
static hstx_video_packet_t spare_packets[2];
static uint spare_slot;
static bool hdmi_output; // Boot-only link selection, latched before scanout.

static hstx_video_packet_t *__time_critical_func(spare_packet)(bool active, bool vsync) {
    spare_slot ^= 1u;
    hstx_packet_init(&spare_packets[spare_slot], timing, active, vsync);
    return &spare_packets[spare_slot];
}
#define BLANK_PACKET(vsync) spare_packet(false, vsync)
#define BLACK_PACKET spare_packet(true, false)
#else
static hstx_video_packet_t blank_packets[2];
static hstx_video_packet_t black_packet;
#define BLANK_PACKET(vsync) (&blank_packets[(vsync) ? 1u : 0u])
#define BLACK_PACKET (&black_packet)
#endif

static bool initialized;
static bool vga_output;
static bool vga_wide = true;
#if !defined(HSTX_COMPACT_SCANOUT)
static uint32_t vga_blank[2][HSTX_VGA_BLANK_WORDS];
#endif

void hstx_video_set_vga(bool enabled) {
    assert(!initialized);
    vga_output = enabled;
}

bool __time_critical_func(hstx_video_is_vga)(void) {
    return vga_output;
}

bool __time_critical_func(hstx_video_vga_is_wide)(void) {
    return vga_wide;
}

void __time_critical_func(hstx_video_set_vga_wide)(bool wide) {
    vga_wide = wide;
    hstx_ctrl_hw->expand_shift = (wide ? 1u : 2u) << HSTX_CTRL_EXPAND_SHIFT_RAW_N_SHIFTS_LSB;
}

/* The test of wbcbz7's VGA/DVI/HDMI HSTX driver (MIT). Pins 12 and 13 are the
 * two blue bits of a VGA DAC, or CLK-/CLK+ of HDMI. If the pulls cannot move them,
 * they have a load: a VGA monitor (low) or an HDMI sink (high). Then pin 12 is
 * driven away from that level, and on VGA pin 13 reads low. */
bool hstx_video_probe_vga(void) {
    enum { A = HSTX_VIDEO_PIN_BASE, B = HSTX_VIDEO_PIN_BASE + 1 };
    gpio_init(A);
    gpio_init(B);
    unsigned levels[2]; // [pull up]: the two pins as bits
    for (int up = 0; up < 2; ++up) {
        gpio_set_pulls(A, up, !up);
        gpio_set_pulls(B, up, !up);
        sleep_ms(33);
        levels[up] = gpio_get(A) | gpio_get(B) << 1;
    }
    bool detected = false;
    if (levels[0] == levels[1] && (levels[0] == 0 || levels[0] == 3)) {
        const bool load_high = levels[0] == 3;
        gpio_set_pulls(B, load_high, !load_high);
        gpio_put(A, !load_high);
        gpio_set_dir(A, GPIO_OUT);
        sleep_ms(33);
        detected = !gpio_get(B);
    }
    gpio_deinit(A);
    gpio_deinit(B);
    gpio_disable_pulls(A);
    gpio_disable_pulls(B);
    return detected;
}

static int dma_channels[2] = {-1, -1};
static uint32_t dma_mask;
static uint32_t dma_ctrl32[2];
static uint owner_core;
static volatile bool running;
static bool irq_was_enabled;
static uint8_t previous_irq_priority;
static gpio_function_t previous_pin_functions[8];
static uint32_t previous_pad_config[8];
static bool pins_owned;

static uint next_vline;
static uint expected_completed_slot;
static hstx_video_line_callback_t line_callback;
static hstx_video_vsync_callback_t vsync_callback;

volatile uint32_t hstx_video_frame_count;
volatile uint32_t hstx_video_restart_count;
volatile uint32_t hstx_video_recovery_phase;

/* All functions reached by the IRQ (including its recovery path) are in
 * SRAM. All register access SDK helpers used below are inline. */
static void __time_critical_func(hstx_halt_dma)(void) {
    hstx_video_recovery_phase = 1;
    dma_set_irq1_channel_mask_enabled(dma_mask, false);
    /* Disable both channels before aborting either: an in-flight completion
     * must not restart its partner while teardown is draining transfers. */
    for (uint slot = 0; slot < 2; ++slot) {
        hw_clear_bits(&dma_hw->ch[dma_channels[slot]].al1_ctrl,
                      DMA_CH0_CTRL_TRIG_EN_BITS);
    }
    dma_channel_abort((uint)dma_channels[0]);
    dma_channel_abort((uint)dma_channels[1]);
    hstx_ctrl_hw->csr = 0;
    dma_hw->ints1 = dma_mask;
}

static void __time_critical_func(hstx_configure_serializer)(void) {
    hstx_video_recovery_phase = 2;
    /* EN=0 resets the shifter, not the FIFO. Reset the whole HSTX peripheral
     * so stop/start and underrun recovery cannot replay stale FIFO words.
     * The clk_hstx generator and PLLs are outside this peripheral reset. */
    reset_block(RESETS_RESET_HSTX_BITS);
    unreset_block_wait(RESETS_RESET_HSTX_BITS);

    if (vga_output) {
        hstx_video_set_vga_wide(vga_wide);
        // 126 MHz / 5 = 25.2 MHz; 126 MHz / 3 = 42 MHz; 168 MHz / 6 = 28 MHz.
        // SHIFT=16 rotates the same four PWM phases; 800x600 emits six
        // half-cycle phases instead of ten. No extra channel LUT is needed.
        const unsigned cycles = timing->width == 800u ? 3u : timing->width == 720u ? 6u : 5u;
        hstx_ctrl_hw->csr = HSTX_CTRL_CSR_EXPAND_EN_BITS |
            cycles << HSTX_CTRL_CSR_CLKDIV_LSB |
            cycles << HSTX_CTRL_CSR_N_SHIFTS_LSB |
            16u << HSTX_CTRL_CSR_SHIFT_LSB;
        for (uint bit = 0; bit < 8; ++bit) {
            hstx_ctrl_hw->bit[bit] = bit << HSTX_CTRL_BIT0_SEL_P_LSB |
                (bit + 8u) << HSTX_CTRL_BIT0_SEL_N_LSB |
                (bit >= 6 && !timing->positive_sync ? HSTX_CTRL_BIT0_INV_BITS : 0u);
        }
        return;
    }
    hstx_ctrl_hw->expand_tmds =
        4u << HSTX_CTRL_EXPAND_TMDS_L2_NBITS_LSB |
        29u << HSTX_CTRL_EXPAND_TMDS_L2_ROT_LSB |
        4u << HSTX_CTRL_EXPAND_TMDS_L1_NBITS_LSB |
        2u << HSTX_CTRL_EXPAND_TMDS_L1_ROT_LSB |
        4u << HSTX_CTRL_EXPAND_TMDS_L0_NBITS_LSB |
        7u << HSTX_CTRL_EXPAND_TMDS_L0_ROT_LSB;
    hstx_ctrl_hw->expand_shift =
        2u << HSTX_CTRL_EXPAND_SHIFT_ENC_N_SHIFTS_LSB |
        16u << HSTX_CTRL_EXPAND_SHIFT_ENC_SHIFT_LSB |
#if defined(HDMI_SOUND)
        1u << HSTX_CTRL_EXPAND_SHIFT_RAW_N_SHIFTS_LSB;
#else
        2u << HSTX_CTRL_EXPAND_SHIFT_RAW_N_SHIFTS_LSB;
#endif
    /* RAW_SHIFT=0 repeats each blank payload symbol twice (once with
     * HDMI_SOUND: see hstx_packet.h). RAW_REPEAT porch commands ignore
     * RAW_N_SHIFTS, so their physical pixel counts stay exact. */

    /* Five DDR shifts emit one 10-bit TMDS symbol per lane. */
    hstx_ctrl_hw->csr = HSTX_CTRL_CSR_EXPAND_EN_BITS |
        5u << HSTX_CTRL_CSR_CLKDIV_LSB |
        5u << HSTX_CTRL_CSR_N_SHIFTS_LSB |
        2u << HSTX_CTRL_CSR_SHIFT_LSB;
    /* The pins in pairs: `clock`, and a digit of `lanes` for each lane, count from
     * GPIO12; `minus` is the pin of a pair with the inverted signal. No table:
     * it would be in flash. */
#if defined(BOARD_PC)
    // PICO-PC:  CK- CK+ D0- D0+ D2- D2+ D1- D1+
    // RP2350pc: D0+ D0- CK+ CK- D2+ D2- D1+ D1-
    const bool rp2350pc = board_is_rp2350pc();
    const uint clock = rp2350pc ? 2u : 0u, lanes = rp2350pc ? 0x460u : 0x462u, minus = rp2350pc;
#else
    // CK- CK+ D0- D0+ D1- D1+ D2- D2+
    const uint clock = 0u, lanes = 0x642u, minus = 0u;
#endif
    hstx_ctrl_hw->bit[clock + minus] = HSTX_CTRL_BIT0_CLK_BITS | HSTX_CTRL_BIT0_INV_BITS;
    hstx_ctrl_hw->bit[clock + (minus ^ 1u)] = HSTX_CTRL_BIT0_CLK_BITS;
    for (uint lane = 0; lane < 3; ++lane) {
        const uint pair = lanes >> lane * 4u & 15u;
        const uint32_t select =
            (lane * 10u) << HSTX_CTRL_BIT0_SEL_P_LSB |
            (lane * 10u + 1u) << HSTX_CTRL_BIT0_SEL_N_LSB;
        hstx_ctrl_hw->bit[pair + minus] = select | HSTX_CTRL_BIT0_INV_BITS;
        hstx_ctrl_hw->bit[pair + (minus ^ 1u)] = select;
    }
}

static void __time_critical_func(hstx_arm_transfer)(
        uint slot, const hstx_video_packet_t *packet, bool vsync) {
    dma_channel_hw_t *channel = &dma_hw->ch[dma_channels[slot]];
    /* The channel is disabled while its source and count are published.
     * Enabling through AL1_CTRL does not trigger it; its partner chains to it.
     * In particular, avoid the triggering CTRL_TRIG / READ_ADDR aliases. */
    const void *words = packet;
    uint32_t count = HSTX_PACKET_HEADER_WORDS + timing->width / 2u;
    if (vga_output) {
        if (packet) {
            words = packet->commands + HSTX_PACKET_HEADER_WORDS - HSTX_VGA_HEADER_WORDS;
            count = HSTX_VGA_HEADER_WORDS + (vga_wide ? timing->width : timing->width / 2u);
        } else {
#if defined(HSTX_COMPACT_SCANOUT)
            // Reuse this DMA slot's payload; no other slot refers to it.
            uint32_t *blank = compact_packets[slot].payload.vga;
            hstx_vga_blank_init(blank, timing, vsync);
            words = blank;
#else
            words = vga_blank[vsync];
#endif
            count = hstx_vga_blank_words(timing);
        }
    }
    channel->read_addr = (uintptr_t)words;
    channel->transfer_count = count;
    __dmb();
    channel->al1_ctrl = dma_ctrl32[slot];
}

static bool __time_critical_func(hstx_start_pipeline)(void) {
#if defined(GRAPHICS_PC_EMULATOR)
    port3DA = 9;
#endif
    hstx_configure_serializer();
    next_vline = 2;
    expected_completed_slot = 0;
#if defined(HDMI_SOUND)
    spare_slot = 1;
#endif
    for (uint slot = 0; slot < 2; ++slot) {
        const bool vsync = slot >= timing->v_front && slot < timing->v_front + timing->v_sync;
        hstx_video_packet_t *packet = NULL;
        if (!vga_output) {
#if defined(HSTX_COMPACT_SCANOUT)
            packet = &compact_packets[slot];
            hstx_packet_init(packet, timing, false, vsync);
#elif defined(HDMI_SOUND)
            packet = &spare_packets[slot];
            hstx_packet_init(packet, timing, false, vsync);
            if (hdmi_output)
                hstx_packet_set_island(packet, hstx_audio_island(slot, timing));
            else
                hstx_packet_set_dvi(packet, timing, vsync);
#else
            packet = BLANK_PACKET(vsync);
#endif
        }
        dma_channel_hw_t *channel = &dma_hw->ch[dma_channels[slot]];
        channel->al1_ctrl = dma_ctrl32[slot] & ~DMA_CH0_CTRL_TRIG_EN_BITS;
        channel->write_addr = (uintptr_t)&hstx_fifo_hw->fifo;
        // A peripheral reset also resets its DREQ producer. Discard old DMA
        // credits and request a fresh handshake before restarting its FIFO.
        dma_debug_hw->ch[dma_channels[slot]].dbg_ctdreq = 0;
        hstx_arm_transfer(slot, packet, vsync);
    }
    dma_hw->ints1 = dma_mask;
    dma_set_irq1_channel_mask_enabled(dma_mask, true);
    dma_start_channel_mask(1u << dma_channels[0]);

    hstx_video_recovery_phase = 3;
    /* A packet is larger than the eight-word FIFO: this DMA cannot
     * complete and chain until HSTX is enabled below. Prime at least the first
     * command + operand so the first output symbol starts with valid data.
     * Bound the loop so a bad clock/setup fails instead of hanging boot/IRQ. */
    for (uint attempt = 0; attempt < 1024; ++attempt) {
        if ((hstx_fifo_hw->stat & HSTX_FIFO_STAT_LEVEL_BITS) >= 2u) {
            // The two primed lines bypass hstx_queue_next_transfer(). In
            // 800x600@72 the retrace begins on line 1, so replay their state
            // before starting the serializer (also on recovery/mode switch).
            extern void hdmi_hstx_line_begin(unsigned line, const hstx_timing_t *timing);
            hdmi_hstx_line_begin(0, timing);
            hdmi_hstx_line_begin(1, timing);
            hw_set_bits(&hstx_ctrl_hw->csr, HSTX_CTRL_CSR_EN_BITS);
            hstx_video_recovery_phase = 0;
            return true;
        }
        __asm volatile ("nop");
    }
    hstx_halt_dma();
    hstx_video_recovery_phase = 4;
    return false;
}

static void __time_critical_func(hstx_queue_next_transfer)(uint slot) {
    extern void hdmi_hstx_line_begin(unsigned line, const hstx_timing_t *timing);
    extern void hdmi_hstx_line_end(void);
    const unsigned active_start = hstx_active_start(timing);
    hdmi_hstx_line_begin(next_vline, timing);
    hstx_video_packet_t *packet;
    bool vsync = false;
    if (next_vline >= active_start) {
#if defined(HSTX_COMPACT_SCANOUT)
        packet = &compact_packets[slot];
        if (vga_output) {
            hstx_vga_packet_init(packet, timing);
            if (!line_callback) {
                const unsigned words = vga_wide ? timing->width : timing->width / 2u;
                for (unsigned i = 0; i < words; ++i) packet->payload.vga[i] = 0;
            }
        } else {
            hstx_packet_init(packet, timing, true, false);
        }
        if (line_callback) line_callback(next_vline - active_start, packet);
#else
        packet = line_callback != NULL ? line_callback(next_vline - active_start) : NULL;
        if (packet == NULL || ((uintptr_t)packet & 3u))
            packet = vga_output ? NULL : BLACK_PACKET;
#endif
    } else {
        vsync = next_vline >= timing->v_front && next_vline < timing->v_front + timing->v_sync;
#if defined(GRAPHICS_PC_EMULATOR)
        port3DA = 9;
#endif
#if defined(HSTX_COMPACT_SCANOUT)
        packet = vga_output ? NULL : &compact_packets[slot];
        if (packet) hstx_packet_init(packet, timing, false, vsync);
#else
        packet = vga_output ? NULL : BLANK_PACKET(vsync);
#endif
        if (next_vline == timing->v_front) {
            ++hstx_video_frame_count;
            if (vsync_callback != NULL) vsync_callback();
        }
    }
#if defined(HDMI_SOUND)
    if (!vga_output) {
        if (hdmi_output)
            hstx_packet_set_island(packet, hstx_audio_island(next_vline, timing));
        else
            hstx_packet_set_dvi(packet, timing, vsync);
    }
#endif
    hstx_arm_transfer(slot, packet, vsync);
    if (++next_vline == active_start + timing->height) next_vline = 0;
    hdmi_hstx_line_end();
}

static void __time_critical_func(hstx_set_mode)(unsigned mode) {
    timing = &timings[mode];
#if defined(M2P2_HSTX_AUDIO) && !defined(MURM_EXT_SLAVE)
    // Analog SVGA uses the shared 42 MHz row for either menu refresh.
    if (vga_output && mode) {
        timing = mode == 3u ? &timings[HSTX_ROW_720_VGA] : &timings[HSTX_ROW_800_VGA];
        vga_wide = true;
    }
#endif
    // clk_hstx is sourced by the fixed 504 MHz clk_sys. Write the divider
    // with the serializer stopped; the two-bit field encodes /4 as zero.
    clocks_hw->clk[clk_hstx].div =
        ((timing->clock_div & 3u) << CLOCKS_CLK_HSTX_DIV_INT_LSB);
#if !defined(HSTX_COMPACT_SCANOUT)
    if (vga_output) {
        hstx_vga_blank_init(vga_blank[0], timing, false);
        hstx_vga_blank_init(vga_blank[1], timing, true);
    }
#endif
    hdmi_hstx_prepare_lines(timing);
#if !defined(HDMI_SOUND) && !defined(HSTX_COMPACT_SCANOUT)
    hstx_packet_init(&blank_packets[0], timing, false, false);
    hstx_packet_init(&blank_packets[1], timing, false, true);
    hstx_packet_init(&black_packet, timing, true, false);
#endif
    video_phys_cur = mode;
}

static void __time_critical_func(hstx_dma_irq_handler)(void) {
    uint32_t pending = dma_hw->ints1 & dma_mask;
    if (pending == 0 || !running) {
        return;
    }
    const uint slot = expected_completed_slot;
    const uint32_t expected = 1u << dma_channels[slot];
    if (pending != expected) {
        /* Both completions accumulated or the expected chain was lost.
         * Reset promptly; never interpret the stale callback pointer as the
         * next scanline, and never acknowledge another driver's IRQ source. */
        ++hstx_video_restart_count;
        hstx_halt_dma();
        running = hstx_start_pipeline();
        return;
    }

    dma_hw->ints1 = expected;
    hw_clear_bits(&dma_hw->ch[dma_channels[slot]].al1_ctrl,
                  DMA_CH0_CTRL_TRIG_EN_BITS);
    __dmb();
    /* The partner could have finished between the pending snapshot above
     * and this EN clear, retriggering the completed slot with its old source
     * and reload count. Clearing EN pauses an active channel: BUSY stays set.
     * Do not overwrite source/count on that paused transfer. A new pending
     * completion also means the pipeline has outrun this rearm operation. */
    if ((dma_hw->ch[dma_channels[slot]].ctrl_trig & DMA_CH0_CTRL_TRIG_BUSY_BITS) ||
            (dma_hw->ints1 & dma_mask)) {
        ++hstx_video_restart_count;
        hstx_halt_dma();
        running = hstx_start_pipeline();
        return;
    }
    if (next_vline == 2) {
        const unsigned mode = video_phys_target;
        const bool change_timing = mode != video_phys_cur && mode < HSTX_MODES &&
            (!vga_output || HSTX_VGA_MAX_PIXELS > HSTX_VGA_PIXELS);
#if defined(MURM_EXT_SLAVE)
        extern bool hdmi_hstx_overlay_pending(void);
        extern void hdmi_hstx_overlay_apply(void);
        const bool reload_code = hdmi_hstx_overlay_pending();
#else
        const bool reload_code = false;
#endif
        if (change_timing || reload_code) {
            // Both queued lines are in vblank. Drain DMA before rewriting
            // code or timing. This is a planned resync, not an underrun.
            hstx_halt_dma();
            if (change_timing) hstx_set_mode(mode);
#if defined(MURM_EXT_SLAVE)
            if (reload_code) hdmi_hstx_overlay_apply();
#endif
            running = hstx_start_pipeline();
            return;
        }
    }
    expected_completed_slot ^= 1u;
    hstx_queue_next_transfer(slot);

    /* If the partner completed while this channel was disabled, its chain
     * trigger was lost. Read the departing partner BEFORE the rearmed slot:
     * the reverse order can sample the slot before it starts, then sample
     * the partner after it stops, falsely observing both idle during a
     * perfectly normal chain handoff. */
    __dmb();
    dma_channel_hw_t *partner = &dma_hw->ch[dma_channels[slot ^ 1u]];
    dma_channel_hw_t *rearmed = &dma_hw->ch[dma_channels[slot]];
    uint32_t busy = partner->ctrl_trig;
    busy |= rearmed->ctrl_trig;
    if (!(busy & DMA_CH0_CTRL_TRIG_BUSY_BITS)) {
        /* Confirm once, in the same order, after the first two MMIO reads
         * and a barrier have allowed the chain trigger to propagate. This
         * is a bounded recheck, not a wait loop inside the video IRQ. */
        __dmb();
        busy = partner->ctrl_trig;
        busy |= rearmed->ctrl_trig;
        if (!(busy & DMA_CH0_CTRL_TRIG_BUSY_BITS)) {
            ++hstx_video_restart_count;
            hstx_halt_dma();
            running = hstx_start_pipeline();
        }
    }
}

void hstx_video_set_line_callback(hstx_video_line_callback_t callback) {
    assert(!running);
    line_callback = callback;
}

void hstx_video_set_vsync_callback(hstx_video_vsync_callback_t callback) {
    assert(!running);
    vsync_callback = callback;
}

bool hstx_video_init(void) {
    if (initialized) {
        return owner_core == get_core_num();
    }
    // This backend owns IRQ1. Reject both shared and exclusive handlers;
    // irq_get_exclusive_handler() alone would miss an existing shared chain.
    if (irq_has_handler(DMA_IRQ_1)) {
        return false;
    }
    dma_channels[0] = dma_claim_unused_channel(false);
    if (dma_channels[0] < 0) {
        return false;
    }
    dma_channels[1] = dma_claim_unused_channel(false);
    if (dma_channels[1] < 0) {
        dma_channel_unclaim((uint)dma_channels[0]);
        dma_channels[0] = -1;
        return false;
    }
    dma_mask = (1u << dma_channels[0]) | (1u << dma_channels[1]);
    for (uint slot = 0; slot < 2; ++slot) {
        const uint channel = (uint)dma_channels[slot];
        dma_channel_cleanup(channel);
        dma_channel_config config = dma_channel_get_default_config(channel);
        channel_config_set_read_increment(&config, true);
        channel_config_set_write_increment(&config, false);
        channel_config_set_chain_to(&config, (uint)dma_channels[slot ^ 1u]);
        channel_config_set_dreq(&config, DREQ_HSTX);
        channel_config_set_high_priority(&config, true);
        channel_config_set_transfer_data_size(&config, DMA_SIZE_32);
        dma_ctrl32[slot] = config.ctrl;
    }
    if (vga_output) {
#if !defined(HSTX_COMPACT_SCANOUT)
        hstx_vga_blank_init(vga_blank[0], &timings[0], false);
        hstx_vga_blank_init(vga_blank[1], &timings[0], true);
#endif
    }
#if defined(HDMI_SOUND)
    else {
        hdmi_output = hstx_audio_is_enabled();
        if (hdmi_output)
            hstx_audio_init();
    }
#endif
    owner_core = get_core_num();
    previous_irq_priority = irq_get_priority(DMA_IRQ_1);
    irq_was_enabled = irq_is_enabled(DMA_IRQ_1);
    irq_set_exclusive_handler(DMA_IRQ_1, hstx_dma_irq_handler);
    initialized = true;
    return true;
}

bool hstx_video_start(void) {
    if (!initialized || owner_core != get_core_num()) {
        return false;
    }
    if (running) {
        return true;
    }
    if (clock_get_hz(clk_hstx) != HSTX_VIDEO_CLOCK_HZ ||
            !(clocks_hw->clk[clk_hstx].ctrl & CLOCKS_CLK_HSTX_CTRL_ENABLE_BITS)) {
        return false;
    }
    const uint32_t interrupts = save_and_disable_interrupts();
    for (uint i = 0; i < 8; ++i) {
        const uint pin = HSTX_VIDEO_PIN_BASE + i;
        previous_pin_functions[i] = gpio_get_function(pin);
        previous_pad_config[i] = pads_bank0_hw->io[pin];
        gpio_set_function(pin, GPIO_FUNC_HSTX);
        if (vga_output) {
            gpio_set_slew_rate(pin, GPIO_SLEW_RATE_FAST);
            gpio_set_drive_strength(pin, GPIO_DRIVE_STRENGTH_4MA);
        }
    }
    pins_owned = true;
    irq_set_priority(DMA_IRQ_1, 0);
    irq_set_enabled(DMA_IRQ_1, true);
    hstx_set_mode(0);
    running = hstx_start_pipeline();
    restore_interrupts(interrupts);
    if (!running) {
        hstx_video_stop();
    }
    return running;
}

void hstx_video_stop(void) {
    if (!initialized) {
        return;
    }
    assert(owner_core == get_core_num());
    const uint32_t interrupts = save_and_disable_interrupts();
    running = false;
    irq_set_enabled(DMA_IRQ_1, false);
    hstx_halt_dma();
    irq_clear(DMA_IRQ_1);
    reset_block(RESETS_RESET_HSTX_BITS);
    if (pins_owned) {
        for (uint i = 0; i < 8; ++i) {
            const uint pin = HSTX_VIDEO_PIN_BASE + i;
            gpio_set_function(pin, previous_pin_functions[i]);
            pads_bank0_hw->io[pin] = previous_pad_config[i];
        }
        pins_owned = false;
    }
    irq_set_priority(DMA_IRQ_1, previous_irq_priority);
    irq_set_enabled(DMA_IRQ_1, irq_was_enabled);
    restore_interrupts(interrupts);
}

void hstx_video_deinit(void) {
    if (!initialized) {
        return;
    }
    assert(owner_core == get_core_num());
    hstx_video_stop();
    const uint32_t interrupts = save_and_disable_interrupts();
    irq_set_enabled(DMA_IRQ_1, false);
    irq_clear(DMA_IRQ_1);
    irq_remove_handler(DMA_IRQ_1, hstx_dma_irq_handler);
    for (uint slot = 0; slot < 2; ++slot) {
        dma_channel_cleanup((uint)dma_channels[slot]);
        dma_channel_unclaim((uint)dma_channels[slot]);
        dma_channels[slot] = -1;
    }
    dma_mask = 0;
    initialized = false;
    irq_set_enabled(DMA_IRQ_1, irq_was_enabled);
    restore_interrupts(interrupts);
}

bool hstx_video_is_running(void) {
    return running;
}
