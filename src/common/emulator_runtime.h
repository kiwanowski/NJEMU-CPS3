#ifndef COMMON_EMULATOR_RUNTIME_H
#define COMMON_EMULATOR_RUNTIME_H

#include <stdbool.h>
#include <stdint.h>

enum
{
	LOOP_EXIT = 0,
	LOOP_BROWSER,
	LOOP_RESTART,
	LOOP_RESET,
	LOOP_EXEC
};

#define EMULATOR_SLEEP_POLL_US 100000U

extern uint32_t frames_displayed;
/* shown too late for the refresh they were due for (VSync On and Adaptive
 * without the frame limiter, where the video driver counts refreshes) */
extern uint32_t frames_late;
extern int fatal_error;

extern volatile int Loop;
extern volatile int Sleep;
/* Changes whenever the device falls asleep (but no more once HOME was used):
 * files that were open before cannot be used any more afterwards. */
extern volatile int sleep_count;

void emu_main(void);
bool emu_test_exit_after_init(void);
/* NJEMU_TEST_FAST: unthrottled, silent per-game options for Desktop tests. */
bool emu_test_fast(void);
void emu_test_apply_fast(void);

void autoframeskip_reset(void);
uint8_t skip_this_frame(void);
void keep_this_frame(void);
void update_screen(void);

/* Around files that would be missed (settings, EEPROM, what a game's earlier
 * sessions learned, screenshots, the browser's folders): the device does not go
 * to sleep between the two calls. A sleep asked for before comes first, and
 * after one the Memory Stick is not back at once: files_begin() waits for it, up
 * to 5 seconds, and returns false if it is gone. For the main thread; the pairs
 * may be nested. */
bool files_begin(void);
void files_end(void);

void fatalerror(const char *text, ...);
void show_fatal_error(void);

void save_snapshot(void);
void waitVBlank(void);

#endif /* COMMON_EMULATOR_RUNTIME_H */
