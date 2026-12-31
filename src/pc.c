#include "pc.h"
#include "video_profile.h"
#include "guest_video.h"
#include "mem.h"
#include "ide.h"
#include "dss.h"
#include "csm.h"
#include "misc.h"
#include "core0_periodic.h"
#include "netdrv.h"
#include "profile_subsys.h"
#include "codeprofile.h"
#include "gameport.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <assert.h>
#include <fcntl.h>
#include <unistd.h>
#include <hardware/watchdog.h>
#include "bios/bios.h"
#include "bulk_bounce.h"
#include "../drivers/sdcard/sdcard.h"   /* before psram_init.h: has the board's size of the PSRAM */
#include "psram_init.h"
#include "config_save.h"
#include "boot_watch.h"
#include "csm_psg.h"
#include "font8x14.h"
#include "font8x8.h"
#include "../drivers/vga/vga_tga.h"
#ifdef MURM_EXT_HOST
#include "ext_host_vga.h"
/* Only guest callbacks are redirected. Local renderer/OSD keep their
 * original VGA functions until the remote OSD backend is available. */
#define vga_ioport_read ext_host_vga_io_read
#define vga_ioport_write ext_host_vga_io_write
#define vbe_read ext_host_vbe_read
#define vbe_write ext_host_vbe_write
#define vga_mem_read ext_host_vga_mem_read
#define vga_mem_write ext_host_vga_mem_write
#define vga_mem_write16 ext_host_vga_mem_write16
#define vga_mem_write32 ext_host_vga_mem_write32
#define vga_mem_write_string ext_host_vga_write_string
#endif
#if defined(M2P2_HSTX_AUDIO)
#include "hstx_video.h"
#endif

extern bool SELECT_VGA;

/* Общий bounce-буфер нативных bulk-обменов FatFs <-> гость.
   Условия, при которых его допустимо разделять, - в bulk_bounce.h. */
uint8_t guest_bulk_buf[GUEST_BULK_BUF_SIZE];

#include "mpu401.c.inl"

unsigned long phys_mem_size = 8l << 20;
#if !defined(NO_PAGING)
uint8_t* __scratch_y("guest_ram_base") guest_ram_base = (uint8_t *)PSRAM_BASE_ADDR;
uint8_t *ram_pages;
uint32_t ram_pages_size;
#endif
void* g_pc;

#define cpu_raise_irq cpu_raise_irq

/* ---- Emulink FDD: simple virtual floppy on ports 0xF1F0/0xF1F4 ----------
 * Protocol (matches tiny386 / this BIOS):
 *   OUT 0xF1F0, cmd    – set command (resets argi to 0)
 *   OUT 0xF1F4, arg    – push argument (up to 4); executes after 3rd arg
 *   IN  0xF1F0         – read 32-bit status / result
 *   REP INSB  0xF1F4   – bulk read data (cmd 0x101)
 *   REP OUTSB 0xF1F4   – bulk write data (cmd 0x102)
 *
 * Commands:
 *   0x000 – identify: status = 0xAA55FF00
 *   0x100 – probe drives: status bit6=drv0 present, bit2=drv1 present
 *   0x101 – read sectors:  args[0]=drive, args[1]=CHS(c<<16|h<<8|s), args[2]=count
 *   0x102 – write sectors: same args, then REP OUTSB
 * -------------------------------------------------------------------------*/

/* One sector of device state, separate from the shared disk I/O bounce buffer.
 * Keep it outside PC to preserve the DOS API layout. */
static uint8_t emulink_sector[512];
static uint32_t emulink_lba;

static void emulink_fail(PC *pc)
{
	pc->emulink.cmd = -1;
	pc->emulink.status = 0x80;
	pc->emulink.dataleft = 0;
}

static void emulink_exec(PC *pc)
{
	switch (pc->emulink.cmd) {
	case 0x000:
		pc->emulink.status = 0xaa55ff00;
		pc->emulink.cmd = -1;
		break;
	case 0x100:
		pc->emulink.status = fdds_types();
		pc->emulink.cmd = -1;
		break;
	case 0x101:
	case 0x102: {
		if (pc->emulink.argi != 3)
			break;
		uint32_t drive = pc->emulink.args[0];
		uint32_t chs = pc->emulink.args[1];
		uint32_t count = pc->emulink.args[2];
		if (drive >= 2 || !fdd_is_inserted(drive)) {
			emulink_fail(pc);
			break;
		}
		uint32_t cylinder = chs >> 16;
		uint32_t head = (chs >> 8) & 0xff;
		uint32_t sector = chs & 0xff;
		uint32_t cylinders = fdd_get_cyls(drive);
		uint32_t heads = fdd_get_heads(drive);
		uint32_t sectors = fdd_get_sects(drive);
		if (cylinder >= cylinders || head >= heads || sector == 0 || sector > sectors) {
			emulink_fail(pc);
			break;
		}
		uint32_t lba = (cylinder * heads + head) * sectors + sector - 1;
		if (count == 0 || count > cylinders * heads * sectors - lba) {
			emulink_fail(pc);
			break;
		}
		emulink_lba = lba;
		pc->emulink.dataleft = count * sizeof(emulink_sector);
		pc->emulink.status = 0;
		break;
	}
	default:
		break;
	}
}

static uint32_t emulink_read32(PC *pc)
{
	return pc->emulink.status;
}

static void emulink_cmd_write(PC *pc, uint32_t val)
{
	pc->emulink.cmd = val;
	pc->emulink.argi = 0;
	pc->emulink.dataleft = 0;
	emulink_exec(pc);
}

static void emulink_arg_write(PC *pc, uint32_t val)
{
	if (pc->emulink.argi < 3) {
		pc->emulink.args[pc->emulink.argi++] = val;
		emulink_exec(pc);
	}
}

static bool emulink_sector_io(PC *pc, bool write)
{
	uint8_t drive = pc->emulink.args[0];
	if (!fdd_is_inserted(drive))
		return false;
	FIL *fil = fdd_get_file(drive);
	if (f_lseek(fil, (FSIZE_t)emulink_lba * sizeof(emulink_sector)) != FR_OK)
		return false;
	UINT done;
	FRESULT result = write
		? f_write(fil, emulink_sector, sizeof(emulink_sector), &done)
		: f_read(fil, emulink_sector, sizeof(emulink_sector), &done);
	return result == FR_OK && done == sizeof(emulink_sector);
}

/* Byte PIO and the optional string callbacks use the same device state. */
static bool emulink_transfer_byte(PC *pc, bool write, uint8_t *value)
{
	if (pc->emulink.cmd != (write ? 0x102u : 0x101u) || pc->emulink.dataleft <= 0)
		return false;

	unsigned offset = (-(unsigned)pc->emulink.dataleft) & (sizeof(emulink_sector) - 1);
	if (write)
		emulink_sector[offset] = *value;
	bool sector_end = offset == sizeof(emulink_sector) - 1;
	if ((write ? sector_end : offset == 0) && !emulink_sector_io(pc, write)) {
		emulink_fail(pc);
		return false;
	}
	if (!write)
		*value = emulink_sector[offset];
	if (sector_end)
		++emulink_lba;
	if (--pc->emulink.dataleft == 0)
		pc->emulink.cmd = -1;
	return true;
}

static int emulink_data_string(PC *pc, uint32_t addr, int size, int count, bool write)
{
	if (pc->emulink.cmd != (write ? 0x102u : 0x101u) ||
	    count > pc->emulink.dataleft / size) {
		emulink_fail(pc);
		return count;
	}
	for (int i = 0; i < size * count; ++i) {
		uint8_t value = write ? pload8(addr + i) : 0;
		if (!emulink_transfer_byte(pc, write, &value))
			break;
		if (!write)
			pstore8(addr + i, value);
	}
	return count;
}

/* --------------------------------------------------------------------------*/
#if TRACE_PORTS
static FIL ports_log;
#include <stdarg.h>
void debug_write(const char *fmt, ...) {
	char buf[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	if (n >= (int)sizeof(buf))
		n = sizeof(buf) - 1;
	UINT bw;
	f_write(&ports_log, buf, n, &bw);
	f_sync(&ports_log);
}
#else
#define debug_write(...) (void)0
#endif

static __always_inline u8 _pc_io_read(void *o, int addr)
{
	cp_io_read();
	PC *pc = o;
	u8 val;

    if (COVOX_IS_SOUND_MASTER(pc->covox_enabled) &&
        (addr & 0xffe0) == csm_get_io_base())
        return csm_read((uint16_t)addr);

	switch(addr) {
	case 0x20: case 0x21: case 0xa0: case 0xa1:
		val = i8259_ioport_read(pc->pic, addr);
		return val;
	case 0x3f8: case 0x3f9: case 0x3fa: case 0x3fb:
	case 0x3fc: case 0x3fd: case 0x3fe: case 0x3ff:
		val = 0xff;
		if (pc->enable_serial) {
			pc_input_seen();
			val = u8250_reg_read(pc->serial, addr - 0x3f8);
		}
		return val;
	case 0x2f8: case 0x2f9: case 0x2fa: case 0x2fb:
	case 0x2fc: case 0x2fd: case 0x2fe: case 0x2ff:
	case 0x2e8: case 0x2e9: case 0x2ea: case 0x2eb:
	case 0x2ec: case 0x2ed: case 0x2ee: case 0x2ef:
	case 0x3e8: case 0x3e9: case 0x3ea: case 0x3eb:
	case 0x3ec: case 0x3ed: case 0x3ee: case 0x3ef:
		return 0xff;
	case 0x42:
		/* read delay for PIT channel 2 */
		/* certain guest code needs it to drive pc speaker properly */
		usleep(0);
		/* fall through */
	case 0x40: case 0x41: case 0x43:
		val = i8254_ioport_read(pc->pit, addr);
		return val;
	case 0x70: case 0x71:
		val = cmos_ioport_read(pc->cmos, addr);
		return val;
	case 0x1f0: case 0x1f1: case 0x1f2: case 0x1f3:
	case 0x1f4: case 0x1f5: case 0x1f6: case 0x1f7:
		return ide_ioport_read(pc->ide, addr - 0x1f0);
	case 0x170: case 0x171: case 0x172: case 0x173:
	case 0x174: case 0x175: case 0x176: case 0x177:
		return ide_ioport_read(pc->ide2, addr - 0x170);
	case 0x3f6:
		return ide_status_read(pc->ide);
	case 0x376:
		return ide_status_read(pc->ide2);
	/* FDC ports 0x3F0-0x3F5, 0x3F7 (0x3F6 = IDE alt-status, handled above) */
	case 0x3f0: case 0x3f1: case 0x3f2: case 0x3f3:
	case 0x3f4: case 0x3f5:
	case 0x3f7:
		if (pc->fdc)
			return fdc_ioport_read(pc->fdc, addr);
		return 0xff;
	case 0x3b4: case 0x3b5: case 0x3ba:
	case 0x3c0: case 0x3c1: case 0x3c2: case 0x3c3:
	case 0x3c4: case 0x3c5: case 0x3c6: case 0x3c7:
	case 0x3c8: case 0x3c9: case 0x3ca: case 0x3cb:
	case 0x3cc: case 0x3cd: case 0x3ce: case 0x3cf:
	case 0x3d0: case 0x3d1: case 0x3d2: case 0x3d3:
	case 0x3d4: case 0x3d5: case 0x3d6: case 0x3d7:
	case 0x3d8: case 0x3d9: case 0x3da: case 0x3db:
	case 0x3dc: case 0x3dd: case 0x3de: case 0x3df:
		val = vga_ioport_read(pc->vga, addr);
		return val;
	case 0x92:
		return pc->port92 | 0x02;
	case 0x60:
		val = kbd_read_data(pc->i8042, addr);
		return val;
	case 0x64:
		val = kbd_read_status(pc->i8042, addr);
		return val;
	case 0x61:
		val = pcspk_ioport_read(pc->pcspk);
		return val;
	case 0x62: {
		/* XT switch bank: planar RAM, configured FPU, VGA option ROM,
		 * two emulated floppy slots when the FDC is present. */
		uint8_t switches = (phys_mem_size >= 0xa0000u ? 0x0c :
		                    phys_mem_size >= 0x90000u ? 0x08 :
		                    phys_mem_size >= 0x80000u ? 0x04 : 0x00);
		if (pc->fpu_enabled) switches |= 0x02;
		if (video_profile_is_hercules()) switches |= 0x30;	/* monochrome */
		if (video_profile_is_tga()) switches |= 0x20;		/* 80x25 color */
		if (pc->fdc) switches |= 0x40;
		return pcspk_xt_port_c(pc->pcspk, switches);
	}
	/* The OPL of the Sound Blaster: an AdLib alone does not answer here, or
	 * Sierra's INSTALL.COM offers a Sound Blaster that has no DSP. */
	case 0x220: case 0x221: case 0x222: case 0x223:
	case 0x228: case 0x229:
		if (pc->adlib_enabled && pc->sb16_enabled) return adlib_read(pc->adlib, addr);
		return 0xff;
	case 0x240:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_240) return 0xff;
		return 0xff;
	case 0x241:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_240) return csm_psg_read_data();
		return 0xff;
	case 0x242:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_240) return pc->covox_sample;
		return 0xff;
	case 0x243: case 0x244:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_240) return 0xff;
		return 0xff;
	case 0x388: case 0x389: case 0x38a: case 0x38b:
		if (pc->adlib_enabled)
			return adlib_read(pc->adlib, addr);
		return 0xFF;
	case 0xcfc: case 0xcfd: case 0xcfe: case 0xcff:
		val = i440fx_read_data(pc->i440fx, addr - 0xcfc, 0);
		return val;
	/* NE2000 networking removed */
	case 0x300: case 0x301: case 0x302: case 0x303:
	case 0x304: case 0x305: case 0x306: case 0x307:
	case 0x308: case 0x309: case 0x30a: case 0x30b:
	case 0x30c: case 0x30d: case 0x30e: case 0x30f:
	case 0x310: case 0x31f:
		return 0xff;
	case 0x00: case 0x01: case 0x02: case 0x03:
	case 0x04: case 0x05: case 0x06: case 0x07:
		if (pc->sb16_enabled) sb16_look(pc->sb16, pc->isa_dma);
		val = i8257_read_chan(pc->isa_dma, addr - 0x00, 1);
		return val;
	case 0xf1f4: {
		uint8_t data;
		if (emulink_transfer_byte(pc, false, &data))
			return data;
		return (u8)emulink_read32(pc);
	}
	case 0x08: case 0x09: case 0x0a: case 0x0b:
	case 0x0c: case 0x0d: case 0x0e: case 0x0f:
		val = i8257_read_cont(pc->isa_dma, addr - 0x08, 1);
		return val;
	case 0x81: case 0x82: case 0x83: case 0x87:
		val = i8257_read_page(pc->isa_dma, addr - 0x80);
		return val;
	case 0x481: case 0x482: case 0x483: case 0x487:
		val = i8257_read_pageh(pc->isa_dma, addr - 0x480);
		return val;
	case 0xc0: case 0xc1:
		/* SN76489 is write-only; return 0xFF on read when Tandy active */
		if (pc->tandy_enabled)
			return 0xff;
		if (pc->sb16_enabled) sb16_look(pc->sb16, pc->isa_hdma);
		val = i8257_read_chan(pc->isa_hdma, addr - 0xc0, 1);
		return val;
	case 0xc2: case 0xc4: case 0xc6:
	case 0xc8: case 0xca: case 0xcc: case 0xce:
		if (pc->sb16_enabled) sb16_look(pc->sb16, pc->isa_hdma);
		val = i8257_read_chan(pc->isa_hdma, addr - 0xc0, 1);
		return val;
	case 0xd0: case 0xd2: case 0xd4: case 0xd6:
	case 0xd8: case 0xda: case 0xdc: case 0xde:
		val = i8257_read_cont(pc->isa_hdma, addr - 0xd0, 1);
		return val;
	case 0x89: case 0x8a: case 0x8b: case 0x8f:
		val = i8257_read_page(pc->isa_hdma, addr - 0x88);
		return val;
	case 0x489: case 0x48a: case 0x48b: case 0x48f:
		val = i8257_read_pageh(pc->isa_hdma, addr - 0x488);
		return val;
	case 0x225:
		if (pc->sb16_enabled) {
			return sb16_mixer_read(pc->sb16, addr);
		}
		return 0xFF;
	case 0x226: case 0x22a: case 0x22c: case 0x22d: case 0x22e: case 0x22f:
		if (pc->sb16_enabled) {
			return sb16_dsp_read(pc->sb16, addr);
		}
		return 0xFF;
	case 0x200: case 0x201: case 0x202: case 0x203:
	case 0x204: case 0x205: case 0x206: case 0x207:
		/* Analog game port. When no joystick is configured this returns
		 * 0xF0 - axes timed out, no buttons - which is exactly what an
		 * empty adapter reads, so probing games behave as before. */
		if (pc->joystick_enabled)
			return gameport_read();
		return 0xf0;
	// MPU-401
	case 0x330:
	case 0x331:
		if (pc->mpu401_enabled)
	        return mpu401_read(addr);
		return 0xFF;

	/* --- LPT1 (0x378): принтер + Disney Sound Source ---------------------
	 * data:    защёлка (нужна для detect: write 0xAA/0x55 -> read back).
	 *          При включённом DSS dss_in(0x378) отдаёт тот же последний байт.
	 * status:  DSS использует ТОЛЬКО бит6 (FIFO full). Остальные биты
	 *          доливаем как "принтер готов", иначе INT 17h всегда timeout:
	 *          bit7 nBusy=1, bit4 Select=1, bit3 nError=1  => 0x98.
	 * control: настоящая защёлка (init = 0x04, как было раньше константой).
	 *          dss_out() ведёт свой собственный control, чтение ему не нужно.
	 */
	case 0x378: return pc->dss_enabled ? dss_in(addr) : pc->lpt_data[0];
	case 0x379: return pc->dss_enabled ? (dss_in(addr) | 0x98) : 0xD8;
	case 0x37A: return pc->lpt_ctrl[0];

	/* --- LPT2 (0x278): принтер + Covox ---------------------------------- */
	case 0x278: return pc->lpt_data[1];
	case 0x279: return 0xD8;                 /* idle: nBusy|nAck|Select|nError */
	case 0x27A: return pc->lpt_ctrl[1];
	default:
		//fprintf(stderr, "in 0x%x <= 0x%x\n", addr, 0xff);
		return 0xff;
	}
}

