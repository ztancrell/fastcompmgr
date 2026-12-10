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
test_covers(void)
{
    const unredir_win game = { 0, 0, 1920, 1080, true, 0 };
    const unredir_win browser = { 100, 50, 1200, 800, true, 0 };
    const unredir_win same = { 0, 0, 1920, 1080, false, 0 };

    /* a window under the game, inside it or the same size, is hidden */
    CHECK(unredir_win_covers(&game, &browser));
    CHECK(unredir_win_covers(&game, &same));
    /* one pixel past any edge, or on the other monitor, is not */
    const unredir_win right = { 1000, 50, 921, 800, true, 0 };
    const unredir_win left = { -1, 0, 100, 100, true, 0 };
    const unredir_win other = { 1920, 0, 1920, 1080, true, 0 };
    CHECK(!unredir_win_covers(&game, &right));
    CHECK(!unredir_win_covers(&game, &left));
    CHECK(!unredir_win_covers(&game, &other));
    /* a smaller cover never hides a larger window */
    CHECK(!unredir_win_covers(&browser, &game));
}

static void
test_decision(void)
{
    const unredir_zone mon = { 0, 0, 1920, 1080 };

    /* opaque and covering the monitor */
    CHECK(unredir_top_qualifies(0, true, 0, 0, 1920, 1080, &mon));
    /* larger than the monitor still covers it */
    CHECK(unredir_top_qualifies(0, true, -5, -5, 1930, 1090, &mon));
    /* translucent or ARGB window does not, unless it asks to bypass */
    CHECK(!unredir_top_qualifies(0, false, 0, 0, 1920, 1080, &mon));
    CHECK(unredir_top_qualifies(1, false, 0, 0, 1920, 1080, &mon));
    /* smaller than the monitor never qualifies, even with bypass=1 */
    CHECK(!unredir_top_qualifies(0, true, 0, 0, 1920, 1079, &mon));
    CHECK(!unredir_top_qualifies(1, true, 1, 0, 1920, 1080, &mon));
    /* bypass=2 vetoes */
    CHECK(!unredir_top_qualifies(2, true, 0, 0, 1920, 1080, &mon));
}

/* Two monitors side by side: DP-2 1920x1080+0+0, HDMI-1 1920x1080+1920+0. */
static const unredir_zone two_mons[2] = {
    { 0, 0, 1920, 1080 }, { 1920, 0, 1920, 1080 } };

