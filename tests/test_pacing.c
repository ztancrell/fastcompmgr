#include <stdbool.h>
#include <stdio.h>

#include "../pacing.h"

static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "%s:%d: check failed: %s\n",                    \
                    __FILE__, __LINE__, #condition);                           \
            ++failures;                                                       \
        }                                                                      \
    } while (0)

#define INTERVAL 10

/* A burst after idle: paint at once, read the msc, then one paint per
 * vblank. */
static void
test_burst(void)
{
    pace_state s = { 0 };
    uint64_t target;
    uint32_t serial;

    /* idle: nothing armed, no wakeup */
    CHECK(pace_decide(&s, false, 5000, INTERVAL) == PACE_IDLE);
    CHECK(pace_timeout(&s, false, 5000, INTERVAL) == -1);

    /* first change paints at once */
    CHECK(pace_decide(&s, true, 5000, INTERVAL) == PACE_PAINT);
    CHECK(pace_timeout(&s, true, 5000, INTERVAL) == 0);
    pace_painted(&s, 5000);

    /* more damage in the same refresh: the msc is stale, so read it */
    CHECK(pace_decide(&s, true, 5001, INTERVAL) == PACE_QUERY);
    serial = pace_arm(&s, true, 5001, &target);
    CHECK(target == 0);
    CHECK(pace_decide(&s, true, 5001, INTERVAL) == PACE_HOLD);
    /* the reply is not a vblank */
    CHECK(!pace_event(&s, serial, 700, 5002));
    CHECK(s.painted_since_vblank);

    /* now arm exactly one notify for the next vblank and hold */
    CHECK(pace_decide(&s, true, 5002, INTERVAL) == PACE_ARM);
    serial = pace_arm(&s, false, 5002, &target);
    CHECK(target == 701);
    CHECK(pace_decide(&s, true, 5003, INTERVAL) == PACE_HOLD);
    CHECK(pace_timeout(&s, true, 5003, INTERVAL) == 19);

    /* the vblank arrives: paint, then arm the next one directly */
    CHECK(pace_event(&s, serial, 701, 5008));
    CHECK(pace_decide(&s, true, 5008, INTERVAL) == PACE_PAINT);
    pace_painted(&s, 5009);
    CHECK(pace_decide(&s, true, 5009, INTERVAL) == PACE_ARM);
    serial = pace_arm(&s, false, 5009, &target);
    CHECK(target == 702);

    /* the burst ends: the last vblank finds nothing to paint */
    CHECK(pace_event(&s, serial, 702, 5018));
    CHECK(pace_decide(&s, false, 5018, INTERVAL) == PACE_IDLE);

    /* a change after a pause paints at once again */
    CHECK(pace_decide(&s, true, 9000, INTERVAL) == PACE_PAINT);
}

/* Painted, then idle with no vblank seen: a change a refresh later still
 * paints at once. */
static void
test_idle_after_paint(void)
{
    pace_state s = { 0 };

    pace_painted(&s, 1000);
    CHECK(pace_decide(&s, true, 1009, INTERVAL) == PACE_QUERY);
    CHECK(pace_decide(&s, true, 1010, INTERVAL) == PACE_PAINT);
}

static void
test_watchdog(void)
{
    pace_state s = { 0 };
    uint64_t target;
    uint32_t serial;

    pace_painted(&s, 1000);
    serial = pace_arm(&s, true, 1001, &target);
    CHECK(pace_decide(&s, true, 1020, INTERVAL) == PACE_HOLD);
    CHECK(pace_timeout(&s, true, 1020, INTERVAL) == 1);
    /* no event for two intervals: paint on the timer */
    CHECK(pace_decide(&s, true, 1021, INTERVAL) == PACE_WATCHDOG);
    CHECK(pace_timeout(&s, true, 1021, INTERVAL) == 0);
    pace_abandon(&s);
    pace_painted(&s, 1021);
    /* the abandoned notify arriving late is ignored */
    CHECK(!pace_event(&s, serial, 55, 1022));
    CHECK(s.painted_since_vblank);
    /* and the next notify is a fresh one */
    CHECK(pace_decide(&s, true, 1022, INTERVAL) == PACE_QUERY);
    CHECK(pace_arm(&s, true, 1022, &target) != serial);
    /* nothing left to paint: the pending notify causes no wakeup */
    CHECK(pace_timeout(&s, false, 1023, INTERVAL) == -1);
}

int
main(void)
{
    test_burst();
    test_idle_after_paint();
    test_watchdog();
    if (failures) {
        fprintf(stderr, "%d pacing check(s) failed\n", failures);
        return 1;
    }
    puts("pacing tests passed");
    return 0;
}