/* Core0 only. Nonzero while the foreground is inside 8237/SB16 code: an
 * 8-bit port access (every DMA and DSP port is 8-bit) or the device part of
 * pc_service. pc_audio_pump() runs from the core0 periodic IRQ and only
 * when this is zero, so it never re-enters that state. */
static volatile uint8_t pc_dev_busy;

static inline __attribute__((always_inline)) void pc_dev_enter(void)
{
	pc_dev_busy++;
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
}

static inline __attribute__((always_inline)) void pc_dev_leave(void)
{
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
	pc_dev_busy--;
}

/* The VGA's own ports: a program that draws in planes selects one for each
 * column, millions of times. From SRAM, past the list of all ports; and so
 * is the status of the AdLib. */
#define PC_VGA_PORT(addr) (((addr) & ~0x1F) == 0x3C0)

static __attribute__((noinline)) u8 pc_io_read_any(void *o, int addr) {
	pc_dev_enter();
	u8 r = _pc_io_read(o, addr);
	pc_dev_leave();
#if AUDIO_TRACE
	if (((PC *)o)->sb16_enabled) sb16_trace_io(((PC *)o)->sb16, addr, r, false);
#endif
	debug_write("R8: %ph <- %02Xh\n", addr, r);
	return r;
}

static u8 __not_in_flash_func(pc_io_read)(void *o, int addr) {
	PC *const pc = o;
	if (PC_VGA_PORT(addr)) return vga_ioport_read(pc->vga, addr);
	if (addr == 0x388 && pc->adlib_enabled && !COVOX_IS_SOUND_MASTER(pc->covox_enabled))
		return adlib_read(pc->adlib, addr);
	return pc_io_read_any(o, addr);
}

static __always_inline u16 _pc_io_read16(void *o, int addr)
{
	PC *pc = o;
	u16 val;

	switch(addr) {
	/* Indexed CRTC ports are adjacent byte registers. */
	case 0x3b4: case 0x3d4:
		val = _pc_io_read(o, addr);
		return val | ((u16)_pc_io_read(o, addr + 1) << 8);
	/* VGA Input Status 1 is byte-wide. Preserve its live status and
	 * attribute-controller flip-flop side effect for IN AX,DX as well. */
	case 0x3ba: case 0x3da:
		val = _pc_io_read(o, addr);
		return val | ((u16)_pc_io_read(o, addr + 1) << 8);
	case 0x1ce: case 0x1cf:
		val = vbe_read(pc->vga, addr - 0x1ce);
		return val;
	/* IDE ports */
	case 0x1f0:
		return ide_data_readw(pc->ide);
	case 0x170:
		return ide_data_readw(pc->ide2);
	case 0xcf8:
		val = i440fx_read_addr(pc->i440fx, 0, 1);
		return val;
	case 0xcfc: case 0xcfe:
		val = i440fx_read_data(pc->i440fx, addr - 0xcfc, 1);
		return val;
	/* NE2000 networking removed */
	case 0x310:
		return 0xffff;
	case 0x220:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_220) {
			u16 lo = _pc_io_read(o, addr);
			u16 hi = _pc_io_read(o, addr + 1);
			return lo | (hi << 8);
		}
		if (pc->adlib_enabled) {
			u16 lo = _pc_io_read(o, addr);
			u16 hi = _pc_io_read(o, addr + 1);
			return lo | (hi << 8);
		}
		return 0xFFFF;
	case 0x228: case 0x388: case 0x38a:
		if (pc->adlib_enabled) {
			u16 lo = _pc_io_read(o, addr);
			u16 hi = _pc_io_read(o, addr + 1);
			return lo | (hi << 8);
		}
		return 0xFFFF;
	case 0x240:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_240) {
			u16 lo = _pc_io_read(o, addr);
			u16 hi = _pc_io_read(o, addr + 1);
			return lo | (hi << 8);
		}
		return 0xFFFF;
	/* Game port. Games normally use IN AL, but a 16-bit read must not
	 * silently return 0 - that reads as "axes already timed out" and the
	 * stick looks stuck at one extreme. */
	case 0x200: case 0x201: case 0x202: case 0x203:
	case 0x204: case 0x205: case 0x206: case 0x207:
		if (pc->joystick_enabled)
			return 0xff00u | gameport_read();
		return 0xfff0u;
	default:
		return 0;
	}
}

static u16 pc_io_read16(void *o, int addr) {
	pc_dev_enter();
	u16 r = _pc_io_read16(o, addr);
	pc_dev_leave();
	debug_write("R16: %ph <- %04Xh\n", addr, r);
	return r;
}

static __always_inline u32 _pc_io_read32(void *o, int addr)
{
	PC *pc = o;
	u32 val;
	switch(addr) {
	/* IDE ports */
	case 0x1f0:
		return ide_data_readl(pc->ide);
	case 0x170:
		return ide_data_readl(pc->ide2);
	case 0x3cc:
		return (get_uticks() - pc->boot_start_time) / 1000;
	case 0xcf8:
		val = i440fx_read_addr(pc->i440fx, 0, 2);
		return val;
	case 0xcfc:
		val = i440fx_read_data(pc->i440fx, 0, 2);
		return val;
	/* Emulink FDD status port */
	case 0xf1f0:
		return emulink_read32(pc);
	default:
		return 0;
	}
}

static u32 pc_io_read32(void *o, int addr) {
	u32 r = _pc_io_read32(o, addr);
	debug_write("R32: %ph <- %08Xh\n", addr, r);
	return r;
}

static int pc_io_read_string(void *o, int addr, uint32_t buf, int size, int count)
{
	debug_write("RS: %ph [%d / %d]\n", addr, size, count);
	PC *pc = o;
	switch(addr) {
	case 0x1f0:
		return ide_data_read_string(pc->ide, buf, size, count);
	case 0x170:
		return ide_data_read_string(pc->ide2, buf, size, count);
	case 0xf1f4:
		return emulink_data_string(pc, buf, size, count, false);
	}
	return 0;
}

#if EMULATE_LTEMS
uint8_t ems_pages[4] = {0};
uint32_t ems_backing_linear_base = 0;

static inline uint32_t ems_selected_offset(uint32_t addr)
{
    uint32_t offset = addr - EMS_START;
    uint8_t selector = ems_pages[(offset >> 14) & 3u];
    return (uint32_t)selector * 0x4000u + (offset & 0x3fffu);
}

static uint8_t __not_in_flash_func(ems_direct_read8)(uint32_t addr)
{
    return PC_RAM[ems_backing_linear_base + ems_selected_offset(addr)];
}
static uint16_t __not_in_flash_func(ems_direct_read16)(uint32_t addr)
{
    return *(uint16_t *)(PC_RAM + ems_backing_linear_base + ems_selected_offset(addr));
}
static uint32_t __not_in_flash_func(ems_direct_read32)(uint32_t addr)
{
    return *(uint32_t *)(PC_RAM + ems_backing_linear_base + ems_selected_offset(addr));
}
static void __not_in_flash_func(ems_direct_write8)(uint32_t addr, uint8_t value)
{
    PC_RAM[ems_backing_linear_base + ems_selected_offset(addr)] = value;
}
static void __not_in_flash_func(ems_direct_write16)(uint32_t addr, uint16_t value)
{
    *(uint16_t *)(PC_RAM + ems_backing_linear_base + ems_selected_offset(addr)) = value;
}
static void __not_in_flash_func(ems_direct_write32)(uint32_t addr, uint32_t value)
{
    *(uint32_t *)(PC_RAM + ems_backing_linear_base + ems_selected_offset(addr)) = value;
}
static uint8_t *__not_in_flash_func(ems_direct_span_ptr)(uint32_t addr,
                                                         uint32_t *span,
                                                         bool write_access)
{
    (void)span;
    (void)write_access;
    return PC_RAM + ems_backing_linear_base + ems_selected_offset(addr);
}

#if !defined(NO_PAGING)
static uint8_t __not_in_flash_func(ems_paged_read8)(uint32_t addr)
{
    return ega128_pload8(ems_backing_linear_base + ems_selected_offset(addr));
}
static uint16_t __not_in_flash_func(ems_paged_read16)(uint32_t addr)
{
    return ega128_pload16(ems_backing_linear_base + ems_selected_offset(addr));
}
static uint32_t __not_in_flash_func(ems_paged_read32)(uint32_t addr)
{
    return ega128_pload32(ems_backing_linear_base + ems_selected_offset(addr));
}
static void __not_in_flash_func(ems_paged_write8)(uint32_t addr, uint8_t value)
{
    ega128_pstore8(ems_backing_linear_base + ems_selected_offset(addr), value);
}
static void __not_in_flash_func(ems_paged_write16)(uint32_t addr, uint16_t value)
{
    ega128_pstore16(ems_backing_linear_base + ems_selected_offset(addr), value);
}
static void __not_in_flash_func(ems_paged_write32)(uint32_t addr, uint32_t value)
{
    ega128_pstore32(ems_backing_linear_base + ems_selected_offset(addr), value);
}
static uint8_t *__not_in_flash_func(ems_paged_span_ptr)(uint32_t addr,
                                                        uint32_t *span,
                                                        bool write_access)
{
    return ega128_page_ptr(ems_backing_linear_base + ems_selected_offset(addr),
                           span, write_access);
}
#endif

ems_read8_fn ems_mem_read8 = ems_direct_read8;
ems_read16_fn ems_mem_read16 = ems_direct_read16;
ems_read32_fn ems_mem_read32 = ems_direct_read32;
ems_write8_fn ems_mem_write8 = ems_direct_write8;
ems_write16_fn ems_mem_write16 = ems_direct_write16;
ems_write32_fn ems_mem_write32 = ems_direct_write32;
ems_span_ptr_fn ems_mem_span_ptr = ems_direct_span_ptr;

#if EMULATE_LTEMS
void __not_in_flash_func(pstore8)(uint32_t addr, uint8_t val)
{
    if (unlikely(VGA_WINDOW(addr))) {
        iomem_write8(g_pc, addr, val);
        return;
    }
    if (unlikely(EMS_WINDOW(addr))) {
        ems_mem_write8(addr, val);
        return;
    }
    guest_note_write_n(addr, 1u);
#if !defined(NO_PAGING)
    ega128_mem_write8(addr, val);
#else
#if CHECK_RAM_BOARDER_ENABLED
    if (unlikely(addr >= phys_mem_size))
        return;
#endif
    PC_RAM[addr] = val;
#endif
}

uint32_t __not_in_flash_func(pload32)(uint32_t addr)
{
    if (unlikely(VGA_WINDOW(addr)))
        return iomem_read32(g_pc, addr);
    if (unlikely(EMS_WINDOW(addr)))
        return ems_mem_read32(addr);
#if !defined(NO_PAGING)
    return ega128_mem_read32(addr);
#else
#if CHECK_RAM_BOARDER_ENABLED
    if (unlikely(addr >= phys_mem_size))
        return 0xFFFFFFFFu;
#endif
    return *(uint32_t *)(PC_RAM + addr);
#endif
}

void __not_in_flash_func(pstore32)(uint32_t addr, uint32_t val)
{
    if (unlikely(VGA_WINDOW(addr))) {
        iomem_write32(g_pc, addr, val);
        return;
    }
    if (unlikely(EMS_WINDOW(addr))) {
        ems_mem_write32(addr, val);
        return;
    }
    guest_note_write_n(addr, 4u);
#if !defined(NO_PAGING)
    ega128_mem_write32(addr, val);
#else
#if CHECK_RAM_BOARDER_ENABLED
    if (unlikely(addr >= phys_mem_size))
        return;
#endif
    *(uint32_t *)(PC_RAM + addr) = val;
#endif
}
#endif

void ems_select_direct_backend(uint32_t linear_base)
{
    ems_backing_linear_base = linear_base;
    ems_mem_read8 = ems_direct_read8;
    ems_mem_read16 = ems_direct_read16;
    ems_mem_read32 = ems_direct_read32;
    ems_mem_write8 = ems_direct_write8;
    ems_mem_write16 = ems_direct_write16;
    ems_mem_write32 = ems_direct_write32;
    ems_mem_span_ptr = ems_direct_span_ptr;
}
#if !defined(NO_PAGING)
void ems_select_paged_backend(uint32_t linear_base)
{
    ems_backing_linear_base = linear_base;
    ems_mem_read8 = ems_paged_read8;
    ems_mem_read16 = ems_paged_read16;
    ems_mem_read32 = ems_paged_read32;
    ems_mem_write8 = ems_paged_write8;
    ems_mem_write16 = ems_paged_write16;
    ems_mem_write32 = ems_paged_write32;
    ems_mem_span_ptr = ems_paged_span_ptr;
}
#endif

inline static void out_ems(const uint16_t port, const uint8_t data) {
    ems_pages[port & 3] = data;
}
#endif

#if XLAT
/* Only handlers that cannot write guest RAM or change its mapping. */
bool pc_xlat_safe_out(void *o, uint16_t port, bool word)
{
    PC *pc = o;
    if (COVOX_IS_SOUND_MASTER(pc->covox_enabled) &&
        (port & 0xffe0u) == csm_get_io_base())
        return false;
    switch (port) {
    case 0x20: case 0x21: case 0xa0: case 0xa1:
    case 0x40: case 0x41: case 0x42: case 0x43:
    case 0x80: case 0xed:
    case 0x61:  /* speaker and PIT channel 2 only; no RAM or mapping writes */
        return !word;
    /* Legacy VGA register writes touch VGAState only. The CPU code
     * cache never covers the VGA aperture (A0000-BFFFF). */
    case 0x3c0 ... 0x3de:
        return true;
    case 0x3df:
        return !word;
    case 0x228: case 0x388: case 0x38a:
        return true;
    case 0x229: case 0x389: case 0x38b:
        return !word;
    default:
        return false;
    }
}
/* pc_io_write32 has its own dispatch, not two generic word writes.
 * Only its default (no-op) is admitted until individual device handlers
 * have been audited for guest writes/mapping changes. */
bool pc_xlat_safe_out32(uint16_t port)
{
    switch(port) {
    case 0x1f0: case 0x170: case 0xcf8: case 0xcfc:
    case 0xf1f0: case 0xf1f4:
    case 0x260: case 0x261: case 0x262: case 0x263:
        return false;
    default: return true;
    }
}
#endif

