#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Vblank-driven paint pacing (X Present NotifyMSC). Pure logic: the caller
 * owns the clock and the X requests. */

/* With a notify pending, no event for this many fallback intervals means the
 * vblank is not coming (monitor off, DPMS, VT switch): paint on the timer. */
#define PACE_WATCHDOG_INTERVALS 2

typedef enum {
  PACE_IDLE,     /* nothing to paint: arm nothing, no wakeup */
  PACE_PAINT,    /* paint now */
  PACE_ARM,      /* ask for the next vblank (last_msc + 1), then hold */
  PACE_QUERY,    /* last_msc is stale: ask for the current msc, then hold */
  PACE_HOLD,     /* a notify is pending: wait for it */
  PACE_WATCHDOG  /* the pending notify is overdue: paint on the timer */
} pace_action;

typedef struct {
  bool painted_since_vblank;
  bool notify_pending;
  bool notify_is_query;    /* the pending notify only reads the msc */
  uint32_t notify_serial;  /* serial of the pending notify */
  uint32_t next_serial;
  uint64_t last_msc;       /* msc of the last event */
  int64_t last_msc_ms;     /* when last_msc was read */
  int64_t last_paint_ms;
  int64_t armed_ms;        /* when the pending notify was sent */
} pace_state;

/* What to do now. wants: something is dirty or a fade is running.
 * interval_ms: the fallback paint interval (one refresh, rounded up). */
pace_action pace_decide(const pace_state *s, bool wants, int64_t now,
                        int interval_ms);

/* How long poll() may sleep for pacing; -1 = no limit. */
int pace_timeout(const pace_state *s, bool wants, int64_t now,
                 int interval_ms);

/* A paint was submitted. */
void pace_painted(pace_state *s, int64_t now);

/* A notify is about to be sent (PACE_ARM or PACE_QUERY). Returns its serial
 * and stores the target msc for XPresentNotifyMSC in *target_msc. */
uint32_t pace_arm(pace_state *s, bool query, int64_t now,
                  uint64_t *target_msc);

/* A PresentCompleteNotify (kind NotifyMSC) arrived. Returns true when it is
 * the vblank that was waited for; false for a query reply or a stale serial. */
bool pace_event(pace_state *s, uint32_t serial, uint64_t msc, int64_t now);

/* The watchdog painted: give up on the pending notify. */
void pace_abandon(pace_state *s);
