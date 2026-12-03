#include "odo_policy.h"

bool odo_should_save(uint32_t odo_m, uint32_t saved_m, bool stopped)
{
    if (odo_m <= saved_m) {
        return false;
    }
    return odo_m - saved_m >= ODO_SAVE_EVERY_M || stopped;
}
