#pragma once
/* The steps of a start up to the first line of DOS: see boot_watch.c.
 * They are shown by number: new ones go to the end. */
enum boot_step {
    BOOT_MAIN = 1, BOOT_FLASH, BOOT_CLOCKS, BOOT_PSRAM, BOOT_PS2, BOOT_USB, BOOT_GAMEPAD, BOOT_KEYS,
    BOOT_SD, BOOT_FILES, BOOT_TUNE, BOOT_VIDEO, BOOT_CONFIG, BOOT_RECLOCK, BOOT_LAST, BOOT_REPORT,
    BOOT_EMULATOR, BOOT_POST, BOOT_CARD, BOOT_RAM_TEST, BOOT_VECTORS, BOOT_MARKERS, BOOT_SOUND, BOOT_BEEP,
    BOOT_TICKS, BOOT_SECTOR, BOOT_DOS,
    BOOT_STEPS
};
#if BOOT_WATCH
void boot_watch_begin(void);
void boot_watch_step(enum boot_step step);
/* The hardware is up: from here on the stack may grow over the code of the first part */
void boot_watch_go_on(void);
void boot_watch_end(void);
/* main.c: a word that tells more about a step without an end */
uint32_t boot_watch_detail(enum boot_step step);
/* Did the last start stop? Two lines of up to 54 characters about it. */
bool boot_watch_failed(char what[56], char how[56]);
#else
static inline void boot_watch_begin(void) {}
static inline void boot_watch_step(enum boot_step step) { (void)step; }
static inline void boot_watch_go_on(void) {}
static inline void boot_watch_end(void) {}
#endif
