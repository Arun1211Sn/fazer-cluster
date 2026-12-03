/* When the board writes its distance count to flash: often enough that a power cut loses little,
 * rarely enough to spare the flash. */
#ifndef ODO_POLICY_H
#define ODO_POLICY_H

#include <stdbool.h>
#include <stdint.h>

/* Metres between saves while riding. */
#define ODO_SAVE_EVERY_M 1000u

/* odo_m: the count now; saved_m: the count in flash; stopped: the bike has been at a standstill
 * for a while after moving. True at every ODO_SAVE_EVERY_M, and on a stop with distance unsaved. */
bool odo_should_save(uint32_t odo_m, uint32_t saved_m, bool stopped);

#endif /* ODO_POLICY_H */
