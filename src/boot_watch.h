#pragma once
/* The steps of init_hardware() before there is a picture: see boot_watch.c.
 * They are shown by number: new ones go to the end. */
enum boot_step {
    BOOT_MAIN = 1, BOOT_FLASH, BOOT_CLOCKS, BOOT_PSRAM, BOOT_PS2, BOOT_USB, BOOT_GAMEPAD, BOOT_KEYS,
    BOOT_SD, BOOT_FILES, BOOT_TUNE, BOOT_VIDEO, BOOT_CONFIG, BOOT_RECLOCK, BOOT_LAST, BOOT_REPORT,
    BOOT_STEPS
};
#if BOOT_WATCH
void boot_watch_begin(void);
void boot_watch_step(enum boot_step step);
void boot_watch_end(void);
/* Did the last start stop? Two lines of up to 54 characters about it. */
bool boot_watch_failed(char what[56], char how[56]);
#else
static inline void boot_watch_begin(void) {}
static inline void boot_watch_step(enum boot_step step) { (void)step; }
static inline void boot_watch_end(void) {}
#endif