static void pc_io_write_dev(void *o, int addr, u8 val)
{
	cp_io_write();
	debug_write("W8: %ph -> %02Xh\n", addr, val);
	PC *pc = o;
#if AUDIO_TRACE
	if (pc->sb16_enabled) sb16_trace_io(pc->sb16, addr, val, true);
#endif
    if (COVOX_IS_SOUND_MASTER(pc->covox_enabled) &&
        (addr & 0xffe0) == csm_get_io_base()) {
        /* Keep the pre-existing Sound Master PSG path alive in parallel
         * with the AY8930 shadow used by csm.c for AYDMA.  In HW-AY mode
         * these calls also forward compatible PSG register traffic to
         * the physical AY-3-8910. */
        if (COVOX_IS_SOUND_MASTER(pc->covox_enabled)) {
            switch ((uint16_t)(addr - csm_get_io_base()) & 0x1f) {
            case 0:
                csm_psg_select_register(val);
                break;
            case 1:
                csm_psg_write_data(val);
                break;
            default:
                break;
            }
        }
        csm_write((uint16_t)addr, val);
        if (COVOX_IS_SOUND_MASTER(pc->covox_enabled))
            csm_psg_set_channel_c_output(csm_channel_c_output_enabled());
        return;
    }
	switch(addr) {
	case 0x80: case 0xed:
		/* used by linux, for io delay */
		return;
	case 0x20: case 0x21: case 0xa0: case 0xa1:
		i8259_ioport_write(pc->pic, addr, val);
		return;
	case 0x3f8: case 0x3f9: case 0x3fa: case 0x3fb:
	case 0x3fc: case 0x3fd: case 0x3fe: case 0x3ff:
		if (pc->enable_serial) {
			pc_input_seen();
			u8250_reg_write(pc->serial, addr - 0x3f8, val);
		}
		return;
#if EMULATE_LTEMS
    case 0x260: case 0x261: case 0x262: case 0x263:
		out_ems(addr, val);
        return;
#endif
	case 0x2f8: case 0x2f9: case 0x2fa: case 0x2fb:
	case 0x2fc: case 0x2fd: case 0x2fe: case 0x2ff:
	case 0x2e8: case 0x2e9: case 0x2ea: case 0x2eb:
	case 0x2ec: case 0x2ed: case 0x2ee: case 0x2ef:
	case 0x3e8: case 0x3e9: case 0x3ea: case 0x3eb:
	case 0x3ec: case 0x3ed: case 0x3ee: case 0x3ef:
		return;
	case 0x40: case 0x41: case 0x42: case 0x43:
		i8254_ioport_write(pc->pit, addr, val);
		if (addr == 0x40)
			core0_tick_soon();
		return;
	case 0x70: case 0x71:
		cmos_ioport_write(pc->cmos, addr, val);
		if (addr == 0x71 && cmos_periodic(pc->cmos))
			core0_tick_soon();
		return;
	/* IDE ports */
	case 0x1f0: case 0x1f1: case 0x1f2: case 0x1f3:
	case 0x1f4: case 0x1f5: case 0x1f6: case 0x1f7:
		ide_ioport_write(pc->ide, addr - 0x1f0, val);
		return;
	case 0x170: case 0x171: case 0x172: case 0x173:
	case 0x174: case 0x175: case 0x176: case 0x177:
		ide_ioport_write(pc->ide2, addr - 0x170, val);
		return;
	case 0x3f6:
		ide_cmd_write(pc->ide, val);
		return;
	case 0x376:
		ide_cmd_write(pc->ide2, val);
		return;
	/* FDC ports 0x3F0-0x3F5, 0x3F7 */
	case 0x3f0: case 0x3f1: case 0x3f2: case 0x3f3:
	case 0x3f4: case 0x3f5:
	case 0x3f7:
		if (pc->fdc)
			fdc_ioport_write(pc->fdc, addr, val);
		return;
	case 0x3b4: case 0x3b5: case 0x3b8: case 0x3ba: case 0x3bf:
	case 0x3c0: case 0x3c1: case 0x3c2: case 0x3c3:
	case 0x3c4: case 0x3c5: case 0x3c6: case 0x3c7:
	case 0x3c8: case 0x3c9: case 0x3ca: case 0x3cb:
	case 0x3cc: case 0x3cd: case 0x3ce: case 0x3cf:
	case 0x3d0: case 0x3d1: case 0x3d2: case 0x3d3:
	case 0x3d4: case 0x3d5: case 0x3d6: case 0x3d7:
	case 0x3d8: case 0x3d9: case 0x3da: case 0x3db:
	case 0x3dc: case 0x3dd: case 0x3de: case 0x3df:
		vga_ioport_write(pc->vga, addr, val);
		return;
	case 0xf1f4:
		(void)emulink_transfer_byte(pc, true, &val);
		return;
	case 0x402:
		return;
	case 0x92:
		/* Fast A20 gate is hard-wired on; preserve all other port bits. */
		pc->port92 = val | 0x02;
		cpu_set_a20(pc->cpu, 1);
		return;
	case 0x60:
		kbd_write_data(pc->i8042, addr, val);
		return;
	case 0x64:
		kbd_write_command(pc->i8042, addr, val);
		return;
	case 0x61:
		pcspk_ioport_write(pc->pcspk, val);
		i8042_xt_port_b(pc->i8042, (uint8_t)val);
		return;
	case 0x63:
		/* External XT firmware explicitly configures the 8255. */
		if (pc->bios && pc->bios[0]) {
			pcspk_xt_ppi_write(pc->pcspk, val);
			if (val == 0x99)
				i8042_xt_mode(pc->i8042, 1);
		}
		return;
	case 0x220: case 0x221: case 0x222: case 0x223:
		if (pc->adlib_enabled) adlib_write(pc->adlib, addr, val);
		return;
	case 0x240:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_240) { csm_psg_select_register(val); return; }
		return;
	case 0x241:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_240) { csm_psg_write_data(val); return; }
		return;
	case 0x242:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_240) { pc->covox_sample = val; return; }
		return;
	case 0x243: case 0x244:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_240) return; /* legacy fallback */
		return;
	case 0x228: case 0x229:
	case 0x388: case 0x389: case 0x38a: case 0x38b:
		if (pc->adlib_enabled)
			adlib_write(pc->adlib, addr, val);
		return;
	case 0x8900:
		switch (val) {
		case 'S': if (pc->shutdown_state == 0) pc->shutdown_state = 1; break;
		case 'h': if (pc->shutdown_state == 1) pc->shutdown_state = 2; break;
		case 'u': if (pc->shutdown_state == 2) pc->shutdown_state = 3; break;
		case 't': if (pc->shutdown_state == 3) pc->shutdown_state = 4; break;
		case 'd': if (pc->shutdown_state == 4) pc->shutdown_state = 5; break;
		case 'o': if (pc->shutdown_state == 5) pc->shutdown_state = 6; break;
		case 'w': if (pc->shutdown_state == 6) pc->shutdown_state = 7; break;
		case 'n': if (pc->shutdown_state == 7) pc->shutdown_state = 8; break;
		default : pc->shutdown_state = 0; break;
		}
		return;
	case 0xcfc: case 0xcfd: case 0xcfe: case 0xcff:
		i440fx_write_data(pc->i440fx, addr - 0xcfc, val, 0);
		return;
	/* NE2000 networking removed */
	case 0x300: case 0x301: case 0x302: case 0x303:
	case 0x304: case 0x305: case 0x306: case 0x307:
	case 0x308: case 0x309: case 0x30a: case 0x30b:
	case 0x30c: case 0x30d: case 0x30e: case 0x30f:
	case 0x310: case 0x31f:
		return;
	case 0x00: case 0x01: case 0x02: case 0x03:
	case 0x04: case 0x05: case 0x06: case 0x07:
		if (pc->sb16_enabled) sb16_sync(pc->sb16);
		i8257_write_chan(pc->isa_dma, addr - 0x00, val, 1);
		return;
	case 0x08: case 0x09: case 0x0a: case 0x0b:
	case 0x0c: case 0x0d: case 0x0e: case 0x0f:
		if (pc->sb16_enabled) sb16_sync(pc->sb16);
		i8257_write_cont(pc->isa_dma, addr - 0x08, val, 1);
		return;
	case 0x81: case 0x82: case 0x83: case 0x87:
		if (pc->sb16_enabled) sb16_sync(pc->sb16);
		i8257_write_page(pc->isa_dma, addr - 0x80, val);
		return;
	case 0x481: case 0x482: case 0x483: case 0x487:
		if (pc->sb16_enabled) sb16_sync(pc->sb16);
		i8257_write_pageh(pc->isa_dma, addr - 0x480, val);
		return;
	/* 0xC0/0xC1: SN76489 data port when Tandy enabled, hdma ch0 otherwise.
	 * 0xC2-0xCE: always hdma (Tandy only occupied 0xC0). */
	case 0xc0: case 0xc1:
		if (pc->tandy_enabled)
			sn76489_out(val);
		else {
			if (pc->sb16_enabled) sb16_sync(pc->sb16);
			i8257_write_chan(pc->isa_hdma, addr - 0xc0, val, 1);
		}
		return;
	case 0xc2: case 0xc4: case 0xc6:
	case 0xc8: case 0xca: case 0xcc: case 0xce:
		if (pc->sb16_enabled) sb16_sync(pc->sb16);
		i8257_write_chan(pc->isa_hdma, addr - 0xc0, val, 1);
		return;
	case 0xd0: case 0xd2: case 0xd4: case 0xd6:
	case 0xd8: case 0xda: case 0xdc: case 0xde:
		if (pc->sb16_enabled) sb16_sync(pc->sb16);
		i8257_write_cont(pc->isa_hdma, addr - 0xd0, val, 1);
		return;
	case 0x89: case 0x8a: case 0x8b: case 0x8f:
		if (pc->sb16_enabled) sb16_sync(pc->sb16);
		i8257_write_page(pc->isa_hdma, addr - 0x88, val);
		return;
	case 0x489: case 0x48a: case 0x48b: case 0x48f:
		if (pc->sb16_enabled) sb16_sync(pc->sb16);
		i8257_write_pageh(pc->isa_hdma, addr - 0x488, val);
		return;
	case 0x224:
		if (pc->sb16_enabled) {
			sb16_mixer_write_indexb(pc->sb16, addr, val);
		}
		return;
	case 0x225:
		if (pc->sb16_enabled) {
			sb16_mixer_write_datab(pc->sb16, addr, val);
		}
		return;
	case 0x226: case 0x22c:
		if (pc->sb16_enabled) {
			sb16_dsp_write(pc->sb16, addr, val);
		}
		return;
	/* Tandy 3-Voice Sound (SN76489) - additional alias ports.
	 * Primary port 0xC0 is handled above.
	 * 0x1E0: Tandy 1000 SX/TX/HX data port
	 * 0x2C0: Tandy 1000 A/B mirror */
	case 0x1E0: case 0x2C0:
		if (pc->tandy_enabled)
			sn76489_out(val);
		return;
	/* Covox Speech Thing (parallel port DAC)
	 * 0x278 = LPT2 data. */
	case 0x278:
		pc->lpt_data[1] = val;              /* latch! */
		if (pc->covox_enabled != COVOX_DISABLED) pc->covox_sample = val;
		return;
	case 0x27A:
		pc->lpt_ctrl[1] = val & 0x1F;
		return;
	// MPU-401
	case 0x330:
	case 0x331:
		if (pc->mpu401_enabled)
			mpu401_write(addr, val);
		return;
	// Disney Sound Source
	case 0x378:
		pc->lpt_data[0] = val;              /* latch! */
		if (pc->dss_enabled) dss_out(addr, val);
		return;
	case 0x37A:
		pc->lpt_ctrl[0] = val & 0x1F;
		if (pc->dss_enabled) dss_out(addr, val);
		return;
	/* Game port: any write fires the axis one-shots. The value written
	 * is irrelevant on real hardware and is ignored here too. */
	case 0x200: case 0x201: case 0x202: case 0x203:
	case 0x204: case 0x205: case 0x206: case 0x207:
		if (pc->joystick_enabled)
			gameport_write();
		return;
	/* LPT status/control ports are read-only - writes ignored */
	case 0x379: case 0x279:
	default:
///		fprintf(stderr, "out 0x%x => 0x%x\n", val, addr);
		return;
	}
}

static __attribute__((noinline)) void pc_io_write_any(void *o, int addr, u8 val)
{
	pc_dev_enter();
	pc_io_write_dev(o, addr, val);
	pc_dev_leave();
}

static void __not_in_flash_func(pc_io_write)(void *o, int addr, u8 val)
{
	if (PC_VGA_PORT(addr)) vga_ioport_write(((PC *)o)->vga, addr, val);
	else pc_io_write_any(o, addr, val);
}

static void pc_io_write16(void *o, int addr, u16 val)
{
	debug_write("W16: %ph -> %04Xh\n", addr, val);
	PC *pc = o;
	switch(addr) {
	/* IDE ports */
	case 0x1f0:
		ide_data_writew(pc->ide, val);
		return;
	case 0x170:
		ide_data_writew(pc->ide2, val);
		return;
	case 0x220:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_220) {
			pc_io_write(o, addr, (uint8_t)val);
			pc_io_write(o, addr + 1, (uint8_t)(val >> 8));
			return;
		}
		if (pc->adlib_enabled) {
			pc_io_write(o, addr, (uint8_t)val);
			pc_io_write(o, addr + 1, (uint8_t)(val >> 8));
		}
		return;
	case 0x228: case 0x388: case 0x38a:
		if (pc->adlib_enabled) {
			pc_io_write(o, addr, (uint8_t)val);
			pc_io_write(o, addr + 1, (uint8_t)(val >> 8));
		}
		return;
	case 0x240:
		if (pc->covox_enabled == COVOX_SOUND_MASTER_240) {
			pc_io_write(o, addr, (uint8_t)val);
			pc_io_write(o, addr + 1, (uint8_t)(val >> 8));
		}
		return;
    case 0x260: case 0x261: case 0x262: case 0x263:
		pc_io_write(o, addr, (uint8_t) val);
		pc_io_write(o, addr + 1, val >> 8);
        return;
	case 0x3b4: case 0x3b5: case 0x3b8: case 0x3ba: case 0x3bf:
	case 0x3c0: case 0x3c1: case 0x3c2: case 0x3c3:
	case 0x3c4: case 0x3c5: case 0x3c6: case 0x3c7:
	case 0x3c8: case 0x3c9: case 0x3ca: case 0x3cb:
	case 0x3cc: case 0x3cd: case 0x3ce: case 0x3cf:
	case 0x3d0: case 0x3d1: case 0x3d2: case 0x3d3:
	case 0x3d4: case 0x3d5: case 0x3d6: case 0x3d7:
	case 0x3d8: case 0x3d9: case 0x3da: case 0x3db:
	case 0x3dc: case 0x3dd: case 0x3de:
		vga_ioport_write(pc->vga, addr, val & 0xff);
		vga_ioport_write(pc->vga, addr + 1, (val >> 8) & 0xff);
		return;
	case 0x1ce: case 0x1cf:
		vbe_write(pc->vga, addr - 0x1ce, val);
		return;
	case 0xcfc: case 0xcfe:
		i440fx_write_data(pc->i440fx, addr - 0xcfc, val, 1);
		return;
	/* NE2000 networking removed */
	case 0x310:
		return;
	default:
///		fprintf(stderr, "outw 0x%x => 0x%x\n", val, addr);
		return;
	}
}

static void pc_io_write32(void *o, int addr, u32 val)
{
	debug_write("W32: %ph -> %08Xh\n", addr, val);
	PC *pc = o;
	switch(addr) {
	/* IDE ports */
	case 0x1f0:
		ide_data_writel(pc->ide, val);
		return;
	case 0x170:
		ide_data_writel(pc->ide2, val);
		return;
	case 0xcf8:
		i440fx_write_addr(pc->i440fx, 0, val, 2);
		return;
	case 0xcfc:
		i440fx_write_data(pc->i440fx, 0, val, 2);
		return;
	/* Emulink FDD command/data ports */
	case 0xf1f0:
		emulink_cmd_write(pc, val);
		return;
	case 0xf1f4:
		emulink_arg_write(pc, val);
		return;
    case 0x260: case 0x261: case 0x262: case 0x263:
		pc_io_write16(o, addr, (uint16_t) val);
		pc_io_write16(o, addr + 2, val >> 16);
        return;
	default:
///		do_log(stderr, "outd 0x%x => 0x%x\n", val, addr);
		return;
	}
}

static int pc_io_write_string(void *o, int addr, uint32_t buf, int size, int count)
{
	debug_write("WS: %ph [%d / %d]\n", addr, size, count);
	PC *pc = o;
	switch(addr) {
	case 0x1f0:
		return ide_data_write_string(pc->ide, buf, size, count);
	case 0x170:
		return ide_data_write_string(pc->ide2, buf, size, count);
	case 0xf1f4:
		return emulink_data_string(pc, buf, size, count, true);
	}
	return 0;
}

void pc_vga_step(void *o)
{
	PC *pc = o;
	int refresh = vga_step(pc->vga);
	if (refresh) {
		vga_refresh(pc->vga, pc->redraw, pc->redraw_data, 0);
	}
}

static uint32_t pc_last_device_service;
#if XLAT
static uint32_t pc_last_full_service;
#define PC_FULL_SERVICE_US 1000u
/* The platform's poll (USB host, keyboards, mice, pads) is some KiB of flash:
 * each one pushes as much guest memory out of the XIP cache, and all of it
 * is events that wait in queues. Between the guest's bursts this is enough;
 * pc_service() from native code always polls. */
