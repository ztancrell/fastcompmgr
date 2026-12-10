#pragma once

#include <stdbool.h>
#include <stdint.h>

/* How long the "should unredirect" condition must stay false before a
 * window is redirected again, so a brief notification or Alt-Tab does not
 * flicker. */
#define UNREDIR_DELAY_MS 1000

/* _NET_WM_BYPASS_COMPOSITOR values */
#define BYPASS_COMPOSITOR_NONE 0
#define BYPASS_COMPOSITOR_YES 1
#define BYPASS_COMPOSITOR_NO 2

typedef enum {
  UNREDIR_KEEP,
  UNREDIR_UNREDIRECT,
  UNREDIR_REDIRECT
} unredir_action;

typedef struct {
  bool unredirected;
  bool redirect_pending;
  int64_t redirect_at;
} unredir_state;

/* At most this many --unredir-allow-zone options. */
#define UNREDIR_MAX_ZONES 8
/* Monitors beyond this many are ignored. */
#define UNREDIR_MAX_MONITORS 16

/* A zone as XParseGeometry returned it: a negative offset anchors the zone
 * to the right or bottom edge of each monitor. */
typedef struct {
  int x, y, width, height;
  bool x_negative, y_negative;
} unredir_zone_spec;

/* A rectangle in root coordinates: a monitor or a resolved zone. */
typedef struct {
  int x, y, width, height;
} unredir_zone;

/* A painted window as the unredirect decision sees it; x, y, width, height
 * are its outer geometry (border included). */
typedef struct {
  int x, y, width, height;
  bool solid; /* see unredir_counts_solid */
  int bypass; /* _NET_WM_BYPASS_COMPOSITOR */
} unredir_win;

/* Which monitors already have their top window. */
typedef struct {
  bool claimed[UNREDIR_MAX_MONITORS];
} unredir_walk;

unredir_zone unredir_zone_resolve(const unredir_zone_spec *spec,
                                  const unredir_zone *monitor);

/* Does a window count as solid for the unredirect decision? It must be
 * fully opaque with no frame opacity, and either have no alpha channel or,
 * with allow_argb (--unredir-allow-argb), be a 32-bit ARGB window. */
bool unredir_counts_solid(bool mode_solid, bool mode_argb, bool opaque,
                          bool frame_opacity, bool allow_argb);

/* Should the unredirect check look past this window? True when it is solid
 * and lies in one of the zones: it starts inside the zone and fits the
 * zone's width; its height is unlimited. */
bool unredir_zone_skips(bool solid, const unredir_zone *zones, int nzones,
                        int x, int y, int width, int height);

/* Does a monitor's top window ask to be unredirected? */
bool unredir_top_qualifies(int bypass, bool opaque,
                           int x, int y, int width, int height,
                           const unredir_zone *monitor);

/* Feed the painted windows top to bottom, starting from a zeroed walk.
 * Returns true when this window is the top window of a monitor it covers
 * and qualifies there. */
bool unredir_walk_window(unredir_walk *walk, const unredir_win *w,
                         const unredir_zone *monitors, int nmonitors,
                         const unredir_zone *zones, int nzones);

/* Index of the first monitor the window covers, or -1. */
int unredir_covered_monitor(const unredir_win *w,
                            const unredir_zone *monitors, int nmonitors);

/* Does window c lie over all of window w? c stacked above w, unredirected,
 * hides w completely, so w's drawing never reaches the screen. */
bool unredir_win_covers(const unredir_win *c, const unredir_win *w);

/* May window p, stacked above the unredirected window g, be unredirected
 * along with it? True when p is solid, lies in one of the zones
 * (those of g's monitor, as unredir_zone_skips tests) and overlaps g. */
bool unredir_companion_qualifies(const unredir_win *p, const unredir_win *g,
                                 const unredir_zone *zones, int nzones);

/* Does window p, stacked above the unredirected window g, keep g from being
 * shown correctly? True when p lies on g's monitor, overlaps g and cannot be
 * unredirected with it (not solid, or in no zone of that monitor);
 * g must then be composited again at once. */
bool unredir_blocks(const unredir_win *p, const unredir_win *g,
                    const unredir_zone *monitor,
                    const unredir_zone *zones, int nzones);

/* Feed the current decision; returns what the caller must do now. A delay
 * of 0 redirects at once, also when a longer delay is already pending. */
unredir_action unredir_step(unredir_state *s, bool want, int64_t now_ms,
                            int delay_ms);

/* Milliseconds until a pending redirect is due, or -1 if none. */
int unredir_timeout(const unredir_state *s, int64_t now_ms);
