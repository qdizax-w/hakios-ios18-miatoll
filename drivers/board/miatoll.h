/*
 * The drivers of miatoll's own parts (Redmi Note 9S family, SM7125), from the iOS 16.5 port that runs on the phone (branch
 * hakios of this fork, and hakios-sm7125). They keep that port's constants, this phone's: the SoC file cannot give its
 * pins, which are in tiles. Each starts only on the board "miatoll" and with its boot argument.
 */
#ifndef _DARWIN_MIATOLL_H
#define _DARWIN_MIATOLL_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "board.h"

static inline bool
darwin_is_miatoll(void)
{
	const struct darwin_board *board = darwin_board();

	return board != NULL && strcmp(board->name, "miatoll") == 0;
}

void miatoll_touch_init(void);          /* ft8756=1 (Huaxing panel) or nt36675=1 (Tianma): miatoll_touch.c */
void miatoll_battery_init(void);        /* qg=1, charge=1: the PM6150's fuel gauge: miatoll_battery.c */
void miatoll_haptic_init(void);         /* aw8624=N: the vibration motor: miatoll_haptic.c */
void miatoll_haptic_quiesce(void);
/* the TAS2562, for sound=N: what darwin_speaker_*() (board/speaker.c, sys/board/audio.h) hand on to it: miatoll_speaker.c */
bool miatoll_speaker_prepare(const uint8_t *acf, uint64_t size);
bool miatoll_speaker_start(void);
bool miatoll_speaker_volume(uint32_t below, uint32_t step_ms);
bool miatoll_speaker_healthy(void);
void miatoll_speaker_stop(void);
void miatoll_speaker_quiesce(void);
uint32_t miatoll_speaker_monitor(bool tell);
/* the radio, a WCN3990 whose firmware is the modem's (wifi=1 with modem=1): wifi.c, mpss.c, lx.c */
bool darwin_wifi_modem_firmware_ready(void);    /* the modem's Wi-Fi firmware is ready: true if the radio's driver is started on it */
bool darwin_mpss_soc_serial(uint32_t *serial);  /* the SoC's serial number, from the shared memory */
void darwin_lx_keep(unsigned long size);        /* the radio's memory in one piece, taken early for a radio brought up later */
void miatoll_torch_init(void);          /* torch=N: the PM6150L's flash LED: miatoll_torch.c */
void miatoll_torch_quiesce(void);
void miatoll_a618_init(void);           /* a618=N: the Adreno 618, brought up step by step: adreno618.c */
void miatoll_wled_init(void);           /* backlight=N: the PM6150L's WLED, backlight.c's backend "wled": miatoll_wled.c */
bool miatoll_wled_set(uint32_t permille, bool on);

#endif /* _DARWIN_MIATOLL_H */
