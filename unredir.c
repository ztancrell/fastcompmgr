#include <limits.h>

#include "unredir.h"

bool
unredir_top_qualifies(int bypass, bool opaque,
                      int x, int y, int width, int height,
                      const unredir_zone *monitor) {
  bool covers;

  if (bypass == BYPASS_COMPOSITOR_NO) return false;
  covers = x <= monitor->x && y <= monitor->y
    && (int64_t)x + width >= (int64_t)monitor->x + monitor->width
    && (int64_t)y + height >= (int64_t)monitor->y + monitor->height;
  if (!covers) return false;
  return bypass == BYPASS_COMPOSITOR_YES || opaque;
}

unredir_zone
unredir_zone_resolve(const unredir_zone_spec *spec,
                     const unredir_zone *monitor) {
  unredir_zone z = { monitor->x + spec->x, monitor->y + spec->y,
                     spec->width, spec->height };

  /* XParseGeometry gives "-0" as 0 and "-40" as -40 with the flag set. */
  if (spec->x_negative)
    z.x = monitor->x + monitor->width + spec->x - spec->width;
  if (spec->y_negative)
    z.y = monitor->y + monitor->height + spec->y - spec->height;
  return z;
}

bool
unredir_counts_solid(bool mode_solid, bool mode_argb, bool opaque,
                     bool frame_opacity, bool allow_argb) {
  if (!opaque || frame_opacity) return false;
  return mode_solid || (allow_argb && mode_argb);
}

bool
unredir_zone_skips(bool solid, const unredir_zone *zones, int nzones,
                   int x, int y, int width, int height) {
  int i;

  if (!solid) return false;
  for (i = 0; i < nzones; i++) {
    const unredir_zone *z = &zones[i];
    /* starts in the zone and fits its width; the height is unlimited, so a
     * notification stack that grows downward still counts */
    if (x >= z->x && y >= z->y
        && (int64_t)y < (int64_t)z->y + z->height
        && (int64_t)x + width <= (int64_t)z->x + z->width) return true;
  }
  return false;
}

bool
unredir_walk_window(unredir_walk *walk, const unredir_win *w,
                    const unredir_zone *monitors, int nmonitors,
                    const unredir_zone *zones, int nzones) {
  bool want = false;
  int m;

  if (unredir_zone_skips(w->solid, zones, nzones,
                         w->x, w->y, w->width, w->height)) return false;
  if (nmonitors > UNREDIR_MAX_MONITORS) nmonitors = UNREDIR_MAX_MONITORS;
  for (m = 0; m < nmonitors; m++) {
    const unredir_zone *mon = &monitors[m];
    if (walk->claimed[m]) continue;
    /* only monitors this window intersects */
    if ((int64_t)w->x + w->width <= mon->x
        || (int64_t)w->y + w->height <= mon->y
        || w->x >= (int64_t)mon->x + mon->width
        || w->y >= (int64_t)mon->y + mon->height) continue;
    walk->claimed[m] = true;
    if (unredir_top_qualifies(w->bypass, w->solid,
                              w->x, w->y, w->width, w->height, mon))
      want = true;
  }
  return want;
}

bool
unredir_win_covers(const unredir_win *c, const unredir_win *w) {
  return c->x <= w->x && c->y <= w->y
    && (int64_t)c->x + c->width >= (int64_t)w->x + w->width
    && (int64_t)c->y + c->height >= (int64_t)w->y + w->height;
}

int
unredir_covered_monitor(const unredir_win *w,
                        const unredir_zone *monitors, int nmonitors) {
  int m;

  for (m = 0; m < nmonitors; m++) {
    const unredir_zone *mon = &monitors[m];
    if (w->x <= mon->x && w->y <= mon->y
        && (int64_t)w->x + w->width >= (int64_t)mon->x + mon->width
        && (int64_t)w->y + w->height >= (int64_t)mon->y + mon->height)
      return m;
  }
  return -1;
}

static bool
rects_overlap(int ax, int ay, int aw, int ah, int bx, int by, int bw, int bh) {
  return (int64_t)ax + aw > bx && (int64_t)ay + ah > by
    && ax < (int64_t)bx + bw && ay < (int64_t)by + bh;
}

bool
unredir_companion_qualifies(const unredir_win *p, const unredir_win *g,
                            const unredir_zone *zones, int nzones) {
  return rects_overlap(p->x, p->y, p->width, p->height,
                       g->x, g->y, g->width, g->height)
    && unredir_zone_skips(p->solid, zones, nzones,
                          p->x, p->y, p->width, p->height);
}

bool
unredir_blocks(const unredir_win *p, const unredir_win *g,
               const unredir_zone *monitor,
               const unredir_zone *zones, int nzones) {
  return rects_overlap(p->x, p->y, p->width, p->height,
                       monitor->x, monitor->y, monitor->width, monitor->height)
    && rects_overlap(p->x, p->y, p->width, p->height,
                     g->x, g->y, g->width, g->height)
    && !unredir_zone_skips(p->solid, zones, nzones,
                           p->x, p->y, p->width, p->height);
}

unredir_action
unredir_step(unredir_state *s, bool want, int64_t now_ms, int delay_ms) {
  if (want) {
    s->redirect_pending = false;
    if (s->unredirected) return UNREDIR_KEEP;
    s->unredirected = true;
    return UNREDIR_UNREDIRECT;
  }
  if (!s->unredirected) return UNREDIR_KEEP;
  /* a shorter delay (0: at once) overrides a pending, later deadline */
  if (!s->redirect_pending || now_ms + delay_ms < s->redirect_at) {
    s->redirect_pending = true;
    s->redirect_at = now_ms + delay_ms;
  }
  if (now_ms < s->redirect_at) return UNREDIR_KEEP;
  s->redirect_pending = false;
  s->unredirected = false;
  return UNREDIR_REDIRECT;
}

int
unredir_timeout(const unredir_state *s, int64_t now_ms) {
  int64_t remaining;

  if (!s->unredirected || !s->redirect_pending) return -1;
  remaining = s->redirect_at - now_ms;
  if (remaining <= 0) return 0;
  return remaining > INT_MAX ? INT_MAX : (int)remaining;
}