#define PC_POLL_US 4000u
static uint32_t pc_last_poll;
static uint32_t pc_last_input;          /* a second without: half as often */
#endif
void pc_input_seen(void)
{
#if XLAT
    pc_last_input = get_uticks();
#endif
}

/* One shared token bucket, including reentrant BIOS/DOS pc_step calls.
 * Credit is in thousandths of an instruction; milli-MIPS = tokens/us.
 * Sample the global retirement counter, not per-call deltas (nested calls
 * would otherwise charge the same instructions twice). */
#define PC_RATE_WINDOW_US 400u
static int pc_rate_limit;
static uint32_t pc_rate_time, pc_rate_retired;
static int64_t pc_rate_credit;

static void __not_in_flash_func(pc_rate_update)(PC *pc, int limit)
{
    const uint32_t now = get_uticks();
    const uint32_t retired = (uint32_t)cpui386_get_cycle(pc->cpu);
    if (pc_rate_limit != limit) {
        pc_rate_limit = limit;
        pc_rate_credit = 0;
    } else {
        const uint32_t elapsed = now - pc_rate_time;
        const uint32_t ran = retired - pc_rate_retired;
        const int64_t cap = limit * PC_RATE_WINDOW_US < 1000u ?
                            1000 : (int64_t)limit * PC_RATE_WINDOW_US;
        pc_rate_credit += (int64_t)elapsed * limit - (int64_t)ran * 1000;
        if (pc_rate_credit > cap) pc_rate_credit = cap;
    }
    pc_rate_time = now;
    pc_rate_retired = retired;
}

#if XLAT
#include "fdos/xlat/xlat.h"
#include "fdos/xlat/stream_trace.h"
#endif

static void __not_in_flash_func(pc_service_impl)(PC *pc, bool full, bool poll)
{
    /*
     * Native ELF code runs synchronously on core0, so the outer emulation
     * loop cannot reach pc_step() until the native application yields.  This
     * is the same device tail normally executed after a CPU burst, but it is
     * deliberately separated from cpu_step(): cooperative yield must never
     * execute or advance guest CPU state.
     */
    pc_last_device_service = get_uticks();
#if XLAT
    if (full)
        pc_last_full_service = pc_last_device_service;
#endif

    /* What has nothing to do is not called: this code is in SRAM, most of the
     * functions are in flash, and what they read of it pushes the lines of the
     * guest out of the XIP cache, 2500 times a second. */
    if (full) {
        /* Завершение отложенного INT 15h/AH=83h (см. bios_15h.c). */
        extern void bios_15h_event_wait_tick(void);
        extern bool event_wait_armed;
        if (event_wait_armed)
            bios_15h_event_wait_tick();
    }

    PROF_T(t_dev);
    /* reset_request is handled in main.c via load_bios_and_reset() */
    int refresh = vga_step(pc->vga);
    if (pc->enable_serial) {
        const bool busy = u8250_busy(pc->serial);
        if (busy)
            pc_input_seen();
        if (busy || poll)
            u8250_update(pc->serial);
    }
    if (netdrv_active)
        netdrv_service();
    if (sdcard_reading)
        sdcard_idle();
    if (full)
        kbd_step(pc->i8042);
    pc_dev_enter();
    const unsigned later = sb16_later(pc->sb16, get_uticks(), SB16_SERVICE_US);
    i8257_dma_run_but(pc->isa_dma, later);
    i8257_dma_run_but(pc->isa_hdma, later >> 4);
    if (!later)
        sb16_service(pc->sb16, get_uticks());
    csm_service();
    if (full && pc->fdc) fdc_tick(pc->fdc);
    pc_dev_leave();
    PROF_ADD(t_dev, devices);

    {
        PROF_T(t_poll);
        if (poll && pc->poll) {
#if XLAT
            pc_last_poll = pc_last_device_service;
#endif
#if VGA_LENDS
            vga_lent_look = true;
#endif
#if FAST16_STATS
            const uint32_t t0 = get_uticks();
#endif
            pc->poll(pc->redraw_data);
#if FAST16_STATS
            fast16_stats.poll_us += get_uticks() - t0;
#endif
        }
        PROF_ADD(t_poll, poll);
    }
    {
        PROF_T(t_refresh);
        if (refresh && pc->redraw) {
            vga_refresh(pc->vga, pc->redraw, pc->redraw_data,
                        pc->full_update != 0);
            if (pc->full_update == 2)
                pc->full_update = 0;
        }
        PROF_ADD(t_refresh, refresh);
    }
#if XLAT
#if XLAT_LOG
    if (full)
        ++xlat_stats.service_clean;
    xlat_note_service(get_uticks() - pc_last_device_service);
#endif
#endif
#if FAST16_STATS
    fast16_stats.service_us += get_uticks() - pc_last_device_service;
    fast16_stats.services++;
#endif
#if XLAT_STREAM_TRACE
    ST_REC(ST_SVC, full ? 1u : 0u, 0u, 0, 0, get_uticks() - pc_last_device_service, 0, 0);
#endif
}

static void __no_inline_not_in_flash_func(pc_service_due)(PC *pc)
{
#if XLAT
    const uint32_t now = get_uticks();
    const bool full = (uint32_t)(now - pc_last_full_service) >= PC_FULL_SERVICE_US;
    if (full || (uint32_t)(now - pc_last_device_service) >= PC_RATE_WINDOW_US) {
        /* (the poll also sets the speed of the USB modem: a use of COM1 is
         * input too) */
        const bool often = netdrv_active || (uint32_t)(now - pc_last_input) < 1000000u;
        const uint32_t every = often ? PC_POLL_US : 2u * PC_POLL_US;
        pc_service_impl(pc, full, full && (uint32_t)(now - pc_last_poll) >= every);
    }
#else
    pc_service_impl(pc, true, true);
#endif
}

void __not_in_flash_func(pc_service)(PC *pc)
{
    pc_service_impl(pc, true, true);
}

/* For what waits or asks in native code without a burst of the guest: the
 * devices live as they would between bursts, see pc_step_impl(). */
void pc_service_waiting(PC *pc)
{
    if ((uint32_t)(get_uticks() - pc_last_device_service) >= 1000u)
        pc_service_due(pc);
}

/* Nonzero while native ELF or EZ application code runs (fdos/task.c). */
extern volatile unsigned char arm_native_app_depth;

/*
 * The SB16 producer (8237 reads into the output timeline) normally runs from
 * pc_service and on DMA/DSP port writes. The timeline holds SB16_TL_DELAY
 * (16 ms) of output. An x86 guest services far more often; a native
 * application services only when it yields, e.g. Duke Nukem 3D once per frame
 * (30..100 ms), and the rest of each frame's samples were lost (stutter).
 * The DMA of a real card does not wait for the CPU either.
 *
 * Core0 periodic IRQ: while a native application runs and pc_service has
 * been idle for PC_AUDIO_PUMP_US, advance the SB16 DMA channel, at most once
 * per PC_AUDIO_PUMP_US. Never while the foreground is inside 8237/SB16 code
 * (pc_dev_busy). The 8237 position the guest reads stays paced by time as
 * before; only the output no longer depends on the yield rate. The SB16
 * IRQ raised from here is the same kind of event as the PIT IRQ raised from
 * the TSR0 tick.
 */
#define PC_AUDIO_PUMP_US 1000u
static uint32_t pc_audio_pump_us;

void __not_in_flash_func(pc_audio_pump)(PC *pc)
{
    if (!pc || !pc->sb16_enabled || pc_dev_busy ||
        !arm_native_app_depth)
        return;
    const uint32_t now = get_uticks();
    if ((uint32_t)(now - pc_last_device_service) < PC_AUDIO_PUMP_US ||
        (uint32_t)(now - pc_audio_pump_us) < PC_AUDIO_PUMP_US)
        return;
    pc_audio_pump_us = now;
    sb16_pump(pc->sb16);
}

static void __not_in_flash_func(pc_step_impl)(PC *pc, size_t max_ops, bool continuation)
{
    PROF_T(t_total);
    (void)continuation;  /* writes, not entry provenance, determine cache validity */
    /*
     * Порядок слайса: сначала CPU-burst, затем обслуживание устройств.
     *
     * Вложенные нативные вызовы гостевого кода (bios_intcall(): CON-вывод
     * посимвольно, INT 16h-опросы) крутят pc_step() до native_done;
     * типичный вложенный обработчик - считанные инструкции (native BIOS
     * escape-stub возвращает в нативный код сразу). Завершившийся установкой
     * native_done burst выходит, НЕ заходя в платформенную преамбулу
     * (USB-poll, DMA, FDC, редрав) - иначе она исполнялась бы на каждый
     * символ вывода (двухпорядковый регресс скорости нативного CON
     * против гостевого DOS).
     *
     * Ранний выход рейт-лимитирован (~1 мс): во время долгих НАТИВНЫХ
     * фаз (kernel-init, обвязка DOS) внешний цикл стоит, и устройства
     * живут только на вложенных pc_step()'ах - безусловный пропуск
     * преамбулы замораживал бы PIT-тик (0x46C) и опрос клавиатуры
     * (keycheck() конфига ждал бы вечно и клавишу, и таймаут). Раз в
     * миллисекунду преамбула проходит даже под штормом коротких
     * вложенных вызовов. Выход - только по ПЕРЕХОДУ native_done внутри
     * данного burst'а: залипший флаг внешнего потока не морит устройства.
     *
     * Задержка доставки поднятых устройствами IRQ - один слайс, как и
     * была (сдвиг фазы); редрав после burst'а показывает свежий vram.
     * Отложенный INT 15h/AH=83h завершается в девайс-блоке - тем же
     * миллисекундным гарантированным тактом.
     */
    bool was_native_done = pc->cpu->native_done;
    const int limit = config_get_mips_limit();
    if (pc->paused || limit < 0)
        pc_rate_limit = 0;
    if (!pc->paused) {
        if (max_ops > PC_STEP_OPS) max_ops = PC_STEP_OPS;
        if (limit > 0) {
            pc_rate_update(pc, limit);
            /* Accumulate a complete short slice rather than dispatching
             * one guest instruction every few microseconds. */
            const size_t slice = (size_t)limit * PC_RATE_WINDOW_US / 1000u;
            if (max_ops > (slice ? slice : 1u)) max_ops = slice ? slice : 1u;
            if (pc_rate_credit < (int64_t)max_ops * 1000) {
                /* Do not sleep in a nested BIOS callback. Keep devices alive
                 * and let the caller retry when more credit has accrued. */
#if XLAT
                pc_service_due(pc);
#else
                if ((uint32_t)(get_uticks() - pc_last_device_service) >= PC_RATE_WINDOW_US)
                    pc_service_impl(pc, true, true);
#endif
                return;
            }
        }
        PROF_T(t_cpu);
        cpu_step(pc->cpu, max_ops);
        PROF_ADD(t_cpu, cpu);
        if (limit > 0) {
            pc_rate_update(pc, limit);
            /* Tiny throttled bursts must not run the device tail on every
             * instruction. Device time continues even while CPU waits. */
#if !XLAT
            if ((uint32_t)(get_uticks() - pc_last_device_service) < PC_RATE_WINDOW_US)
                return;
#endif
        }
#if !XLAT
        if (pc->cpu->native_done && !was_native_done &&
            (uint32_t)(get_uticks() - pc_last_device_service) < 1000u)
            return;
#endif
    }
#if XLAT
    (void)was_native_done;
    if (pc->paused)
        pc_service_impl(pc, true, true);
    else
        pc_service_due(pc);
#else
    pc_service_impl(pc, true, true);
#endif

#if SUBSYS_PROFILE
    PROF_ADD(t_total, total);
    if (++g_prof.steps >= PROF_REPORT_STEPS)
        prof_report();
#endif

#if 0
    /* Dump profile every ~10M inАions */
    static uint32_t prof_dump_counter = 0;
    prof_dump_counter += 4096;
    if (prof_dump_counter >= 10000000) {
        i386_profile_dump();
        i386_profile_reset();
        prof_dump_counter = 0;
    }
#endif
}

void __not_in_flash_func(pc_step)(PC *pc, size_t max_ops)
{
    pc_step_impl(pc, max_ops, false);
}

void __not_in_flash_func(pc_step_guest)(PC *pc, size_t max_ops, bool continuation)
{
    pc_step_impl(pc, max_ops, continuation);
}

static void raise_irq(void *o, PicState2 *s)
{
	cpu_raise_irq(o);
}

static int read_irq(void *o)
{
	PicState2 *s = o;
	return i8259_read_irq(s);
}

static void set_irq(void *o, int irq, int level)
{
	PicState2 *s = o;
	return i8259_set_irq(s, irq, level);
}

static void withdraw_irq(void *o, int irq)
{
	i8259_withdraw_irq(o, irq);
}

static void set_pci_vga_bar(void *opaque, int bar_num, uint32_t addr, bool enabled)
{
	PC *pc = opaque;
	if (enabled)
		pc->pci_vga_ram_addr = addr;
	else
		pc->pci_vga_ram_addr = -1;
#ifdef USEKVM
	if (enabled)
		cpukvm_register_mem(pc->cpu, 2, addr, pc->vga_mem_size,
				    pc->vga_mem);
	else
		cpukvm_register_mem(pc->cpu, 2, addr, 0,
				    NULL);
#endif
}

u8 __not_in_flash_func(iomem_read8)(void *iomem, uword addr)
{
	PC *pc = iomem;
	uword vga_addr2 = pc->pci_vga_ram_addr;
	if (addr >= vga_addr2) {
		addr -= vga_addr2;
		if (addr < pc->vga_mem_size)
			return pc->vga_mem[addr];
		else
			return 0;
	}
	return vga_mem_read(pc->vga, addr - 0xa0000);
}

void __not_in_flash_func(iomem_write8)(void *iomem, uword addr, u8 val)
{
	PC *pc = iomem;
	uword vga_addr2 = pc->pci_vga_ram_addr;
	if (addr >= vga_addr2) {
		addr -= vga_addr2;
		if (addr < pc->vga_mem_size)
			pc->vga_mem[addr] = val;
		return;
	}
	vga_mem_write(pc->vga, addr - 0xa0000, val);
}

u16 __not_in_flash_func(iomem_read16)(void *iomem, uword addr)
{
#ifdef MURM_EXT_HOST
    PC *pc = iomem;
    uint8_t b[2];
    if (addr >= 0xa0000u && addr <= 0xc0000u - sizeof b &&
        ext_host_vga_read_bytes(pc->vga, addr - 0xa0000u, b, sizeof b))
        return (u16)b[0] | ((u16)b[1] << 8);
#endif
	u16 lo = iomem_read8(iomem, addr);
	return lo | ((u16) iomem_read8(iomem, addr + 1) << 8);
}

void __not_in_flash_func(iomem_write16)(void *iomem, uword addr, u16 val)
{
	PC *pc = iomem;
	// fast path for vga ram
	uword vga_addr2 = pc->pci_vga_ram_addr;
	if (addr >= vga_addr2) {
		addr -= vga_addr2;
		if (addr + 1 < pc->vga_mem_size)
			*(uint16_t *)&(pc->vga_mem[addr]) = val;
		return;
	}
	vga_mem_write16(pc->vga, addr - 0xa0000, val);
}

u32 __not_in_flash_func(iomem_read32)(void *iomem, uword addr)
{
#ifdef MURM_EXT_HOST
    PC *pc = iomem;
    uint8_t b[4];
    if (addr >= 0xa0000u && addr <= 0xc0000u - sizeof b &&
        ext_host_vga_read_bytes(pc->vga, addr - 0xa0000u, b, sizeof b))
        return (u32)b[0] | ((u32)b[1] << 8) | ((u32)b[2] << 16) | ((u32)b[3] << 24);
#endif
	u32 lo = iomem_read16(iomem, addr);
	return lo | ((u32) iomem_read16(iomem, addr + 2) << 16);
}

void __not_in_flash_func(iomem_write32)(void *iomem, uword addr, u32 val)
{
	PC *pc = iomem;
	// fast path for vga ram
	uword vga_addr2 = pc->pci_vga_ram_addr;
	if (addr >= vga_addr2) {
		uword vga_addr2 = pc->pci_vga_ram_addr;
		addr -= vga_addr2;
		if (addr + 3 < pc->vga_mem_size)
			*(uint32_t *)&(pc->vga_mem[addr]) = val;
		return;
	}
	vga_mem_write32(pc->vga, addr - 0xa0000, val);
}


// Новая версия принимает host-pointer напрямую
bool __not_in_flash_func(iomem_write_string_ptr)(void *iomem, uint32_t addr, const uint8_t *buf, int len)
{
    PC *pc = iomem;
    uint32_t vga_addr2 = pc->pci_vga_ram_addr;
    if (addr >= vga_addr2) {
        addr -= vga_addr2;
        if (addr + len < pc->vga_mem_size) {
            dos_api_memcpy(pc->vga_mem + addr, buf, len);
            return true;
        }
        return false;
    }
    return vga_mem_write_string(pc->vga, addr - 0xa0000, (uint8_t*)buf, len);
}

