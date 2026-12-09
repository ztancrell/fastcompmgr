#include <stdbool.h>
#include <stdio.h>

#include "../unredir.h"

static int failures;

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            fprintf(stderr, "%s:%d: check failed: %s\n",                    \
                    __FILE__, __LINE__, #condition);                           \
            ++failures;                                                       \
        }                                                                      \
    } while (0)

static void
test_decision(void)
{
    /* opaque and covering the screen */
    CHECK(unredir_top_qualifies(0, true, 0, 0, 1920, 1080, 1920, 1080));
    /* larger than the screen still covers it */
    CHECK(unredir_top_qualifies(0, true, -5, -5, 1930, 1090, 1920, 1080));
    /* translucent or ARGB window does not, unless it asks to bypass */
    CHECK(!unredir_top_qualifies(0, false, 0, 0, 1920, 1080, 1920, 1080));
    CHECK(unredir_top_qualifies(1, false, 0, 0, 1920, 1080, 1920, 1080));
    /* smaller than the screen never qualifies, even with bypass=1 */
    CHECK(!unredir_top_qualifies(0, true, 0, 0, 1920, 1079, 1920, 1080));
    CHECK(!unredir_top_qualifies(1, true, 1, 0, 1920, 1080, 1920, 1080));
    /* bypass=2 vetoes */
    CHECK(!unredir_top_qualifies(2, true, 0, 0, 1920, 1080, 1920, 1080));
}

static void
test_hysteresis(void)
{
    unredir_state s = {0};

    CHECK(unredir_timeout(&s, 0) == -1);
    CHECK(unredir_step(&s, false, 0, 1000) == UNREDIR_KEEP);
    /* switching in is immediate */
    CHECK(unredir_step(&s, true, 100, 1000) == UNREDIR_UNREDIRECT);
    CHECK(unredir_step(&s, true, 150, 1000) == UNREDIR_KEEP);
    CHECK(unredir_timeout(&s, 150) == -1);
    /* switching back waits for the delay */
    CHECK(unredir_step(&s, false, 200, 1000) == UNREDIR_KEEP);
    CHECK(unredir_timeout(&s, 200) == 1000);
    CHECK(unredir_step(&s, false, 700, 1000) == UNREDIR_KEEP);
    CHECK(unredir_timeout(&s, 700) == 500);
    /* condition true again within the delay cancels the switch back */
    CHECK(unredir_step(&s, true, 800, 1000) == UNREDIR_KEEP);
    CHECK(unredir_timeout(&s, 800) == -1);
    CHECK(unredir_step(&s, false, 900, 1000) == UNREDIR_KEEP);
    CHECK(unredir_step(&s, false, 1899, 1000) == UNREDIR_KEEP);
    CHECK(unredir_step(&s, false, 1900, 1000) == UNREDIR_REDIRECT);
    CHECK(!s.unredirected);
    CHECK(unredir_timeout(&s, 1900) == -1);
}

int
main(void)
{
    test_decision();
    test_hysteresis();
    if (failures) {
        fprintf(stderr, "%d unredir check(s) failed\n", failures);
        return 1;
    }
    puts("unredir tests passed");
    return 0;
}
