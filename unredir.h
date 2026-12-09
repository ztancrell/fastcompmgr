#pragma once

#include <stdbool.h>
#include <stdint.h>

/* How long the "should unredirect" condition must stay false before the
 * screen is redirected again, so a brief notification or Alt-Tab does not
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

/* Does the topmost viewable window ask for the screen to be unredirected?
 * x, y, width, height are its outer geometry (border included). */
bool unredir_top_qualifies(int bypass, bool opaque,
                           int x, int y, int width, int height,
                           int root_width, int root_height);

/* Feed the current decision; returns what the caller must do now. */
unredir_action unredir_step(unredir_state *s, bool want, int64_t now_ms,
                            int delay_ms);

/* Milliseconds until a pending redirect is due, or -1 if none. */
int unredir_timeout(const unredir_state *s, int64_t now_ms);
