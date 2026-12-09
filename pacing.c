#include "pacing.h"

#include <limits.h>

pace_action
pace_decide(const pace_state *s, bool wants, int64_t now, int interval_ms)
{
  if (!wants) return PACE_IDLE;
  if (s->notify_pending) {
    if (now - s->armed_ms >= (int64_t)PACE_WATCHDOG_INTERVALS * interval_ms)
      return PACE_WATCHDOG;
    return PACE_HOLD;
  }
  /* No paint since the last vblank, or the last paint is at least one
   * refresh old so a vblank has passed unseen (nothing was armed while
   * idle): the first change paints at once. */
  if (!s->painted_since_vblank || now - s->last_paint_ms >= interval_ms)
    return PACE_PAINT;
  /* last_msc + 1 is only the next vblank while last_msc is fresh; a target
   * in the past completes at once and would allow a second paint. */
  if (now - s->last_msc_ms < interval_ms) return PACE_ARM;
  return PACE_QUERY;
}

int
pace_timeout(const pace_state *s, bool wants, int64_t now, int interval_ms)
{
  int64_t remaining;

  switch (pace_decide(s, wants, now, interval_ms)) {
    case PACE_IDLE:
      return -1;
    case PACE_HOLD:
      remaining = s->armed_ms
        + (int64_t)PACE_WATCHDOG_INTERVALS * interval_ms - now;
      return remaining > INT_MAX ? INT_MAX : (int)remaining;
    default:
      return 0;
  }
}

void
pace_painted(pace_state *s, int64_t now)
{
  s->painted_since_vblank = true;
  s->last_paint_ms = now;
}

uint32_t
pace_arm(pace_state *s, bool query, int64_t now, uint64_t *target_msc)
{
  s->notify_pending = true;
  s->notify_is_query = query;
  s->notify_serial = ++s->next_serial;
  s->armed_ms = now;
  /* target 0 is never in the future: the server answers with the current
   * msc right away */
  *target_msc = query ? 0 : s->last_msc + 1;
  return s->notify_serial;
}

bool
pace_event(pace_state *s, uint32_t serial, uint64_t msc, int64_t now)
{
  bool query;

  if (!s->notify_pending || serial != s->notify_serial) return false;
  query = s->notify_is_query;
  s->notify_pending = false;
  s->last_msc = msc;
  s->last_msc_ms = now;
  if (query) return false;
  s->painted_since_vblank = false;
  return true;
}

void
pace_abandon(pace_state *s)
{
  s->notify_pending = false;
}