static void
test_per_monitor(void)
{
    const unredir_win game = { 1920, 0, 1920, 1080, true, 0 };
    const unredir_win half = { 1920, 0, 960, 1080, true, 0 };
    const unredir_win span = { 960, 0, 1920, 1080, true, 0 };
    const unredir_win both = { 0, 0, 3840, 1080, true, 0 };
    const unredir_win editor = { 100, 100, 800, 600, true, 0 };
    const unredir_win popup = { 3400, 40, 300, 200, true, 0 };
    const unredir_win argb_popup = { 3400, 40, 300, 200, false, 0 };
    unredir_zone zones[2];
    unredir_walk walk;
    const unredir_zone_spec spec = { 0, 40, 620, 360, true, false };

    zones[0] = unredir_zone_resolve(&spec, &two_mons[0]);
    zones[1] = unredir_zone_resolve(&spec, &two_mons[1]);

    /* covers monitor 2 of a 3840x1080 root; the editor on monitor 1 does not
     * change that */
    walk = (unredir_walk){0};
    CHECK(!unredir_walk_window(&walk, &editor, two_mons, 2, zones, 0));
    CHECK(unredir_walk_window(&walk, &game, two_mons, 2, zones, 0));
    /* half-covering monitor 2 */
    walk = (unredir_walk){0};
    CHECK(!unredir_walk_window(&walk, &half, two_mons, 2, zones, 0));
    /* spanning both monitors, covering neither */
    walk = (unredir_walk){0};
    CHECK(!unredir_walk_window(&walk, &span, two_mons, 2, zones, 0));
    /* covering the whole root covers each monitor */
    walk = (unredir_walk){0};
    CHECK(unredir_walk_window(&walk, &both, two_mons, 2, zones, 0));
    /* a popup above the game on monitor 2 makes it top there ... */
    walk = (unredir_walk){0};
    CHECK(!unredir_walk_window(&walk, &popup, two_mons, 2, zones, 0));
    CHECK(!unredir_walk_window(&walk, &game, two_mons, 2, zones, 0));
    /* ... unless it is solid and inside monitor 2's zone */
    walk = (unredir_walk){0};
    CHECK(!unredir_walk_window(&walk, &popup, two_mons, 2, zones, 2));
    CHECK(unredir_walk_window(&walk, &game, two_mons, 2, zones, 2));
    walk = (unredir_walk){0};
    CHECK(!unredir_walk_window(&walk, &argb_popup, two_mons, 2, zones, 2));
    CHECK(!unredir_walk_window(&walk, &game, two_mons, 2, zones, 2));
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

static void
test_allow_zone(void)
{
    /* 620x360-0+40: a top-right box, as XParseGeometry returns it */
    const unredir_zone_spec spec = { 0, 40, 620, 360, true, false };
    const unredir_zone_spec bottom = { -10, -20, 100, 50, true, true };
    unredir_zone z = unredir_zone_resolve(&spec, &two_mons[0]);
    unredir_zone b = unredir_zone_resolve(&bottom, &two_mons[0]);
    unredir_zone z2 = unredir_zone_resolve(&spec, &two_mons[1]);

    CHECK(z.x == 1300 && z.y == 40 && z.width == 620 && z.height == 360);
    CHECK(b.x == 1810 && b.y == 1010);
    /* per monitor: top-right of monitor 2 */
    CHECK(z2.x == 3220 && z2.y == 40 && z2.width == 620 && z2.height == 360);
    /* solid and fully inside */
    CHECK(unredir_zone_skips(true, &z, 1, 1300, 40, 620, 360));
    CHECK(unredir_zone_skips(true, &z, 1, 1500, 100, 300, 200));
    /* one pixel outside, on the left, top and right edges */
    CHECK(!unredir_zone_skips(true, &z, 1, 1299, 40, 300, 200));
    CHECK(!unredir_zone_skips(true, &z, 1, 1300, 39, 300, 200));
    CHECK(!unredir_zone_skips(true, &z, 1, 1621, 40, 300, 200));
    /* taller than the zone, starting in it: counts (a growing stack) */
    CHECK(unredir_zone_skips(true, &z, 1, 1300, 201, 300, 200));
    CHECK(unredir_zone_skips(true, &z, 1, 1300, 40, 620, 900));
    CHECK(unredir_zone_skips(true, &z, 1, 1300, 399, 620, 2000000000));
    /* wider than the zone: does not */
    CHECK(!unredir_zone_skips(true, &z, 1, 1300, 40, 621, 100));
    /* starts below the zone: does not */
    CHECK(!unredir_zone_skips(true, &z, 1, 1300, 400, 300, 200));
    /* see-through window inside still counts */
    CHECK(!unredir_zone_skips(false, &z, 1, 1500, 100, 300, 200));
    /* no zones */
    CHECK(!unredir_zone_skips(true, &z, 0, 1500, 100, 300, 200));
}

static void
test_companion(void)
{
    const unredir_zone_spec spec = { 0, 40, 620, 360, true, false };
    const unredir_win game = { 1920, 0, 1920, 1080, true, 0 };
    const unredir_win popup = { 3400, 100, 300, 200, true, 0 };
    const unredir_win argb_popup = { 3400, 100, 300, 200, false, 0 };
    const unredir_win outside = { 2400, 100, 300, 200, true, 0 };
    const unredir_win other_mon = { 1500, 100, 300, 200, true, 0 };
    unredir_zone zones[2];
    int m = unredir_covered_monitor(&game, two_mons, 2);

    zones[0] = unredir_zone_resolve(&spec, &two_mons[0]);
    zones[1] = unredir_zone_resolve(&spec, &two_mons[1]);
    CHECK(m == 1);
    /* the game's monitor's zone only */
    CHECK(unredir_companion_qualifies(&popup, &game, &zones[m], 1));
    CHECK(!unredir_companion_qualifies(&argb_popup, &game, &zones[m], 1));
    CHECK(!unredir_companion_qualifies(&outside, &game, &zones[m], 1));
    /* inside the zone of the other monitor */
    CHECK(!unredir_companion_qualifies(&other_mon, &game, &zones[m], 1));
    CHECK(unredir_covered_monitor(&other_mon, two_mons, 2) == -1);
}

static void
test_counts_solid(void)
{
    /* mode_solid, mode_argb, opaque, frame_opacity, allow_argb */
    CHECK(unredir_counts_solid(true, false, true, false, false));
    CHECK(!unredir_counts_solid(true, false, false, false, false));
    CHECK(!unredir_counts_solid(true, false, true, true, false));
    /* an opaque ARGB window counts only with --unredir-allow-argb */
    CHECK(!unredir_counts_solid(false, true, true, false, false));
    CHECK(unredir_counts_solid(false, true, true, false, true));
    /* ... and never below full window opacity or with frame opacity */
    CHECK(!unredir_counts_solid(false, true, false, false, true));
    CHECK(!unredir_counts_solid(false, true, true, true, true));
    /* a translucent non-ARGB window never counts */
    CHECK(!unredir_counts_solid(false, false, false, false, true));
}

static void
test_immediate_redirect(void)
{
    const unredir_zone_spec spec = { 0, 40, 620, 360, true, false };
    const unredir_win game = { 1920, 0, 1920, 1080, true, 0 };
    const unredir_win shrunk = { 1920, 0, 1800, 1000, true, 0 };
    const unredir_win popup = { 3400, 100, 300, 200, true, 0 };
    const unredir_win argb_popup = { 3400, 100, 300, 200, false, 0 };
    const unredir_win outside = { 2400, 100, 300, 200, true, 0 };
    const unredir_win other_mon = { 100, 100, 300, 200, false, 0 };
    unredir_zone zone = unredir_zone_resolve(&spec, &two_mons[1]);
    unredir_state s = { true, false, 0 };

    /* a window above that cannot be shown with the game: redirect at once */
    CHECK(unredir_blocks(&argb_popup, &game, &two_mons[1], &zone, 1));
    CHECK(unredir_blocks(&outside, &game, &two_mons[1], &zone, 1));
    CHECK(unredir_step(&s, false, 5000, 0) == UNREDIR_REDIRECT);
    /* ... also when a 1 s redirect is already pending */
    s = (unredir_state){ true, false, 0 };
    CHECK(unredir_step(&s, false, 5000, 1000) == UNREDIR_KEEP);
    CHECK(unredir_step(&s, false, 5100, 0) == UNREDIR_REDIRECT);
    /* a solid popup in the zone is a companion, not a blocker */
    CHECK(!unredir_blocks(&popup, &game, &two_mons[1], &zone, 1));
    CHECK(unredir_companion_qualifies(&popup, &game, &zone, 1));
    /* a tall stack starting in the zone is a companion; a wide one blocks */
    {
        const unredir_win tall = { 3400, 100, 300, 800, true, 0 };
        const unredir_win wide = { 3200, 100, 640, 200, true, 0 };
        CHECK(!unredir_blocks(&tall, &game, &two_mons[1], &zone, 1));
        CHECK(unredir_companion_qualifies(&tall, &game, &zone, 1));
        CHECK(unredir_blocks(&wide, &game, &two_mons[1], &zone, 1));
        CHECK(!unredir_companion_qualifies(&wide, &game, &zone, 1));
    }
    /* a window on the other monitor does not block */
    CHECK(!unredir_blocks(&other_mon, &game, &two_mons[1], &zone, 1));
    /* geometry change: no longer covers its monitor, so the 1 s delay holds */
    CHECK(unredir_covered_monitor(&shrunk, two_mons, 2) == -1);
    s = (unredir_state){ true, false, 0 };
    CHECK(unredir_step(&s, false, 5000, 1000) == UNREDIR_KEEP);
    CHECK(unredir_step(&s, false, 5999, 1000) == UNREDIR_KEEP);
    CHECK(unredir_step(&s, false, 6000, 1000) == UNREDIR_REDIRECT);
}

int
main(void)
{
    test_decision();
    test_covers();
    test_hysteresis();
    test_allow_zone();
    test_per_monitor();
    test_companion();
    test_counts_solid();
    test_immediate_redirect();
    if (failures) {
        fprintf(stderr, "%d unredir check(s) failed\n", failures);
        return 1;
    }
    puts("unredir tests passed");
    return 0;
}
