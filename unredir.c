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
