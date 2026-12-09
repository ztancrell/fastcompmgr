#include <limits.h>

#include "unredir.h"

bool
unredir_top_qualifies(int bypass, bool opaque,
                      int x, int y, int width, int height,
                      int root_width, int root_height) {
  bool covers;

  if (bypass == BYPASS_COMPOSITOR_NO) return false;
  covers = x <= 0 && y <= 0
    && (int64_t)x + width >= root_width
    && (int64_t)y + height >= root_height;
  if (!covers) return false;
  return bypass == BYPASS_COMPOSITOR_YES || opaque;
}

unredir_zone
unredir_zone_resolve(const unredir_zone_spec *spec,
                     int root_width, int root_height) {
  unredir_zone z = { spec->x, spec->y, spec->width, spec->height };

  /* XParseGeometry gives "-0" as 0 and "-40" as -40 with the flag set. */
  if (spec->x_negative) z.x = root_width + spec->x - spec->width;
  if (spec->y_negative) z.y = root_height + spec->y - spec->height;
  return z;
}

bool
unredir_zone_skips(bool solid, const unredir_zone *zones, int nzones,
                   int x, int y, int width, int height) {
  int i;

  if (!solid) return false;
  for (i = 0; i < nzones; i++) {
    const unredir_zone *z = &zones[i];
    if (x >= z->x && y >= z->y
        && (int64_t)x + width <= (int64_t)z->x + z->width
        && (int64_t)y + height <= (int64_t)z->y + z->height) return true;
  }
  return false;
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
  if (!s->redirect_pending) {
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