// Старая версия теперь через новую
bool __not_in_flash_func(iomem_write_string)(void *iomem, uint32_t addr, uint32_t buf, int len)
{
#if !defined(NO_PAGING)
    if (unlikely(ega128_paging_active())) {
        while (len > 0) {
            uint32_t span;
            const uint8_t *p = ega128_page_ptr(buf, &span, false);
            int n = len < (int)span ? len : (int)span;
            if (!iomem_write_string_ptr(iomem, addr, p, n)) return false;
            addr += n; buf += n; len -= n;
        }
        return true;
    }
#endif
    return iomem_write_string_ptr(iomem, addr, PC_RAM + buf, len);
}

uint32_t __not_in_flash_func(pc_guest_video_write)(uint32_t src, const uint8_t *data, uint32_t dst, uint32_t len)
{
    if (src >= phys_mem_size || len > phys_mem_size - src ||
        (src < 0xc0000u && src + len > 0xa0000u))
        return 0;

    PC *pc = g_pc;
    if (dst >= pc->pci_vga_ram_addr || len > pc->pci_vga_ram_addr - dst)
        return 0;
#ifdef MURM_EXT_HOST
    if (!vga_host_chain4_span(pc->vga, dst - 0xa0000u, len))
        return 0;
#else
    uint8_t *vram = vga_chain4_write_span(pc->vga, dst - 0xa0000u, len);
#ifdef VGA_VBE101_BANDED
    if (!vram)
        vram = vga_vbe101_write_span(pc->vga, dst - 0xa0000u, &len);
#endif
    if (!vram)
        return 0;
#endif

    if (!data) {
        uint32_t span;
        data = guest_span_ptr_read(src, &span);
        if (span < len)
            len = span & ~3u;
        if (!len)
            return 0;
    }

#ifdef MURM_EXT_HOST
    if (!ext_host_vga_write_string(pc->vga, dst - 0xa0000u, (uint8_t *)data, len))
        return 0;
#else
#ifndef NO_PAGING
    if (xrip_guest_video_copy && ega128_paging_active())
        xrip_guest_video_copy(vram, data, len);
    else
#endif
        dos_api_memcpy(vram, data, len);
#endif
#if CODE_PROFILE
    cp_vga_w += len / 4u;
#endif
    return len;
}
uint32_t __not_in_flash_func(pc_guest_video_copy)(uint32_t src, uint32_t dst, uint32_t len)
{
    return pc_guest_video_write(src, NULL, dst, len);
}

static void pc_reset_request(void *p)
{
	PC *pc = p;
	pc->reset_request = 1;
}

extern uint8_t gfx_buffer[];

static CMOS *_pc_cmos_for_floppy = NULL;
static void cmos_floppy_update(uint8_t ta, uint8_t tb) {
    cmos_set_floppy_types(_pc_cmos_for_floppy, ta, tb);
    /* Здесь раньше безусловно писалось 0x41 и затирался equipment byte,
     * который pc_new() собирает правильно (floppy | kbd | display | FPU |
     * число FDD).  В POST-дампе это видно как CMOS 14=41 вместо 4D.
     * Трогаем только биты 7-6 (кол-во FDD) и бит 0 (наличие FDD). */
    {
        CMOS *c = _pc_cmos_for_floppy;
        uint8_t eq  = cmos_get(c, 0x14);
        uint8_t nfd = (ta ? 1 : 0) + (tb ? 1 : 0);
        eq &= (uint8_t)~0xC1;
        if (nfd)
            eq |= (uint8_t)(0x01 | ((nfd - 1) << 6));
        cmos_set(c, 0x14, eq);
    }
    cmos_update_checksum(_pc_cmos_for_floppy);
}

static PC *_pc_for_fdc = NULL;
static void fdc_mediachange_notify(int drive) {
    if (_pc_for_fdc) {
        if (_pc_for_fdc->fdc)
            fdc_media_changed(_pc_for_fdc->fdc, drive);
        if (_pc_for_fdc->emulink.dataleft && _pc_for_fdc->emulink.args[0] == (uint32_t)drive)
            emulink_fail(_pc_for_fdc);
    }

    /* disk.c has a single media-change callback slot.  Once the hardware FDC
       callback replaces bios_13h_init()'s early callback, explicitly keep the
       BIOS change-line state in sync as well; FDOS C_MEDIACHK reaches it via
       INT 13h/AH=16h. */
    bios_13h_fdc_mediachange(drive);
}

/* CD-ROM media change callback: called by disk layer when a CD-ROM drive
 * is inserted (filename != NULL) or ejected (filename == NULL).
 *
 * drivenum = ata[] index (0..3), NOT the diskui selected_drive (0..4):
 *   ata[0] -> ide,  drive 0  (primary master)
 *   ata[1] -> ide,  drive 1  (primary slave)
 *   ata[2] -> ide2, drive 0  (secondary master)  <- DRIVE_CDROM_E via diskui
 *   ata[3] -> ide2, drive 1  (secondary slave)
 */
static PC *_pc_for_cdrom = NULL;

int pc_ata_is_cd_device(int ata_slot)
{
    if (!_pc_for_cdrom || ata_slot < 0 || ata_slot >= 4)
        return 0;
    IDEIFState *ide = ata_slot < 2 ? _pc_for_cdrom->ide : _pc_for_cdrom->ide2;
    return ide_is_cd_drive(ide, ata_slot & 1);
}

static void cdrom_change_notify(int drivenum, const char *filename, int was_present) {
    if (!_pc_for_cdrom) return;
    IDEIFState *ide = drivenum < 2 ? _pc_for_cdrom->ide : _pc_for_cdrom->ide2;
    int ide_drive;
    switch (drivenum) {
        case 0: ide_drive = 0; break;
        case 1: ide_drive = 1; break;
        case 2: ide_drive = 0; break;
        case 3: ide_drive = 1; break;
        default: return;
    }
    FIL *f = filename ? ata_get_file(drivenum) : NULL;
    ide_change_cd(ide, ide_drive, f, was_present);
}

SB16State *pc_get_sb16(PC *pc)
{
    return pc ? pc->sb16 : NULL;
}

PC *pc_new(SimpleFBDrawFunc *redraw, void (*poll)(void *), void *redraw_data,
	   u8 *fb, PCConfig *conf)
{
#if TRACE_PORTS
	f_open(&ports_log, "ports.log", FA_WRITE | FA_CREATE_ALWAYS);
#endif
	PC *pc = malloc(sizeof(PC));
	g_pc = pc;
	CPU_CB *cb = NULL;
#if !defined(NO_PAGING)
	if (!ega128_paging_active())
#endif
	for(int i = 0; i < (conf->mem_size >> 2); ++i)
	 PC_RAM32[i] = 0;
#ifdef BUILD_ESP32
	extern char *pcram;
	extern long pcram_len;
	pcram = mem + 0xa0000;
	pcram_len = 0xc0000 - 0xa0000;
#endif
	phys_mem_size = conf->mem_size;
	pc->cpu = cpu_new(3, &cb);
	pc->fpu_enabled = conf->fpu ? 1 : 0;
	if (conf->fpu)
		enable_fpu(pc->cpu);
	pc->bios = conf->bios;
	pc->cpu->bios = pc->bios;
	if (!pc->bios) {
		cpu_install_bios_handlers(pc->cpu);
	}
	pc->vga_bios = conf->vga_bios;
	pc->cpu->native_done = false;
	pc->enable_serial = conf->enable_serial;
#if !defined(_WIN32) && !defined(__wasm__)
	if (pc->enable_serial)
		CaptureKeyboardInput();
#endif
	pc->full_update = 0;

	pc->pic = i8259_init(raise_irq, pc->cpu);
	cb->pic = pc->pic;
	cb->pic_read_irq = read_irq;

	pc->pit = i8254_init(0, pc->pic, set_irq);
	i8254_set_irq_withdraw(pc->pit, withdraw_irq);
	pc->serial = u8250_init(4, pc->pic, set_irq);
	pc->cmos = cmos_init(conf->mem_size, 8, pc->pic, set_irq);
	_pc_cmos_for_floppy = pc->cmos;

	/* Set up INT 13h disk handler (real mode - DOS) */
	disk_set_cpu(pc->cpu);
	disk_set_cmos_callback(cmos_floppy_update);
	bios_13h_init();


	/* Set up IDE emulation (protected mode - Win95) */
	pc->ide  = ide_allocate(14, pc->pic, set_irq);
	pc->ide2 = ide_allocate(15, pc->pic, set_irq);

	/* Register CD-ROM callback BEFORE insertdisk so the callback fires
	 * correctly when insertdisk opens a configured CD image below. */
	_pc_for_cdrom = pc;
	disk_set_cdrom_change_callback(cdrom_change_notify);

	/* An absent ATA entry is an empty slot (no device).  A cdX= entry
	 * with an empty value creates an ATAPI device without media. */
	for (int i = 0; i < 4; i++) {
		if (!conf->ata[i] || conf->ata[i][0] == 0) {
			if (conf->iscd[i]) {
				IDEIFState *ide = i < 2 ? pc->ide : pc->ide2;
				ide_attach_cd(ide, i & 1);
				disk_set_cdrom(i, 1);
			}
			continue;
		}
		/* Repair cdX= entries written for HDD .img/.bin by older builds. */
		if (conf->iscd[i] && !disk_image_is_cd(conf->ata[i]))
			conf->iscd[i] = 0;
		if (conf->iscd[i]) {
			/* Attach ATAPI slot first, then open the image */
			if (i < 2)
				ide_attach_cd(pc->ide, i);
			else
				ide_attach_cd(pc->ide2, i - 2);
			insertdisk(i, false, true, conf->ata[i]);
		} else {
			/* HDD: insertdisk opens the file, then attach */
			insertdisk(i, false, false, conf->ata[i]);
			FIL *fil = ata_get_file(i);
			if (fil)
				ide_attach_ata(i < 2 ? pc->ide : pc->ide2,
				               i < 2 ? i : i - 2,
				               fil,
				               ata_get_cyls(i),
				               ata_get_heads(i),
				               ata_get_sects(i));
		}
	}

	disk_set_raw_sd_hdd(conf->raw_sd_hdd);
	ide_fill_cmos(pc->ide, pc->cmos, cmos_set);

	/* CMOS 0x10 — типы FDD (4 = 1.44M 3.5"): A: в старшем полубайте */
	cmos_set(pc->cmos, 0x10, (uint8_t)((fdds_types() & 0x0F) << 4 | fdds_types() >> 4));

	/* CMOS 0x14 — equipment byte:
	 *   bit 0     : floppy installed
	 *   bit 1     : math coprocessor
	 *   bit 2     : keyboard present
	 *   bit 3     : display enabled
	 *   bits 5-4  : 00 = EGA/VGA, 10 = 80x25 color, 11 = monochrome
	 *   bits 7-6  : (число FDD - 1)
	 */
	uint8_t nfd = 2;                        /* эмулируем два дисковода */
	uint8_t eq  = 0x01 | 0x04 | 0x08;
	if (conf->fpu) eq |= 0x02;
	if (video_profile_is_hercules()) eq |= 0x30;
	if (video_profile_is_tga()) eq |= 0x20;
	eq |= (uint8_t)((nfd - 1) << 6);
	cmos_set(pc->cmos, 0x14, eq);

	cmos_update_checksum(pc->cmos);         /* обязательно, после ide_fill_cmos */

	int piix3_devfn;
	pc->i440fx = i440fx_init(&pc->pcibus, &piix3_devfn);
	pc->pci_ide = piix3_ide_init(pc->pcibus, piix3_devfn + 1);

	cb->io = pc;
	cb->io_read8 = pc_io_read;
	cb->io_write8 = pc_io_write;
	cb->io_read16 = pc_io_read16;
	cb->io_write16 = pc_io_write16;
	cb->io_read32 = pc_io_read32;
	cb->io_write32 = pc_io_write32;
	cb->io_read_string = pc_io_read_string;
	cb->io_write_string = pc_io_write_string;

	pc->boot_start_time = 0;

	/* The paging firmware owns one 256 KiB GFX arena.  The selected
	 * adapter determines how much of its prefix is visible as VRAM. */
#ifdef MURM_EXT_HOST
    pc->vga_mem_size = HOST_LOCAL_VIDEO_BYTES;
#else
	pc->vga_mem_size = (int)video_profile_vram_size();
#endif
	pc->vga_mem = gfx_buffer;
	memset(pc->vga_mem, 0, pc->vga_mem_size);
#ifdef MURM_EXT_HOST
    pc->vga = vga_init(pc->vga_mem, HOST_REMOTE_VRAM_BYTES,
                      fb, conf->width, conf->height);
#else
	pc->vga = vga_init(pc->vga_mem, (int)video_profile_vram_size(),
			   fb, conf->width, conf->height);
#endif
	vga_set_force_8dm(pc->vga, conf->vga_force_8dm);
	pc->pci_vga = vga_pci_init(pc->vga, pc->pcibus, pc, set_pci_vga_bar);
	pc->pci_vga_ram_addr = -1;
	disk_set_vga(pc->vga);

	/* Attach floppy disks using INT 13h disk handler */
	const char **fdd = conf->fdd;
	for (int i = 0; i < 2; i++) {
		if (!fdd[i] || fdd[i][0] == 0)
			continue;
		/* Floppy drives use drivenum 0 and 1 */
		insertdisk(i, true, false, fdd[i]);
	}

	cb->iomem = pc;

	pc->redraw = redraw;
	pc->redraw_data = redraw_data;
	pc->poll = poll;

	pc->i8042 = i8042_init(&(pc->kbd), &(pc->mouse),
			       1, 12, pc->pic, set_irq,
			       pc, pc_reset_request);
	i8042_set_cpu(pc->cpu);
	pc->adlib = adlib_new();
	/* NE2000 networking removed */
	pc->isa_dma = i8257_new(0x00, 0x80, 0x480, 0);
	pc->isa_hdma = i8257_new(0xc0, 0x88, 0x488, 1);
	/* Emulink FDD – virtual floppy on ports 0xF1F0/0xF1F4 (required by BIOS) */
	memset(&pc->emulink, 0, sizeof(pc->emulink));
	pc->emulink.cmd = -1;

	/* FDC (Intel 8272A/82077AA) – port I/O 0x3F0-0x3F7, DMA ch2, IRQ 6.
	 * Created after isa_dma/pic, and floppy images already inserted above,
	 * so fdc_media_changed fires correctly on subsequent insert/eject. */
	pc->fdc = fdc_new(pc->pic, pc->isa_dma);
	_pc_for_fdc = pc;
	disk_set_fdc_mediachange_callback(fdc_mediachange_notify);
	pc->sb16 = sb16_new(0x220, 5,
			    pc->isa_dma, pc->isa_hdma,
			    pc->pic, set_irq);
    csm_init(pc->isa_dma, pc->pic);
	pc->pcspk = pcspk_init(pc->pit);
	sn76489_reset();

	// Audio/mouse enable flags default to enabled
	// These can be disabled via config_set_* functions at runtime
	pc->adlib_enabled = 1;
	pc->sb16_enabled = 1;
	pc->pcspk_enabled = 1;
	pc->tandy_enabled = 0;
	pc->covox_enabled = 1;
	pc->mpu401_enabled = 1;
	pc->covox_sample  = 128;
	csm_psg_reset();
	pc->dss_enabled = 0;
	pc->mouse_enabled = 1;

	/* LPT: защёлки data/control. control=0x04 (nInit=1) — то же значение,
	 * которое раньше жёстко возвращалось из порта 0x37A. */
	pc->lpt_data[0] = pc->lpt_data[1] = 0xFF;
	pc->lpt_ctrl[0] = pc->lpt_ctrl[1] = 0x04;

	pc->port92 = 0x2;
	pc->shutdown_state = 0;
	pc->reset_request = 0;
	return pc;
}

static void rom_puts(uint32_t addr, const char *s) {
    while (*s) pstore8(addr++, (uint8_t)*s++);
    pstore8(addr, 0x00);
}

