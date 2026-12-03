/* Host test for the odometer save rule: cc -I../main test_odo_policy.c ../main/odo_policy.c && ./a.out */
#include <assert.h>
#include <stdio.h>

#include "odo_policy.h"

int main(void)
{
    /* Every kilometre while riding. */
    assert(!odo_should_save(10999, 10000, false));
    assert(odo_should_save(11000, 10000, false));
    /* When the bike has stopped, the distance since the last save. */
    assert(odo_should_save(10001, 10000, true));
    assert(!odo_should_save(10000, 10000, true));
    /* Never on a count behind the saved one (a reset counter is not saved over it). */
    assert(!odo_should_save(5, 10000, true));
    puts("odo_policy: ok");
    return 0;
}