/* "Jul 12 2026" (__DATE__) -> "07/12/26" */
static void rom_bios_date(uint32_t addr) {
    static const char mon[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    const char *d = __DATE__;               /* "Mmm dd yyyy" */
    int m = 0;
    for (int i = 0; i < 12; ++i)
        if (!strncmp(d, mon + i * 3, 3)) { m = i + 1; break; }
    char buf[9];
    buf[0] = '0' + m / 10;  buf[1] = '0' + m % 10;  buf[2] = '/';
    buf[3] = (d[4] == ' ') ? '0' : d[4];
    buf[4] = d[5];          buf[5] = '/';
    buf[6] = d[9];          buf[7] = d[10]; buf[8] = 0;
    for (int i = 0; i < 8; ++i) pstore8(addr + i, (uint8_t)buf[i]);
}

// IRET is saved on 0xFFF06
static void point2iret(u32 intno) {
	pstore16(intno*4, 0x0006);
	pstore16(intno*4 + 2, 0xFFF0);
}
static void point2zero(u32 intno) {
	pstore16(intno*4, 0);
	pstore16(intno*4 + 2, 0);
}

static void install_dpte(int idx, uint32_t addr)
{
    bios_hdd_info_t info;
    if (!bios_hdd_get_info((uint8_t)idx, &info) || info.ata_slot < 0) {
        for (int i = 0; i < 16; i++)
            pstore8(addr + i, 0x00);
        return;
    }
	// Primary IDE: 0x1F0, Secondary: 0x170
    int8_t slot = info.ata_slot;
    uint16_t iobase  = (slot < 2) ? 0x01F0 : 0x0170;
    uint16_t ctlbase = (slot < 2) ? 0x03F6 : 0x0376;
//    uint8_t  devhead = (slot & 1) ? 0xB0 : 0xA0; // slave/master
	uint8_t  devhead = (slot & 1) ? 0xF0 : 0xE0; // With LBA

    uint8_t buf[16] = {0};
    buf[0]  = (uint8_t)(iobase & 0xFF);
    buf[1]  = (uint8_t)(iobase >> 8);
    buf[2]  = (uint8_t)(ctlbase & 0xFF);
    buf[3]  = (uint8_t)(ctlbase >> 8);
    buf[4]  = devhead;
    buf[5]  = 0x00;   // host bus/interface type: ISA-compatible ATA
    buf[6]  = 0x00;   // flags: no CHS translation/DMA assumptions
    buf[7]  = 0x02;   // PIO mode 2
    buf[8]  = 0x00;   // DMA mode: none
    buf[9]  = 0x0B;   // PIO cycle timing, conservative default
    buf[10] = 0x00;
    buf[11] = 0x00;   // DMA channel
    buf[12] = 0x00;
    buf[13] = 0x00;
    buf[14] = 0x00;
    buf[15] = 0x00;   // checksum placeholder

    // checksum: сумма байт 0..14, результат = (-sum) & 0xFF
    uint8_t sum = 0;
    for (int i = 0; i < 15; i++) sum += buf[i];
    buf[15] = (uint8_t)((-sum) & 0xFF);

    for (int i = 0; i < 16; i++)
        pstore8(addr + i, buf[i]);
}

static void install_hdd_dpt(PC *pc, int idx, uint32_t addr)
{
    // Вектор INT 41h = 0x104, INT 46h = 0x118
    uint32_t vec = (idx == 0) ? 0x41 * 4 : 0x46 * 4;
    bios_hdd_info_t info;

    if (!bios_hdd_get_info((uint8_t)idx, &info)) {
        // Нет диска — вектор указывает на нули, не на fake BIOS
        // Просто обнулить таблицу и поставить вектор
        for (int i = 0; i < 16; i++)
            pstore8(addr + i, 0x00);
        pstore16(vec, 0x0000);
        pstore16(vec + 2, 0x0000);
        return;
	} else {
        uint16_t cyls  = info.cyls;
        uint16_t heads = info.heads;
        uint16_t sects = info.sects;

        // Fixed Disk Parameter Table, 16 bytes (INT 41h/46h format)
        pstore16(addr + 0x00, cyls);          /* max cylinders */
        pstore8 (addr + 0x02, (uint8_t)heads);/* max heads */
        pstore8 (addr + 0x03, 0x00);          /* reserved (XT: starting reduced write current cyl low) */
        pstore8 (addr + 0x04, 0x00);          /* reserved (XT: starting reduced write current cyl high) */

		pstore16(addr + 0x05, 0xFFFF);                    /* write precomp: disabled */
		pstore8 (addr + 0x07, 0x0B);                      /* max ECC burst length */
		pstore8 (addr + 0x08, heads > 8 ? 0x08 : 0x00);  /* drive control */
        pstore8 (addr + 0x09, 0x00);          /* reserved */
        pstore8 (addr + 0x0A, 0x00);          /* reserved */
        pstore8 (addr + 0x0B, 0x00);          /* reserved */
		pstore16(addr + 0x0C, cyls ? (cyls - 1) : 0);     /* landing zone */
        pstore8 (addr + 0x0E, (uint8_t)sects);/* sectors per track */
        pstore8 (addr + 0x0F, 0x00);          /* reserved */
    }

    // Вектор → таблица (в любом случае, даже если нули)
    pstore16(vec,     (uint16_t)(addr - 0xF0000)); /* offset */
    pstore16(vec + 2, 0xF000);                     /* segment */	
}

static int bios_post_beep_pending;
static bool bios_cold_post_pending = true;

void pc_set_cold_post_pending(bool cold)
{
    bios_cold_post_pending = cold;
}

static void bios_post_table_rule(PC *pc, uint8_t left, uint8_t middle, uint8_t right)
{
    static char line[81];

    line[0] = (char)left;
    memset(line + 1, 0xC4, 38);
    line[39] = (char)middle;
    memset(line + 40, 0xC4, 39);
    line[79] = (char)right;
    line[80] = 0;
    bios_puts(pc->cpu, line);
}

static void bios_post_table_row(PC *pc, const char *left, const char *right)
{
    static char line[81];
    size_t n;

    memset(line, ' ', 80);
    line[0] = (char)0xB3;
    line[39] = (char)0xB3;
    line[79] = (char)0xB3;

    n = strlen(left);
    if (n > 36) n = 36;
    memcpy(line + 2, left, n);

    n = strlen(right);
    if (n > 37) n = 37;
    memcpy(line + 41, right, n);

    line[80] = 0;
    bios_puts(pc->cpu, line);
}

static const char *bios_post_fdd_type(uint8_t drive)
{
    switch ((fdds_types() >> (drive ? 4 : 0)) & 0x0F) {
    case 1: return "360 KB 5.25";
    case 2: return "1.2 MB 5.25";
    case 3: return "720 KB 3.5";
    case 4: return "1.44 MB 3.5";
    case 5: return "2.88 MB 3.5";
    default: return "none";
    }
}

static void bios_post_hdd_text(char *dst, size_t dst_size, uint8_t bios_index)
{
    bios_hdd_info_t info;

    if (!bios_hdd_get_info(bios_index, &info)) {
        dst[0] = 0;
        return;
    }

    unsigned long mib = (unsigned long)(info.total_sectors >> 11);
    if (info.raw_sd) {
        snprintf(dst, dst_size, "HDD %02Xh  : RAW-SD %lu MB",
                 0x80u + bios_index, mib);
    } else if (info.raw_usb) {
        snprintf(dst, dst_size, "HDD %02Xh  : USB-MSC %lu MB",
                 0x80u + bios_index, mib);
    } else {
        unsigned controller = (unsigned)info.ata_slot >> 1;
        unsigned device = (unsigned)info.ata_slot & 1u;
        snprintf(dst, dst_size, "HDD %02Xh  : ATA%u-%u %lu MB",
                 0x80u + bios_index, controller, device, mib);
    }
}

static void bios_post_components(PC *pc, size_t psram_size)
{
    char left[40], right[40];
    char serial[40], parallel[40];
    char hdd[6][40];

	int limit = config_get_mips_limit();
	if (limit <= 0) {
#if XLAT
    	snprintf(left, sizeof(left), "CPU      : 80386 + ARM T2 JIT");
#else
    	snprintf(left, sizeof(left), "CPU      : 80386");
#endif
	} else {
    	snprintf(left, sizeof(left), "CPU      : 80386 @ %d.%03d MIPS", limit / 1000, limit % 1000);
	}
    snprintf(right, sizeof(right), "FPU      : %s",  pc->fpu_enabled ? "80387" : "not installed");

    bios_post_table_rule(pc, 0xDA, 0xC2, 0xBF);
    bios_post_table_row(pc, left, right);

#if defined(MURM_EXT_HOST)
    const char *video_output = "EXT";
#elif defined(M2P2_HSTX_AUDIO)
    const char *video_output = "HSTX";
#else
    const char *video_output = SELECT_VGA ? "VGA" : "HDMI";
#endif
    snprintf(left, sizeof(left), "Video    : %s [%s]", video_profile_name(), video_output);
#if !defined(NO_PAGING)
    if (ega128_paging_active())
        snprintf(right, sizeof(right), "%s", ega128_paging_post_label());
    else
#endif
        snprintf(right, sizeof(right), "PSRAM    : %u MB QSPI", (unsigned)(psram_size >> 20));
    bios_post_table_row(pc, left, right);
#if EMULATE_LTEMS
    if (phys_mem_size >= (4u << 20)) {
    	snprintf(left, sizeof(left), "PC RAM   : %lu KB / 2048 KB EMS",
        	     (unsigned long)((phys_mem_size - 2048) >> 10));
	} else {
		snprintf(left, sizeof(left), "PC RAM   : %lu KB",
				(unsigned long)(phys_mem_size >> 10));
	}
#else
    snprintf(left, sizeof(left), "PC RAM   : %lu KB",
             (unsigned long)(phys_mem_size >> 10));
#endif
    snprintf(right, sizeof(right), "Mouse    : %s",
             pc->mouse_enabled ? "PS/2" : "not installed");
    bios_post_table_row(pc, left, right);

    boot_watch_step(BOOT_CARD);
    sdcard_measure();
    boot_watch_step(BOOT_POST);
    if (sdcard_speed.mhz) {
        snprintf(left, sizeof(left), "SD card  : %u MHz, %u us a sector", sdcard_speed.mhz, sdcard_speed.us);
        bios_post_table_row(pc, left, "");
    }

    bios_post_table_rule(pc, 0xC3, 0xC5, 0xB4);

    snprintf(serial, sizeof(serial), "Serial   : %s",
             pc->enable_serial ? "03F8h" : "none");
    if (pc->dss_enabled && pc->covox_enabled != COVOX_DISABLED)
        snprintf(parallel, sizeof(parallel), "Parallel : 0378h 0278h");
    else if (pc->dss_enabled)
        snprintf(parallel, sizeof(parallel), "Parallel : 0378h");
    else if (pc->covox_enabled != COVOX_DISABLED)
        snprintf(parallel, sizeof(parallel), "Parallel : 0278h");
    else
        snprintf(parallel, sizeof(parallel), "Parallel : none");

    snprintf(left, sizeof(left), "FDD A    : %s", bios_post_fdd_type(0));
    bios_post_table_row(pc, left, serial);
    snprintf(left, sizeof(left), "FDD B    : %s", bios_post_fdd_type(1));
    bios_post_table_row(pc, left, parallel);

    for (uint8_t i = 0; i < 6; ++i)
        bios_post_hdd_text(hdd[i], sizeof(hdd[i]), i);

    if (!hdd[0][0]) {
        strcpy(left, "HDD      : none");
        bios_post_table_row(pc, left, right);
    } else {
        for (uint8_t i = 0; i < 6; i += 2) {
            if (!hdd[i][0] && !hdd[i + 1][0])
                break;
            bios_post_table_row(pc, hdd[i], hdd[i + 1]);
        }
    }

    bios_post_table_rule(pc, 0xC0, 0xC1, 0xD9);
}

void pc_play_pending_post_beep(PC *pc)
{
    int result = bios_post_beep_pending;
    if (!result || !pc || !pc->pcspk || !pc->pcspk_enabled)
        return;

    bios_post_beep_pending = 0;

    unsigned hz = result > 0 ? 1000u : 300u;
    unsigned ms = result > 0 ? 100u : 500u;
    uint16_t divisor = (uint16_t)(PIT_FREQ / hz);
    if (divisor == 0)
        divisor = 1;

    uint8_t old61 = (uint8_t)pcspk_ioport_read(pc->pcspk);
    i8254_ioport_write(pc->pit, 0x43, 0xB6); /* ch2, lo/hi, mode 3 */
    i8254_ioport_write(pc->pit, 0x42, divisor & 0xFF);
    i8254_ioport_write(pc->pit, 0x42, divisor >> 8);
    pcspk_ioport_write(pc->pcspk, old61 | 0x03);

    /* Audio is now serviced by core1's 44.1-kHz repeating timer, so core0 may
     * sleep while PIT2 remains connected to the speaker. */
    usleep(ms * 1000u);
    pcspk_ioport_write(pc->pcspk, old61);
}

#if !defined(NO_PAGING)
static bool bios_post_paged_memory_test(PC *pc)
{
    const uint32_t total = EGA128_VIRTUAL_RAM_SIZE;
    const uint32_t progress_step = 256u << 10;

    bios_printf(pc->cpu, "RAM memory test: 00000000  %5lu / %5lu KB",
                0ul, (unsigned long)(total >> 10));

    for (uint32_t addr = 0; addr < total; addr += 4) {
        /* A0000h..BFFFFh is the VGA aperture.  C0000h..FFFFFh is backed
         * by pageable guest memory too (UMB plus native/external ROM data),
         * so it must be verified through the same pload/pstore path. */
        if (addr == 0x000A0000u)
            addr = 0x000C0000u;

        uint32_t old = pload32(addr);
        uint32_t pattern = addr ^ 0xA55AA55Au;

        pstore32(addr, pattern);
        if (pload32(addr) != pattern) {
            pstore32(addr, old);
            bios_printf(pc->cpu, "\rRAM memory test: FAILED at %08lX (%5lu KB)\n",
                        (unsigned long)addr, (unsigned long)(addr >> 10));
            return false;
        }
        pstore32(addr, old);

        uint32_t done = addr + 4;
        if ((done % progress_step) == 0 || done == total) {
            bios_printf(pc->cpu, "\rRAM memory test: %08lX  %5lu / %5lu KB",
                        (unsigned long)done, (unsigned long)(done >> 10),
                        (unsigned long)(total >> 10));
        }
    }

    bios_printf(pc->cpu, "  OK\n");
    return true;
}
#endif

static bool bios_post_psram_test(PC *pc, size_t psram_size)
{
    const size_t step = 256u << 10;
    bool ok = true;
    int size_mb = (int)(psram_size >> 20);
    int psram_freq = qmi_clock_mhz(1);

    if (config_get_psram_size_mb() == size_mb &&
        config_get_psram_test_freq() == psram_freq)
        return true;

    psram_prepare_nondestructive_test();

    bios_printf(pc->cpu, "PSRAM memory test: 00000000  %5lu / %5lu KB",
                0ul, (unsigned long)(psram_size >> 10));

    for (size_t off = 0; off < psram_size; off += step) {
        size_t len = psram_size - off;
        if (len > step)
            len = step;
        boot_watch_step(BOOT_RAM_TEST);
        if (!psram_test_nondestructive(off, len)) {
            ok = false;
            bios_printf(pc->cpu, "\rPSRAM memory test: FAILED at %08lX (%5lu KB)\n",
                        (unsigned long)off, (unsigned long)(off >> 10));
            break;
        }
        bios_printf(pc->cpu, "\rPSRAM memory test: %08lX  %5lu / %5lu KB",
                    (unsigned long)(off + len),
                    (unsigned long)((off + len) >> 10),
                    (unsigned long)(psram_size >> 10));
    }

    if (ok) {
        bios_printf(pc->cpu, "  OK\n");
        config_set_psram_test_cache(size_mb, psram_freq);
        (void)config_save_all();
    } else if (psram_freq > PSRAM_MAX_FREQ_MHZ) {
        /* The clock was found at the start, but it is too fast for some of
         * the words: the safe one from now on. (Not saved: no restart, or it
         * would never end.) */
        config_set_psram_max_freq(PSRAM_MAX_FREQ_MHZ);
        if (config_save_all()) {
            bios_printf(pc->cpu, "PSRAM: %d MHz is too fast, %d from now on. Restarting...\n",
                        psram_freq, PSRAM_MAX_FREQ_MHZ);
            sleep_ms(3000);
            watchdog_reboot(0, 0, 0);
            for (;;) tight_loop_contents();
        }
    }
    return ok;
}

void bios_post(PC *pc) {
    boot_watch_step(BOOT_POST);
// POST
    const uint16_t ebda_seg = 0x9FC0;                 /* 1 KiB EBDA at 9FC00 */
    const uint32_t ebda_phys = (uint32_t)ebda_seg << 4;
    const bool cold_post = bios_cold_post_pending;
    bios_cold_post_pending = false;
    reset_umb();

    /* Match the controller-visible keyboard state left by SeaBIOS POST. */
    i8042_bios_post_init(pc->i8042);

    /* Native-режим: в F000 никто ничего не грузил -> там мусор из PSRAM,
     * который SysInfo/CheckIt показывают как "Copyright notice".
     * Чистим сегмент целиком, дальше кладём нормальный ROM-identity. */
    for (uint32_t a = 0xF0000u; a < 0x100000u; ++a)
        pstore8(a, 0x00);

	uint32_t ext_ram = phys_mem_size <= (1024 << 10) ? 0 : (phys_mem_size - (1024 << 10)) >> 10;
	if (ext_ram > 0xFFFF)
		ext_ram = 0xFFFF;
	cmos_write(pc->cpu, 0x17, (uint8_t)(ext_ram & 0xFF)); // low byte extended memory KB
	cmos_write(pc->cpu, 0x18, (uint8_t)((ext_ram >> 8) & 0xFF)); // high byte
	/* 17h/18h are inside the standard CMOS checksum range 10h..2Dh. */
	cmos_update_checksum(pc->cmos);
// fast IRET cases:
	for (int i = 0; i < 256; ++i) { // initially all them just pointed to IRET
		point2iret(i);
	}
// init BDA
	for (uint32_t a = 0x400; a < 0x500; ++a)
		pstore8(a, 0);
	/* 40:72 is a BIOS compatibility result, not the input used to choose
	 * the POST path. Cold POST leaves it clear; every later soft/warm POST
	 * publishes the standard IBM warm-boot signature. */
	pstore16(0x472, cold_post ? 0x0000 : 0x1234);
// init EDBA
	for (uint32_t a = ebda_phys; a < ebda_phys + 1024; ++a)
        pstore8(a, 0);
    pstore8(ebda_phys + 0x00, 1);                    /* EBDA size, KiB */
// Zero-valued BDA fields are omitted below: the whole BDA was cleared above.
	/* BIOS Data Area, IBM PC/AT compatible minimum. */
	pstore16(0x400, pc->enable_serial ? 0x03F8 : 0x0000); /* COM1 base */
//	pstore16(0x402, 0x0000);                              /* COM2 base */
//	pstore16(0x404, 0x0000);                              /* COM3 base */
//	pstore16(0x406, 0x0000);                              /* COM4 base */
	/* LPT1 = 0x378 (Disney Sound Source / принтер), LPT2 = 0x278 (Covox) */
	uint8_t lpt_count = 0;
	if (pc->dss_enabled)
		pstore16(0x408 + 2 * lpt_count++, 0x0378);
	if (pc->covox_enabled)
		pstore16(0x408 + 2 * lpt_count++, 0x0278);
	for (unsigned i = 0; i < lpt_count; ++i)
		pstore8(0x478 + i, 0x14);   /* printer timeout, 20 тиков */
	pstore16(0x40E, ebda_seg);                            /* EBDA segment */

	uint16_t equipment = (uint16_t)(lpt_count & 3) << 14; /* биты 15-14 LPT */
	equipment |= 0x0001;                                  /* diskette subsystem present */
	if (pc->fpu_enabled)
		equipment |= 0x0002;                          /* math coprocessor installed */
	/* Биты 5-4 (initial video mode) = 10b (80x25 color). 00b ("адаптер с
	   собственным BIOS") ставит только системный POST - это же значение
	   лежит в CMOS 14h. Дальше init видео-BIOS переписывает биты по типу
	   монитора: SeaBIOS vgainit.c:141 set_equipment_flags(0x30, 0x20);
	   DOSBox для EGA/VGA тоже даёт 0x20 (bios.cpp, "Startup 80x25
	   color"). Программа видит уже 10b. Софт эпохи CGA проверяет
	   именно эти биты: Paratrooper
	   (int 11h / and al,30h / cmp al,20h / jz) при любом другом значении
	   печатает "does not work on the Monochrome Display Adapter" и
	   выходит. Раньше здесь стояло 00b как обход snow-checking в
	   Norton SI; с 10b SI (NU 6.0) перепроверен - работает нормально. */
	equipment |= video_profile_is_hercules() ? 0x0030 : 0x0020;   /* 11b = 80x25 mono */
	if (pc->enable_serial)
		equipment |= 0x0200;                              /* one serial port */
    if (pc->mouse_enabled)
        equipment |= 0x0004;                              /* pointing device */		
	equipment |= (1u << 6);                               /* two diskette drives, encoded count-1 */
	pstore16(0x410, equipment);

	/* SeaBIOS post.c: SET_BDA(mem_size_kb, ebda_seg / (1024/16)) - размер
	   conventional памяти ВЫВОДИТСЯ из адреса EBDA, а не берётся как 640.
	   При ebda_seg = 0x9FC0 это 639 КБ: иначе INT 12h отдаёт DOS тот КБ,
	   в котором лежит EBDA. */
	uint16_t ebda_kb = (uint16_t)(ebda_phys >> 10);      /* 0x9FC00 -> 639 */
	uint16_t conventional_kb = (uint16_t)(phys_mem_size >> 10);
	if (conventional_kb > ebda_kb)
		conventional_kb = ebda_kb;
	pstore16(0x413, conventional_kb);                    /* INT 12h value */

//	pstore8 (0x417, 0x00);                               /* keyboard flags */
//	pstore8 (0x418, 0x00);
	pstore16(0x41A, 0x001E);                             /* kbd buffer head */
	pstore16(0x41C, 0x001E);                             /* kbd buffer tail */

	/* Diskette BIOS work area.  INT 13h keeps the last FDD status here. */
//	pstore8 (0x43E, 0x00);                               /* diskette recalibration/status */
//	pstore8 (0x43F, 0x00);                               /* diskette motor status */
//	pstore8 (0x440, 0x00);                               /* diskette motor timeout */
//	pstore8 (0x441, 0x00);                               /* last diskette status */
//	for (uint32_t a = 0x442; a <= 0x448; ++a)
//		pstore8(a, 0x00);                                  /* FDC result/status bytes */
//	pstore8 (0x48B, 0x00);                               /* diskette media state 0/1 */
//	pstore8 (0x490, 0x00);                               /* diskette drive 0 media type */
//	pstore8 (0x491, 0x00);                               /* diskette drive 1 media type */
//	pstore8 (0x494, 0x00);                               /* diskette current track drive 0 */
//	pstore8 (0x495, 0x00);                               /* diskette current track drive 1 */

	pstore8 (0x449, 0x03);                               /* current video mode */
	pstore16(0x44A, 80);                                 /* columns */
	pstore16(0x44C, 0x1000);                             /* video page size (4096, IBM AT std for mode 3) */
//	pstore16(0x44E, 0x0000);                             /* active page offset */
//	for (uint32_t a = 0x450; a < 0x460; a += 2)
//		pstore16(a, 0x0000);                              /* cursor positions */
	pstore16(0x460, 0x0607);                             /* cursor shape */
//	pstore8 (0x462, 0x00);                               /* active page */
	pstore16(0x463, 0x03D4);                             /* color CRTC base */
	/* 40:65 - это video_msr (тень порта 3x8h), его проставит set-mode.
	   Значение video_ctl 0x60 пишется ниже по своему адресу 40:87. */
	pstore8 (0x465, 0x29);                               /* video_msr: mode 3 */
//	pstore8 (0x466, 0x00);                               /* CGA palette */

//	pstore8 (0x46B, 0x00);                               /* ctrl-break flag */
	/* D5. SeaBIOS clock_setup() засевает timer_counter текущим временем
	   RTC; без этого INT 1Ah/AH=00h до первого тика отдаёт 00:00, и DOS
	   стартует с полуночи. Множитель привязан к TICKS_PER_DAY (0x1800B0),
	   которым INT 08h делает rollover, поэтому результат гарантированно
	   меньше суток. От ticks_from_ms() SeaBIOS отличается не более чем на
	   4 тика (~0.2 c) из-за двойного округления вверх у эталона. */
	{
		uint8_t bh = cmos_read(pc->cpu, 0x04);
		uint8_t bm = cmos_read(pc->cpu, 0x02);
		uint8_t bs = cmos_read(pc->cpu, 0x00);
		uint32_t hh = ((bh >> 4) & 0x0F) * 10u + (bh & 0x0F);
		uint32_t mm = ((bm >> 4) & 0x0F) * 10u + (bm & 0x0F);
		uint32_t ss = ((bs >> 4) & 0x0F) * 10u + (bs & 0x0F);
		uint32_t secs = (hh * 60u + mm) * 60u + ss;
		if (secs >= 86400u) secs = 0;
		pstore32(0x46C, (uint32_t)(((uint64_t)secs * 0x1800B0u) / 86400u));
	}
	pstore8 (0x470, 0x00);                               /* midnight flag */
//	pstore8 (0x471, 0x00);                               /* break flag */
//	pstore16(0x472, 0x0000);                             /* reset flag */
//	pstore8 (0x474, 0x00);                               /* last HDD status */
	pstore8 (0x475, bios_hdd_count());                         /* fixed disk count */
	/* SeaBIOS block.c: drive_control_byte = 0xC0 | ((heads > 8) << 3). */
	{
		uint8_t ctrl = 0xC0;
        bios_hdd_info_t first_hdd;
        if (bios_hdd_get_info(0, &first_hdd) && first_hdd.heads > 8)
            ctrl |= 0x08;
		pstore8 (0x476, ctrl);                           /* HDD control byte */
	}
//	pstore8 (0x477, 0x00);                               /* HDD I/O port offset */
//	pstore8 (0x478, 0x00);                               /* LPT timeouts */
//	pstore8 (0x479, 0x00);
//	pstore8 (0x47A, 0x00);
	pstore8 (0x47C, 0x01);                               /* COM1 timeout */
//	pstore8 (0x47D, 0x00);
//	pstore8 (0x47E, 0x00);
//	pstore8 (0x47F, 0x00);
	pstore16(0x480, 0x001E);                             /* keyboard buffer start */
	pstore16(0x482, 0x003E);                             /* keyboard buffer end */
	pstore8 (0x484, 24);                                 /* rows minus one */
	pstore16(0x485, 16);                                 /* char height */
	pstore8 (0x487, video_profile_is_mcga() ? 0x00 :
	                    (video_profile_has_256k_vram() ? 0x60 : 0x20));
	pstore8 (0x488, 0xF9);                               /* video_switches */
	pstore8 (0x489, 0x51);                               /* modeset_ctl (SeaBIOS vgainit.c:144) */
	/* 40:8E = disk_interrupt_flag, 40:8F = floppy_harddisk_info.
	   0x77 (два дисковода) относится к 40:8F - SeaBIOS block.c:297. */
	pstore8 (0x48E, 0x00);                               /* disk_interrupt_flag */
	pstore8 (0x48F, 0x77);                               /* floppy_harddisk_info */
	if (video_profile_is_tga()) {
		/* No EGA BIOS either. The BIOS keeps the page register in 40:8A. */
		pstore16(0x485, 8);
		pstore8 (0x487, 0);
		pstore8 (0x488, 0);
		pstore8 (0x489, 0);
	}
	if (video_profile_is_hercules()) {
		/* No EGA BIOS: its bytes stay zero. */
		pstore8 (0x449, 0x07);
		pstore16(0x460, 0x0B0C);
		pstore16(0x463, 0x03B4);
		pstore8 (0x484, 0);
		pstore16(0x485, 0);
		pstore8 (0x487, 0);
		pstore8 (0x488, 0);
		pstore8 (0x489, 0);
	}
	pstore8(0x496, 0x10);   /* KF1: bit4 = enhanced (101/102-key) keyboard */
	pstore8(0x497, 0x00);   /* LED flags */

// init PIC (i8259) — IBM PC/AT sequence
	// Master PIC: base vector 0x08 (IRQ0→INT 08h … IRQ7→INT 0Fh)
	i8259_ioport_write(pc->pic, 0x20, 0x11); // ICW1: edge, cascade, ICW4 needed
	i8259_ioport_write(pc->pic, 0x21, 0x08); // ICW2: base vector 0x08
	i8259_ioport_write(pc->pic, 0x21, 0x04); // ICW3: slave on IRQ2
	i8259_ioport_write(pc->pic, 0x21, 0x01); // ICW4: 8086 mode
	i8259_ioport_write(pc->pic, 0x21, 0x00); // OCW1: unmask all IRQs
	// Slave PIC: base vector 0x70 (IRQ8→INT 70h … IRQ15→INT 77h)
	i8259_ioport_write(pc->pic, 0xA0, 0x11); // ICW1
	i8259_ioport_write(pc->pic, 0xA1, 0x70); // ICW2: base vector 0x70
	i8259_ioport_write(pc->pic, 0xA1, 0x02); // ICW3: slave id 2
	i8259_ioport_write(pc->pic, 0xA1, 0x01); // ICW4: 8086 mode
	i8259_ioport_write(pc->pic, 0xA1, 0x00); // OCW1: unmask all IRQs

// init PIT (i8254) — channel 0: mode 3, 18.2 Hz
	// OUT 43h, 36h: channel 0, LSB/MSB, mode 3 (square wave), binary
	// OUT 40h, 00h: LSB=0
	// OUT 40h, 00h: MSB=0  → count = 0x10000 = 65536 → 1193182/65536 ≈ 18.2 Hz
	i8254_ioport_write(pc->pit, 0x43, 0x36);
	i8254_ioport_write(pc->pit, 0x40, 0x00);
	i8254_ioport_write(pc->pit, 0x40, 0x00);

// Native BIOS entry table.  Keep real guest-visible vectors so TSRs may
// hook an INT, save the old vector and chain to it with JMP/CALL FAR.
// The CPU cores intercept 0F FF <id> only from this ROM table and FFEFF callback sentinel.
    for (uint16_t ipa = 0; ipa <= 0xFF; ++ipa) {
        uint32_t stub = NATIVE_BIOS_STUB_PHYS + NATIVE_BIOS_STUB_SIZE * ipa;
        pstore8(stub + 0, 0x0F);
        pstore8(stub + 1, 0xFF);
        pstore8(stub + 2, (uint8_t)ipa);
        if (ipa == 0xFF) {
            /* INT FFh is the callback dispatcher itself.  bios_FFh matches
               the logical CS:IP against callback expected_cs/expected_ip,
               so preserve its historical guest-visible vector. */
            pstore16(ipa * 4, 0x00FF);
            pstore16(ipa * 4 + 2, 0xFFE0);
        } else if (ipa >= 0x78) {
            /* Nobody's vectors: the same IRET as INT 3.
               Heroes of Might and Magic II without its videos plays them
               through a null pointer: the number of frames is INT 3, the
               current one INT DDh. It ends if they are equal, and never
               with INT DDh = F000:C997 below INT 3 = FFF0:0006. */
            point2iret(ipa);
        } else {
            pstore16(ipa * 4, NATIVE_BIOS_STUB_OFF_FOR(ipa));
            pstore16(ipa * 4 + 2, NATIVE_BIOS_STUB_SEG);
        }
    }
    /* Native callback return sentinel.  bios_FFh distinguishes nested
       callbacks by the logical CS:IP restored from the guest stack. */
    pstore8(NATIVE_BIOS_CALLBACK_PHYS + 0, 0x0F);
    pstore8(NATIVE_BIOS_CALLBACK_PHYS + 1, 0xFF);
    pstore8(NATIVE_BIOS_CALLBACK_PHYS + 2, 0xFF);
 // reusable IRET
    pstore8(0xFFF06, 0xCF);
// IRQ1 INT 15h/4Fh keyboard intercept stub: 0xFFF70..0xFFF7A
//   0xFFF70 = scratch byte (scan code, written by bios_09h phase1)
//   0xFFF71 = stub entry point
    pstore8(0xFFF70, 0x00); // scratch: scan code placeholder
    pstore8(0xFFF71, 0xF9); // STC  — CF=1: do not intercept by default
    pstore8(0xFFF72, 0xCD); // INT 15h
    pstore8(0xFFF73, 0x15);
    pstore8(0xFFF74, 0xCD); // INT FFh — callback
    pstore8(0xFFF75, 0xFF);
    pstore8(0xFFF76, 0xCF); // IRET — fallback if phase2 returns false
    pstore8(0xFFF77, 0x90); // NOP
// NLS support
	static const uint8_t x86_charmap_stub[] = {
		0x3C, 0x61,       /* cmp al,'a' */
		0x72, 0x06,       /* jb done */
		0x3C, 0x7A,       /* cmp al,'z' */
		0x77, 0x02,       /* ja done */
		0x2C, 0x20,       /* sub al,20h */
		0xCB              /* retf */
	};	
	for(int i = 0; i < sizeof(x86_charmap_stub); ++i) // 11 bytes [FFF78..FFF82]
		pstore8(0xFFF78 + i, x86_charmap_stub[i]);
// INT 15h support:
    const uint32_t table = 0xFFF10;
    pstore16(table + 0x00, 0x0008); /* number of bytes following */
    /* model: IBM PC AT; with the Tandy adapter Tandy 1000, see FFFFE */
    const bool tandy = video_profile_is_tga();
    pstore8 (table + 0x02, tandy ? 0xFF : 0xFC);
    pstore8 (table + 0x03, tandy ? 0x00 : 0x01);   /* submodel */
    pstore8 (table + 0x04, tandy ? 0x00 : 0x01);   /* BIOS revision */
	/*
	bit 7 = DMA channel 3 used by fixed disk BIOS
	bit 6 = второй 8259 PIC установлен
	bit 5 = RTC установлен
	bit 4 = INT 15h/AH=4Fh вызывается из INT 09h
	bit 3 = INT 15h/AH=41h wait for external event поддержан
	bit 2 = EBDA выделена
	bit 1 = Micro Channel bus вместо ISA
	bit 0 = dual bus: Micro Channel + ISA
	*/
    pstore8 (table + 0x05, 0b01111100);   /* feature byte 1: slave PIC + RTC + INT15/4Fh + INT15/41h + EDBA */
	/*
7      32-bit DMA supported
6      INT 16/AH=09h (keyboard functionality) supported (see #00585)
5      INT 15/AH=C6h (get POS data) supported
4      INT 15/AH=C7h (return memory map info) supported
3      INT 15/AH=C8h (en/disable CPU functions) supported
2      non-8042 keyboard controller
1      data streaming supported
0      reserved
	*/
    pstore8 (table + 0x06, 0b11000000);   /* feature byte 2 */
	/*
7      not used
6-5    reserved
4      POST supports ROM-to-RAM enable/disable
3      SCSI subsystem supported on system board
2      information panel installed
1      IML (Initial Machine Load) system (BIOS loaded from disk)
0      SCSI supported in IML
	*/
    pstore8 (table + 0x07, 0x00);   /* feature byte 3 */
	/*
7      IBM "private" (set on N51SX, CL57SX)
6      system has EEPROM
5-3    ABIOS presence.
001 not supported.
010 supported in ROM.
011 supported in RAM (must be loaded)
2      "private"
1      system supports memory split at/above 16M
0      POSTEXT directly supported by POST
	*/
    pstore8 (table + 0x08, 0x00);   /* feature byte 4 */
	/*
7-5    IBM "private"
4-2    reserved
1      system has enhanced mouse mode
0      flash EPROM
	*/
    pstore8 (table + 0x09, 0x00);   /* feature byte 5 */
// INT 10h support:
	bios_10h_install_rom_fonts(pc->cpu);
// INT 1Eh Diskette Parameter Table: F000:EFC7
	install_floppy_dpt();
// INT 41h/46h support: 0xFFF30-0xFFF4F
    install_hdd_dpt(pc, 0, 0xFFF30);  // INT 41h → первый HDD
    install_hdd_dpt(pc, 1, 0xFFF40);  // INT 46h → второй HDD
// 0xFFF50-0xFFF6F
	install_dpte(0, DPTE_ADDR_0);
	install_dpte(1, DPTE_ADDR_1);

// like VGA BIOS banner:
	vga_bios_baner(pc->cpu);

    {
        size_t psram_size = psram_detected_size();

        /* Hardware table is shown on every POST, cold or warm. */
        bios_post_components(pc, psram_size);
        if (disk_raw_usb_gpt_projected())
            bios_puts(pc->cpu, "WARNING: USB GPT projected as MBR for DOS compatibility\r\n");

        if (config_clock_trial_failed())
            bios_printf(pc->cpu, "The last start did not end: PSRAM and flash at %d MHz from now on\n"
                                 "(Win+F11 changes that)\n", FLASH_MAX_FREQ_MHZ);

        /* Memory test and its result tone are cold-POST features only. */
        boot_watch_step(BOOT_RAM_TEST);
        if (cold_post) {
#if !defined(NO_PAGING)
            bool memory_ok = ega128_paging_active()
                       ? bios_post_paged_memory_test(pc)
                       : bios_post_psram_test(pc, psram_size);
#else
            bool memory_ok = bios_post_psram_test(pc, psram_size);
#endif
            bios_post_beep_pending = memory_ok ? 1 : -1;
        } else {
            bios_post_beep_pending = 0;
        }
    }
    boot_watch_step(BOOT_VECTORS);
// STEP/BREAKPOINT/TRACE etc (no DOS/BIOS support)
	point2iret(0x01);
	point2iret(0x03);
	point2iret(0x04);
//  do not trap custom timer (to be overriden by DOS)
	point2iret(0x1C);
// DOS (set it later, if required):
	point2iret(0x20);
	point2iret(0x21);
	point2iret(0x28); // Idle
	point2iret(0x29);
	point2iret(0x2f);
// MS MOUSE: INT 33h + IRQ12 (INT 74h).
// Драйвер в bios/bios_33h.c, данные берёт из 8042 по IRQ12
	/*
     * Keep INT 33h pointing at a valid entry point even when mouse
	 * support is disabled.  A null IVT entry is not a callable
	 * "driver absent" stub: software which probes the vector and then
	 * calls it starts executing at 0000:0000.
	 *
	 * bios_33h() reports AX=0000h for reset/status while disabled.
	 */
	pstore16(0x33*4, NATIVE_BIOS_STUB_OFF_FOR(0x33)); pstore16(0x33*4 + 2, NATIVE_BIOS_STUB_SEG);
	if (pc->mouse_enabled) {
		pstore16(0x74*4, NATIVE_BIOS_STUB_OFF_FOR(0x74)); pstore16(0x74*4 + 2, NATIVE_BIOS_STUB_SEG);
	} else {
		point2iret(0x74);
	}
/* --- ROM identity ------------------------------------------------- */
    static const char rom_copyright[] = "Copyright (C) 2026 Murmulator Group";
    static const char rom_biosname[]  = "RP2350 ARM Cortex-M33 BIOS";

    /* Note: the identity strings are intentionally NOT placed at F000:0000
       anymore. F0000-F8FFF is handed to the guest as UMB (see umb_native[] /
       umb_select_map), so anything here would be overwritten. The copies at
       F000:C600 and F000:E000 below (outside the UMB window) keep SysInfo /
       CheckIt happy. */
    rom_puts(0xFC600, rom_biosname);                 /* F000:C600 (свободно)*/
    rom_puts(0xFC600 + 32, rom_copyright);
    rom_puts(0xFE000, rom_copyright);                /* F000:E000 — классика*/
    rom_puts(0xFE000 + 40, rom_biosname);
    rom_puts(0xFE000 + 72, "Murmulator Group MURM-386");

    rom_bios_date(0xFFFF5);                          /* F000:FFF5 "MM/DD/YY" */
    pstore8(0xFFFFD, 0x00);                          /* checksum-заглушка    */
    /* model byte: IBM AT. Programs look for the Tandy adapter and its sound
       chip by the PC's FF here and 21h at FC000 (bios_10h_install_rom_fonts) */
    pstore8(0xFFFFE, tandy ? 0xFF : 0xFC);
    pstore8(0xFFFFF, 0x01);                          /* submodel/revision    */

/* --- Канонические IBM PC/AT точки входа BIOS в F000 ---------------------
 * Для классических BIOS-векторов сохраняем настоящие F000:xxxx entry points:
 * программы с TF/INT 1 (Norton Utilities и т.п.) ожидают увидеть ROM BIOS,
 * прежде чем передать управление оригинальному обработчику.  Каждый entry
 * делает JMP FAR на обычный guest-visible native escape-stub F000:Cxxx; уже
 * там 0F FF <id> передаёт управление rp2350_bios_handler().
 *
 * Старого специального окна FFE00-FFEFF больше нет.  FFEFF остаётся
 * отдельным callback sentinel: в нём лежит 0F FF FF, а bios_FFh различает
 * вложенные callback-и по логическому CS:IP.  Ранее перенесённые INT 08h/1Ah
 * пока оставлены на FDA5h/FD6Eh: для этого исправления менять их не требуется.
 *
 * INT 19h (E05Bh) намеренно пропущен: смещение занято ROM-identity
 * строками выше. INT 1Ch остаётся FFF0:0006 (каноничный F000:FF53 занят
 * DPTE-таблицами по FFF50-FFF6F). */
    {
        static const struct { uint8_t intno; uint16_t off; } rom_entry[] = {
            { 0x05, 0xFF54 },   /* print screen                    */
            { 0x08, 0xFEA5 },   /* IRQ0 timer                      */
            { 0x09, 0xE987 },   /* IRQ1 keyboard                   */
            { 0x10, 0xF065 },   /* video                           */
            { 0x11, 0xF84D },   /* equipment list                  */
            { 0x12, 0xF841 },   /* memory size                     */
            { 0x13, 0xE3FE },   /* disk                            */
            { 0x14, 0xE739 },   /* serial                          */
            { 0x15, 0xF859 },   /* system services                 */
            { 0x16, 0xE82E },   /* keyboard services               */
            { 0x17, 0xEFD2 },   /* printer (сразу за DPT @ EFC7)   */
            { 0x1A, 0xFE6E },   /* time of day                     */
        };
        for (unsigned i = 0; i < sizeof(rom_entry)/sizeof(rom_entry[0]); ++i) {
            uint32_t phys = 0xF0000u + rom_entry[i].off;
            pstore8 (phys,     0xEA);              /* JMP FAR native stub */
            pstore16(phys + 1, NATIVE_BIOS_STUB_OFF_FOR(rom_entry[i].intno));
            pstore16(phys + 3, NATIVE_BIOS_STUB_SEG);
            pstore16(rom_entry[i].intno * 4,     rom_entry[i].off);
            pstore16(rom_entry[i].intno * 4 + 2, 0xF000);
        }
    }
/* Дефолтный обработчик INT 24h ядра DOS: kernel.asm _int24_handler =
 * "mov al,FAIL; iret" (FAIL=03h). Байты живут в fake-ROM, вектор ставит
 * init_vectors() ядра (fdos/kernel.c) - как в оригинале, где байты лежат
 * в образе ядра. FFF44-FFF46 свободны (FFF50+ занят DPTE). */
    pstore8(0xFFF44, 0xB0);   /* MOV AL, imm8 */
    pstore8(0xFFF45, 0x03);   /* FAIL         */
    pstore8(0xFFF46, 0xCF);   /* IRET         */

   /* INT 33h: сброс состояния + инициализация 8042/мыши через порты.
    * Делать ПОСЛЕ инициализации PIC (выше в bios_post), иначе IRQ12 замаскирован. */
    bios_33h_install(pc->cpu, pc->mouse_enabled);

/* 1 = печатать в POST дамп ключевых полей (проверка, что патч реально в прошивке) */
#if NATIVE_POST_SELFTEST
    /* Печатается сразу после VGA-баннера. */
    {
        char cp[17];
        for (int i = 0; i < 16; ++i) {
            uint8_t c = pload8(0xFE000 + i);
            cp[i] = (c >= 32 && c < 127) ? (char)c : '.';
        }
        cp[16] = 0;
        bios_printf(pc->cpu,
            "\n\nPOST: F000:E000=[%s] 40:96=%02X 40:08=%04X 40:0A=%04X EQ=%04X\n",
            cp, pload8(0x496), pload16(0x408), pload16(0x40A), pload16(0x410));
        bios_printf(pc->cpu,
            "POST: CMOS 10=%02X 12=%02X 14=%02X 2E=%02X 2F=%02X  HD=%u\n",
            cmos_read(pc->cpu, 0x10), cmos_read(pc->cpu, 0x12),
            cmos_read(pc->cpu, 0x14), cmos_read(pc->cpu, 0x2E),
            cmos_read(pc->cpu, 0x2F), (unsigned)pload8(0x475));
    }
#endif

//	bios_19h(pc->cpu);
    pstore8(0xFFFF0, 0xCD); // INT 19h - bootstrap
    pstore8(0xFFFF1, 0x19);
}

void load_bios_and_reset(PC *pc)
{
#if XLAT
    xlat_flush();  /* ROM images / guest backing can be replaced here */
#endif
	netdrv_reset();
	pcspk_xt_reset(pc->pcspk);
	i8042_xt_mode(pc->i8042, 0);
	pc->vga->cga_text_cols = 0;
	pc->vga->cga_cr1 = pc->vga->cga_cr6 = 0;
	/* Hercules and TGA are served by the system BIOS and have no ROM of
	 * their own. */
	const bool vga_rom = pc->vga_bios && pc->vga_bios[0] && !video_profile_has_6845();
	if (video_profile_is_hercules())
		vga_hercules_reset(pc->vga, font_8x14);
	if (video_profile_is_tga()) {
		vga_tga_load_font(font_8x8);
		vga_tga_reset(pc->vga);
	}
	int bios_size = 0;
	int vga_loaded = 0;
	if (pc->bios && pc->bios[0]) {
			bios_size = load_rom(PC_RAM, pc->bios, 0x100000, 1);

		// Only load VGA BIOS if main BIOS doesn't overlap with 0xC0000
		// 256KB BIOS starts at 0xC0000, so VGA BIOS would overwrite it
		int bios_start = 0x100000 - bios_size;
		if (vga_rom && bios_start >= 0xC8000) {
			load_rom(PC_RAM, pc->vga_bios, 0xc0000, 0);
			vga_loaded = 1;
		} else if (vga_rom) {
			printf("Skipping VGA BIOS - main BIOS overlaps at 0x%x\n", bios_start);
		}
		umb_select_map(0, (uint32_t)bios_start, vga_loaded);
	} else {
		umb_select_map(1, 0x100000u, 0);
		bios_post(pc);
	}
#if !defined(NO_PAGING)
	/* Fake/native BIOS (F9000-FFFFF) and external ROM images share the
	 * pageable physical backing with UMB RAM.  There is deliberately no
	 * ROM overlay over F0000-F8FFF: that range is native-BIOS UMB. */
	extern bool ega128_paging_flush(void);
	if (ega128_paging_active() && !ega128_paging_flush())
		printf("ERROR: guest-RAM paging flush failed before reset\n");
#endif
	sn76489_reset();
    pc_rate_limit = 0;
	cpu_reset(pc->cpu);
}

int parse_conf_ini(void* user, const char* section,
		   const char* name, const char* value)
{
	PCConfig *conf = user;
#define SEC(a) (strcmp(section, a) == 0)
#define NAME(a) (strcmp(name, a) == 0)
	// Accept [pc], [386] and the build's own [SD_DATA_DIR] section.
	// [pc] and [386] are kept for backward compatibility with existing
	// config.ini files; SD_DATA_DIR ("286" or "386") lets a config match
	// the build without editing.
	if (SEC("pc") || SEC("386") || SEC(SD_DATA_DIR)) {
		if (NAME("bios")) {
			if (value[0] == '\0' || strcasecmp(value, "native") == 0)
				conf->bios = NULL;
			else
				conf->bios = strdup(value);
		} else if (NAME("vga_bios")) {
			conf->vga_bios = strdup(value);
		} else if (NAME("mem_size") || NAME("mem")) {
			/* Obsolete: physical PSRAM size is detected at boot. */
		} else if (NAME("raw_sd_hdd")) {
            int mode = atoi(value);
            conf->raw_sd_hdd = (mode == RAW_SD_HDD_FIRST || mode == RAW_SD_HDD_LAST)
                             ? mode : RAW_SD_HDD_OFF;
		} else if (NAME("hda")) {
			conf->ata[0] = strdup(value);
			conf->iscd[0] = 0;
		} else if (NAME("hdb")) {
			conf->ata[1] = strdup(value);
			conf->iscd[1] = 0;
		} else if (NAME("hdc")) {
			conf->ata[2] = strdup(value);
			conf->iscd[2] = 0;
		} else if (NAME("hdd")) {
			conf->ata[3] = strdup(value);
			conf->iscd[3] = 0;
		} else if (NAME("cda")) {
			conf->ata[0] = strdup(value);
			conf->iscd[0] = 1;
		} else if (NAME("cdb")) {
			conf->ata[1] = strdup(value);
			conf->iscd[1] = 1;
		} else if (NAME("cdc")) {
			conf->ata[2] = strdup(value);
			conf->iscd[2] = 1;
		} else if (NAME("cdd")) {
			conf->ata[3] = strdup(value);
			conf->iscd[3] = 1;
		} else if (NAME("fda")) {
			conf->fdd[0] = strdup(value);
		} else if (NAME("fdb")) {
			conf->fdd[1] = strdup(value);
		} else if (NAME("enable_serial")) {
			conf->enable_serial = atoi(value);
		} else if (NAME("vga_force_8dm")) {
			conf->vga_force_8dm = atoi(value);
		}
	} else if (SEC("display")) {
		if (NAME("width")) {
			conf->width = atoi(value);
		} else if (NAME("height")) {
			conf->height = atoi(value);
		}
	} else if (SEC("cpu")) {
		if (NAME("fpu")) {
			conf->fpu = atoi(value);
		}
	}
#undef SEC
#undef NAME
	return 1;
}
