/*
 * fastcompmgr - a _fast_ compositor for X11
 *
 * based on xcompmgr - copyright (c) 2003, keith packard
 *                                   2008, Dana Jansens
 *          compton                  2011, Christopher Jeffrey
 *          fastcompmgr              2023, Tycho Kirchner
 *
 * copyright (c) 2023, Tycho Kirchner
 * See LICENSE for more information.
 *
 */

#include <assert.h>
#include <errno.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include <sys/poll.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include <getopt.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xrender.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/Xpresent.h>
#include <X11/extensions/shape.h>

#include "cm-global.h"
#include "cm-event.h"
#include "cm-root.h"
#include "cm-util.h"
#include "cm-window.h"
#include "comp_rect.h"
#include "pacing.h"
#include "ringbuffer.h"
#include "unredir.h"


typedef struct _ignore {
  struct _ignore *next;
  unsigned long sequence;
} ignore;


typedef struct _conv {
  int size;
  double *data;
} conv;

typedef struct _fade {
  struct _fade *next;
  win *w;
  double cur;
  double finish;
  double step;
  void (*callback) (Display *dpy, win *w);
  Display *dpy;
} fade;

fade *fades;
Display *dpy;
Picture black_picture;
Picture cshadow_picture;
Picture root_tile;
XserverRegion all_damage;
/* Bounding box of all_damage, client side, so paint_all can skip windows
 * that miss it without a round trip; DAMAGE_BOUNDS_ALL when not known. */
#define DAMAGE_BOUNDS_ALL ((CompRect){ INT_MIN / 2, INT_MIN / 2, INT_MAX / 2, INT_MAX / 2, 0, 0 })
static CompRect g_damage_bounds;
XserverRegion g_xregion_tmp;
XserverRegion screen_damage;
int g_paint_interval_ms;
int64_t g_last_paint_ms = 0;
Bool all_damage_is_dirty;
Bool clip_changed;
#if HAS_NAME_WINDOW_PIXMAP
Bool has_name_pixmap;
#endif
int xfixes_event, xfixes_error;
int damage_event, damage_error;
int composite_event, composite_error;
int render_event, render_error;
int shape_event, shape_error;
Bool synchronize;
Bool has_shape;
Bool print_stats;
int composite_opcode;
static Bool unredir_fullscreen;
static Bool unredir_allow_argb;
static int g_unredir_count; /* windows unredirected right now */
static Bool g_unredir_check_needed; /* an event may have changed the decision */
static Bool g_damage_pending; /* some window has damage_pending set */
static unredir_zone_spec g_unredir_zone_specs[UNREDIR_MAX_ZONES];
static int g_unredir_nspecs;
/* each zone spec resolved on each monitor */
static unredir_zone g_unredir_zones[UNREDIR_MAX_ZONES * UNREDIR_MAX_MONITORS];
static int g_unredir_nzones;
static unredir_zone g_monitors[UNREDIR_MAX_MONITORS];
static int g_nmonitors;
static int g_randr_event = -1; /* RandR event base, set only with --unredir-fullscreen */
static Bool g_paint_ignore_region_is_dirty = True;
/* Paints follow the vblank (Present NotifyMSC on the root window); without
 * the Present extension they follow the g_paint_interval_ms timer. */
static Bool g_vblank_pacing;
static int g_present_opcode;
static pace_state g_pace;
static uint64_t stats_events, stats_damage_events, stats_paints;
static uint64_t stats_vblanks, stats_vblank_paints, stats_first_paints;
static uint64_t stats_timer_paints;
static uint64_t stats_shadow_windows, stats_submit_ms;
static uint64_t stats_hidden_damage, stats_skipped_windows, stats_direct_paints;
static int64_t stats_started_ms;

Atom win_type[NUM_WINTYPES];
double win_type_opacity[NUM_WINTYPES];
Bool win_type_shadow[NUM_WINTYPES];
Bool win_type_fade[NUM_WINTYPES];

#define REGISTER_PROP "_NET_WM_CM_S"

#define OPAQUE 0xffffffff
/* XRender draws at 8-bit alpha, so any opacity with a top byte of 0xff is
 * drawn fully opaque; dunst's transparency=0 sets 0xffffffa0. */
#define OPACITY_IS_OPAQUE(o) ((((o) >> 24) & 0xff) == 0xff)

conv *gaussian_map;

#define WINDOW_SOLID 0
#define WINDOW_TRANS 1
#define WINDOW_ARGB 2

#ifndef DEBUG_REPAINT
#define DEBUG_REPAINT 0
#endif
#ifndef DEBUG_EVENTS
#define DEBUG_EVENTS 0
#endif
#ifndef MONITOR_REPAINT
#define MONITOR_REPAINT 0
#endif

/* Do not let a continuous Damage event stream postpone a due repaint
 * indefinitely.  This is a fairness bound, not a drop policy: every queued
 * event is still processed in order. */
#define EVENT_BATCH_MAX 128

/* Bounds on what any X client can make us do.  A WM_STATE client sits one or
 * two levels below its frame, and the first known window type wins. */
#define MAX_CLIENT_DEPTH 8
/* lean: determine_wintype checks at most MAX_WINTYPE_CHILDREN children per
 * window and MAX_WINTYPE_NODES windows per lookup, so a window with thousands
 * of untyped children, or a deep wide tree of them, costs a bounded walk.
 * Real toplevels have a few children; a type set on a window past either cap
 * is missed and the window gets the default type. */
#define MAX_WINTYPE_CHILDREN 64
#define MAX_WINTYPE_NODES 256
#define MAX_WINTYPE_ATOMS 32
#define MAX_EXPOSE_RECTS 256

static void
determine_mode(Display *dpy, win *w);

static void
destroy_win(Display *dpy, Window id, Bool fade);
static bool
is_gtk_frame_extent(Display *dpy, Window w);

static double
get_opacity_percent(Display *dpy, win *w);
static void
do_configure_win(Display *dpy, win* w);
static void
set_paint_ignore_region_dirty(void);

static XserverRegion
win_extents(Display *dpy, win *w);
static bool shadow_should_render(shadowtype t);
static double
win_shadow_opacity(const win *w);
static int
shadow_level(double opacity);
static void
invalidate_shadow(Display *dpy, win *w);
static void
add_damage(Display *dpy, XserverRegion damage);
static void
add_extents_damage(Display *dpy, win *w);
static void
report_stats(void);
static void
update_unredir_layout(void);
static void
unredir_drop_win(Display *dpy, win *w, Bool exists);
static bool
win_unredir_covered(win *w);
static void
unredir_unpark_win(Display *dpy, win *w);

int shadow_radius = 12;
int shadow_offset_x = -15;
int shadow_offset_y = -15;
double shadow_opacity = .75;

double fade_in_step = 0.028;
double fade_out_step = 0.03;
int fade_delta = 10;
int64_t fade_time = 0;
Bool fade_trans = False;

double inactive_opacity = 0;
double frame_opacity = 0;

#define INACTIVE_OPACITY \
(unsigned long)((double)inactive_opacity * OPAQUE)

#define IS_NORMAL_WIN(w) \
((w) && ((w)->window_type == WINTYPE_NORMAL \
         || (w)->window_type == WINTYPE_UTILITY))

#define HAS_FRAME_OPACITY(w) (frame_opacity && (w)->top_width)

/* For shadow precomputation */
int Gsize = -1;
unsigned char *shadow_corner = NULL;
unsigned char *shadow_top = NULL;


fade *
find_fade(win *w) {
  fade *f;

  for (f = fades; f; f = f->next) {
    if (f->w == w) return f;
  }

  return 0;
}

void
dequeue_fade(Display *dpy, fade *f) {
  fade **prev;

  for (prev = &fades; *prev; prev = &(*prev)->next) {
    if (*prev == f) {
      *prev = f->next;
      if (f->callback) {
        (*f->callback)(dpy, f->w);
      }
      free(f);
      break;
    }
  }
}

void
cleanup_fade(Display *dpy, win *w) {
  fade *f = find_fade (w);
  if (f) {
    dequeue_fade(dpy, f);
  }
}

void
enqueue_fade(Display *dpy, fade *f) {
  if (!fades) {
    fade_time = get_time_in_milliseconds() + fade_delta;
  }
  f->next = fades;
  fades = f;
}

static void
set_fade(Display *dpy, win *w, double start,
         double finish, double step,
         void(*callback) (Display *dpy, win *w),
         Bool exec_callback, Bool override) {
  fade *f;

  f = find_fade(w);
  if (!f) {
    f = malloc(sizeof(fade));
    if (!f) return;
    f->next = 0;
    f->w = w;
    f->cur = start;
    enqueue_fade(dpy, f);
  } else if (!override) {
    return;
  } else {
    if (exec_callback && f->callback) {
      (*f->callback)(dpy, f->w);
    }
  }

  if (finish < 0) finish = 0;
  if (finish > 1) finish = 1;
  f->finish = finish;

  if (f->cur < finish) {
    f->step = step;
  } else if (f->cur > finish) {
    f->step = -step;
  } else {
    f->step = 0;
  }

  f->callback = callback;
  w->opacity = f->cur * OPAQUE;

#if 0
  printf("set_fade start %g step %g\n", f->cur, f->step);
#endif

  determine_mode(dpy, w);

  invalidate_shadow(dpy, w);

  /* fading windows need to be drawn, mark
     them as damaged.  when a window maps,
     if it tries to fade in but it already
     at the right opacity (map/unmap/map fast)
     then it will never get drawn without this
     until it repaints */
  w->damaged = 1;
}

int
fade_timeout(void) {
  int64_t now;
  int64_t delta;

  if (!fades) return -1;

  now = get_time_in_milliseconds();
  delta = fade_time - now;

  if (delta < 0) delta = 0;
/* printf("timeout %d\n", delta); */

  return delta > INT_MAX ? INT_MAX : (int)delta;
}

void
run_fades(Display *dpy) {
  int64_t now = get_time_in_milliseconds();
  fade *next = fades;
  int64_t steps;
  Bool need_dequeue;

#if 0
  printf("run fades\n");
#endif

  if (fade_time - now > 0) return;
  steps = 1 + (now - fade_time) / fade_delta;

  while (next) {
    fade *f = next;
    win *w = f->w;
    next = f->next;

    f->cur += f->step * steps;
    if (f->cur >= 1) {
      f->cur = 1;
    } else if (f->cur < 0) {
      f->cur = 0;
    }

#if 0
    printf("opacity now %g\n", f->cur);
#endif

    w->opacity = f->cur * OPAQUE;
    need_dequeue = False;
    if (f->step > 0) {
      if (f->cur >= f->finish) {
        w->opacity = f->finish * OPAQUE;
        need_dequeue = True;
      }
    } else {
      if (f->cur <= f->finish) {
        w->opacity = f->finish * OPAQUE;
        need_dequeue = True;
      }
    }

    determine_mode(dpy, w);

    /* Rebuild the shadow (a CPU blur for a small window) only when its
     * opacity step changes, and on the last step so it ends exact; a window
     * without a shadow needs none. determine_mode damaged the extents. */
    if (w->shadow_type == SHADOW_UNKNOWN || need_dequeue
        || (shadow_should_render(w->shadow_type)
            && (!(w->shadow_9patch || w->shadow)
                || shadow_level(win_shadow_opacity(w)) != w->shadow_opacity_int)))
      invalidate_shadow(dpy, w);

    /* Must do this last as it might
       destroy f->w in callbacks */
    if (need_dequeue) dequeue_fade(dpy, f);
  }

  fade_time = now + fade_delta;
}

static double
gaussian(double r, double x, double y) {
  return ((1 / (sqrt(2 * M_PI * r))) *
      exp((- (x * x + y * y)) / (2 * r * r)));
}


static conv *
make_gaussian_map(Display *dpy, double r) {
  conv *c;
  int size = ((int) ceil((r * 3)) + 1) & ~1;
  int center = size / 2;
  int x, y;
  double t;
  double g;

  c = malloc(sizeof(conv) + size * size * sizeof(double));
  if (!c) return NULL;
  c->size = size;
  c->data = (double *) (c + 1);
  t = 0.0;

  for (y = 0; y < size; y++) {
    for (x = 0; x < size; x++) {
      g = gaussian(r, (double) (x - center), (double) (y - center));
      t += g;
      c->data[y * size + x] = g;
    }
  }

/*  printf("gaussian total %f\n", t); */

  for (y = 0; y < size; y++) {
    for (x = 0; x < size; x++) {
      c->data[y * size + x] /= t;
    }
  }

  return c;
}

/*
 * A picture will help
 *
 *      -center   0                width  width+center
 *  -center +-----+-------------------+-----+
 *          |     |                   |     |
 *          |     |                   |     |
 *        0 +-----+-------------------+-----+
 *          |     |                   |     |
 *          |     |                   |     |
 *          |     |                   |     |
 *   height +-----+-------------------+-----+
 *          |     |                   |     |
 * height+  |     |                   |     |
 *  center  +-----+-------------------+-----+
 */

static unsigned char
sum_gaussian(conv *map, double opacity,
             int x, int y, int width, int height) {
  int fx, fy;
  double *g_data;
  double *g_line = map->data;
  int g_size = map->size;
  int center = g_size / 2;
  int fx_start, fx_end;
  int fy_start, fy_end;
  double v;

  /*
   * Compute set of filter values which are "in range",
   * that's the set with:
   *    0 <= x + (fx-center) && x + (fx-center) < width &&
   *  0 <= y + (fy-center) && y + (fy-center) < height
   *
   *  0 <= x + (fx - center)    x + fx - center < width
   *  center - x <= fx    fx < width + center - x
   */

  fx_start = center - x;
  if (fx_start < 0) fx_start = 0;
  fx_end = width + center - x;
  if (fx_end > g_size) fx_end = g_size;

  fy_start = center - y;
  if (fy_start < 0) fy_start = 0;
  fy_end = height + center - y;
  if (fy_end > g_size) fy_end = g_size;

  g_line = g_line + fy_start * g_size + fx_start;

  v = 0;

  for (fy = fy_start; fy < fy_end; fy++) {
    g_data = g_line;
    g_line += g_size;

    for (fx = fx_start; fx < fx_end; fx++) {
      v += *g_data++;
    }
  }

  if (v > 1) v = 1;

  return ((unsigned char) (v * opacity * 255.0));
}

/* precompute shadow corners and sides
   to save time for large windows */
static void
presum_gaussian(conv *map) {
  int center = map->size/2;
  int opacity, x, y;

  Gsize = map->size;

  if (shadow_corner) free((void *)shadow_corner);
  if (shadow_top) free((void *)shadow_top);

  shadow_corner = (unsigned char *)(malloc((Gsize + 1) * (Gsize + 1) * 26));
  shadow_top = (unsigned char *)(malloc((Gsize + 1) * 26));
  if (!shadow_corner || !shadow_top) {
    free(shadow_corner);
    free(shadow_top);
    shadow_corner = NULL;
    shadow_top = NULL;
    Gsize = 0;
    return;
  }

  for (x = 0; x <= Gsize; x++) {
    shadow_top[25 * (Gsize + 1) + x] =
      sum_gaussian(map, 1, x - center, center, Gsize * 2, Gsize * 2);

    for (opacity = 0; opacity < 25; opacity++) {
      shadow_top[opacity * (Gsize + 1) + x] =
        shadow_top[25 * (Gsize + 1) + x] * opacity / 25;
    }

    for (y = 0; y <= x; y++) {
      shadow_corner[25 * (Gsize + 1) * (Gsize + 1) + y * (Gsize + 1) + x]
        = sum_gaussian(map, 1, x - center, y - center, Gsize * 2, Gsize * 2);
      shadow_corner[25 * (Gsize + 1) * (Gsize + 1) + x * (Gsize + 1) + y]
        = shadow_corner[25 * (Gsize + 1) * (Gsize + 1) + y * (Gsize + 1) + x];

      for (opacity = 0; opacity < 25; opacity++) {
        shadow_corner[opacity * (Gsize + 1) * (Gsize + 1)
                      + y * (Gsize + 1) + x]
          = shadow_corner[opacity * (Gsize + 1) * (Gsize + 1)
                          + x * (Gsize + 1) + y]
          = shadow_corner[25 * (Gsize + 1) * (Gsize + 1)
                          + y * (Gsize + 1) + x] * opacity / 25;
      }
    }
  }
}

/// Make that part of the shadow transparent that is immediately below its window
static void make_transparent_shadowcenter(int width, int height, int swidth, int sheight,
                                          unsigned char *data){
  int ylimit;
  int x, y;
  int x_diff;

  if(shadow_offset_x < 0){
    x = -shadow_offset_x;
    if(swidth - x < width){
      x_diff = swidth-x;
    } else {
      x_diff = width;
    }
  } else {
    x = 0;
    x_diff = width - shadow_offset_x;
  }

  if(shadow_offset_y < 0){
    y = -shadow_offset_y;
    if(sheight - y < height){
      ylimit = sheight;
    } else {
      ylimit = height + y;
    }
  } else {
    y = 0;
    ylimit = height - shadow_offset_y;
  }

  if(likely(x_diff > 0)){
    assert(y >=0);
    assert(ylimit <= sheight);
    assert(x >=0 && x < swidth);
    assert(x+x_diff <= swidth);
    for(; y < ylimit ; y++){
      memset(&data[y * swidth + x], 0, x_diff);
    }
  }
}

static XImage *
make_shadow(Display *dpy, double opacity,
            int width, int height, shadowtype shadow_type) {
  XImage *ximage;
  unsigned char *data;
  int gsize = gaussian_map->size;
  int ylimit, xlimit;
  int swidth, sheight;
  int center = gsize / 2;
  int x, y;
  unsigned char d;
  int x_diff;
  int opacity_int = (int)(opacity * 25);
  size_t shadow_size;

  if (width < 0 || height < 0 || gsize < 0
      || width > INT_MAX - gsize || height > INT_MAX - gsize) return 0;
  swidth = width + gsize;
  sheight = height + gsize;
  shadow_size = (size_t)swidth * (size_t)sheight;

  data = malloc(shadow_size);
  if (!data) return 0;

  ximage = XCreateImage(
    dpy, DefaultVisual(dpy, DefaultScreen(dpy)), 8,
    ZPixmap, 0, (char *) data, swidth, sheight, 8,
    swidth * sizeof(unsigned char));

  if (!ximage) {
    free(data);
    return 0;
  }

  /*
   * Build the gaussian in sections
   */

  /*
   * center (fill the complete data array)
   */

  if (Gsize > 0) {
    d = shadow_top[opacity_int * (Gsize + 1) + Gsize];
  } else {
    d = sum_gaussian(gaussian_map,
      opacity, center, center, width, height);
  }

  memset(data, d, shadow_size);

  /*
   * corners
   */

  ylimit = gsize;
  if (ylimit > sheight / 2) ylimit = (sheight + 1) / 2;

  xlimit = gsize;
  if (xlimit > swidth / 2) xlimit = (swidth + 1) / 2;

  for (y = 0; y < ylimit; y++)
    for (x = 0; x < xlimit; x++) {
      if (xlimit == Gsize && ylimit == Gsize) {
        d = shadow_corner[opacity_int * (Gsize + 1) * (Gsize + 1)
                          + y * (Gsize + 1) + x];
      } else {
        d = sum_gaussian(gaussian_map,
          opacity, x - center, y - center, width, height);
      }
      data[y * swidth + x] = d;
      data[(sheight - y - 1) * swidth + x] = d;
      data[(sheight - y - 1) * swidth + (swidth - x - 1)] = d;
      data[y * swidth + (swidth - x - 1)] = d;
    }

  /*
   * top/bottom
   */

  x_diff = swidth - (gsize * 2);
  if (x_diff > 0 && ylimit > 0) {
    for (y = 0; y < ylimit; y++) {
      if (ylimit == Gsize) {
        d = shadow_top[opacity_int * (Gsize + 1) + y];
      } else {
        d = sum_gaussian(gaussian_map,
          opacity, center, y - center, width, height);
      }
      memset(&data[y * swidth + gsize], d, x_diff);
      memset(&data[(sheight - y - 1) * swidth + gsize], d, x_diff);
    }
  }

  /*
   * sides
   */

  for (x = 0; x < xlimit; x++) {
    if (xlimit == Gsize) {
      d = shadow_top[opacity_int * (Gsize + 1) + x];
    } else {
      d = sum_gaussian(gaussian_map,
        opacity, x - center, center, width, height);
    }
    for (y = gsize; y < sheight - gsize; y++) {
      data[y * swidth + x] = d;
      data[y * swidth + (swidth - x - 1)] = d;
    }
  }

  switch (shadow_type) {
  case SHADOW_UNKNOWN:
  case SHADOW_NO: assert(false);
  case SHADOW_FULL: break;
  case SHADOW_NOCENTER:
    make_transparent_shadowcenter(width, height, swidth, sheight, data);
  }
  return ximage;
}

static Picture
shadow_picture(Display *dpy, double opacity, shadowtype shadow_type,
               int width, int height, int *wp, int *hp) {
  XImage *shadowImage;
  Pixmap shadowPixmap;
  Picture shadow_picture;
  GC gc;

  shadowImage = make_shadow(dpy, opacity, width, height, shadow_type);
  if (!shadowImage) return None;

  shadowPixmap = XCreatePixmap(dpy, root,
    shadowImage->width, shadowImage->height, 8);

  if (!shadowPixmap) {
    XDestroyImage(shadowImage);
    return None;
  }

  shadow_picture = XRenderCreatePicture(dpy, shadowPixmap,
    XRenderFindStandardFormat(dpy, PictStandardA8), 0, 0);
  if (!shadow_picture) {
    XDestroyImage(shadowImage);
    XFreePixmap(dpy, shadowPixmap);
    return None;
  }

  gc = XCreateGC(dpy, shadowPixmap, 0, 0);
  if (!gc) {
    XDestroyImage(shadowImage);
    XFreePixmap(dpy, shadowPixmap);
    XRenderFreePicture(dpy, shadow_picture);
    return None;
  }

  XPutImage(
    dpy, shadowPixmap, gc, shadowImage, 0, 0, 0, 0,
    shadowImage->width, shadowImage->height);

  *wp = shadowImage->width;
  *hp = shadowImage->height;
  XFreeGC(dpy, gc);
  XDestroyImage(shadowImage);
  XFreePixmap(dpy, shadowPixmap);

  return shadow_picture;
}

Picture
solid_picture(Display *dpy, Bool argb, double a,
              double r, double g, double b) {
  Pixmap pixmap;
  Picture picture;
  XRenderPictureAttributes pa;
  XRenderColor c;

  pixmap = XCreatePixmap(dpy, root, 1, 1, argb ? 32 : 8);

  if (!pixmap) return None;

  pa.repeat = True;
  picture = XRenderCreatePicture(dpy, pixmap,
    XRenderFindStandardFormat(dpy, argb
      ? PictStandardARGB32 : PictStandardA8),
    CPRepeat,
    &pa);

  if (!picture) {
    XFreePixmap(dpy, pixmap);
    return None;
  }

  c.alpha = a * 0xffff;
  c.red = r * 0xffff;
  c.green = g * 0xffff;
  c.blue = b * 0xffff;

  XRenderFillRectangle(dpy, PictOpSrc, picture, &c, 0, 0, 1, 1);
  XFreePixmap(dpy, pixmap);

  return picture;
}


// 9-patch shadow tiles: size-independent shadow pieces, built lazily per
// opacity level (0..25) and shared by every window. For large SHADOW_FULL
// windows this replaces the per-window full-size alpha mask, so resizing a big
// window no longer mallocs+memsets+uploads an O(w*h) XImage every frame.
typedef struct {
  Picture corner_tl, corner_tr, corner_bl, corner_br;
  Picture edge_top, edge_bottom, edge_left, edge_right;
  Picture center;
  Bool built;
} shadow_tiles;

static shadow_tiles g_shadow_tiles[26];

static void
free_shadow_tiles(Display *dpy, shadow_tiles *tiles) {
  Picture *pictures[] = {
    &tiles->corner_tl, &tiles->corner_tr, &tiles->corner_bl,
    &tiles->corner_br, &tiles->edge_top, &tiles->edge_bottom,
    &tiles->edge_left, &tiles->edge_right, &tiles->center,
  };
  for (size_t i = 0; i < sizeof(pictures) / sizeof(pictures[0]); i++) {
    if (*pictures[i]) XRenderFreePicture(dpy, *pictures[i]);
  }
  memset(tiles, 0, sizeof(*tiles));
}

// Wrap an 8-bit alpha buffer as an A8 Picture. Mirrors shadow_picture()'s
// proven pixmap->picture->free-pixmap dance; XDestroyImage frees `data`.
static Picture
a8_picture_from_data(Display *dpy, unsigned char *data,
                     int width, int height, Bool repeat) {
  XImage *img;
  Pixmap pixmap;
  Picture picture;
  GC gc;
  XRenderPictureAttributes pa;

  img = XCreateImage(dpy, DefaultVisual(dpy, DefaultScreen(dpy)), 8,
    ZPixmap, 0, (char *) data, width, height, 8, width);
  if (!img) { free(data); return None; }

  pixmap = XCreatePixmap(dpy, root, width, height, 8);
  if (!pixmap) { XDestroyImage(img); return None; }

  pa.repeat = repeat;
  picture = XRenderCreatePicture(dpy, pixmap,
    XRenderFindStandardFormat(dpy, PictStandardA8),
    repeat ? CPRepeat : 0, &pa);
  if (!picture) { XDestroyImage(img); XFreePixmap(dpy, pixmap); return None; }

  gc = XCreateGC(dpy, pixmap, 0, 0);
  if (!gc) {
    XRenderFreePicture(dpy, picture);
    XDestroyImage(img);
    XFreePixmap(dpy, pixmap);
    return None;
  }

  XPutImage(dpy, pixmap, gc, img, 0, 0, 0, 0, width, height);
  XFreeGC(dpy, gc);
  XDestroyImage(img);
  XFreePixmap(dpy, pixmap);
  return picture;
}

// Build the 9 tiles for opacity level `op` (once). Values come straight from
// sum_gaussian() with a 2*gsize filter window, which is exactly what make_shadow
// / presum_gaussian produce for a large window's corners/edges/center - so the
// 9-patch is pixel-identical to the old full-size shadow for eligible windows.
static void
ensure_shadow_tiles(Display *dpy, int op) {
  if (g_shadow_tiles[op].built) return;

  const int g = gaussian_map->size;
  if (g <= 0) return;  // ponytail: degenerate blur radius (e.g. -r 0); caller falls back
  const int center = g / 2;
  const int win = 2 * g;
  const double od = (double) op / 25.0;
  int x, y;
  unsigned char *d;

  // corners (g x g): TL, and h/v mirrors for the other three
  d = malloc(g * g); if (!d) goto fail;
  for (y = 0; y < g; y++) for (x = 0; x < g; x++)
    d[y * g + x] = sum_gaussian(gaussian_map, od, x - center, y - center, win, win);
  g_shadow_tiles[op].corner_tl = a8_picture_from_data(dpy, d, g, g, False);
  if (!g_shadow_tiles[op].corner_tl) goto fail;

  d = malloc(g * g); if (!d) goto fail;
  for (y = 0; y < g; y++) for (x = 0; x < g; x++)
    d[y * g + x] = sum_gaussian(gaussian_map, od, (g - 1 - x) - center, y - center, win, win);
  g_shadow_tiles[op].corner_tr = a8_picture_from_data(dpy, d, g, g, False);
  if (!g_shadow_tiles[op].corner_tr) goto fail;

  d = malloc(g * g); if (!d) goto fail;
  for (y = 0; y < g; y++) for (x = 0; x < g; x++)
    d[y * g + x] = sum_gaussian(gaussian_map, od, x - center, (g - 1 - y) - center, win, win);
  g_shadow_tiles[op].corner_bl = a8_picture_from_data(dpy, d, g, g, False);
  if (!g_shadow_tiles[op].corner_bl) goto fail;

  d = malloc(g * g); if (!d) goto fail;
  for (y = 0; y < g; y++) for (x = 0; x < g; x++)
    d[y * g + x] = sum_gaussian(gaussian_map, od, (g - 1 - x) - center, (g - 1 - y) - center, win, win);
  g_shadow_tiles[op].corner_br = a8_picture_from_data(dpy, d, g, g, False);
  if (!g_shadow_tiles[op].corner_br) goto fail;

  // top/bottom edges (1 wide x g tall, repeated horizontally)
  d = malloc(g); if (!d) goto fail;
  for (y = 0; y < g; y++) d[y] = sum_gaussian(gaussian_map, od, y - center, center, win, win);
  g_shadow_tiles[op].edge_top = a8_picture_from_data(dpy, d, 1, g, True);
  if (!g_shadow_tiles[op].edge_top) goto fail;

  d = malloc(g); if (!d) goto fail;
  for (y = 0; y < g; y++) d[y] = sum_gaussian(gaussian_map, od, (g - 1 - y) - center, center, win, win);
  g_shadow_tiles[op].edge_bottom = a8_picture_from_data(dpy, d, 1, g, True);
  if (!g_shadow_tiles[op].edge_bottom) goto fail;

  // left/right edges (g wide x 1 tall, repeated vertically)
  d = malloc(g); if (!d) goto fail;
  for (x = 0; x < g; x++) d[x] = sum_gaussian(gaussian_map, od, x - center, center, win, win);
  g_shadow_tiles[op].edge_left = a8_picture_from_data(dpy, d, g, 1, True);
  if (!g_shadow_tiles[op].edge_left) goto fail;

  d = malloc(g); if (!d) goto fail;
  for (x = 0; x < g; x++) d[x] = sum_gaussian(gaussian_map, od, (g - 1 - x) - center, center, win, win);
  g_shadow_tiles[op].edge_right = a8_picture_from_data(dpy, d, g, 1, True);
  if (!g_shadow_tiles[op].edge_right) goto fail;

  // solid center
  d = malloc(1); if (!d) goto fail;
  d[0] = sum_gaussian(gaussian_map, od, center, center, win, win);
  g_shadow_tiles[op].center = a8_picture_from_data(dpy, d, 1, 1, True);
  if (!g_shadow_tiles[op].center) goto fail;

  g_shadow_tiles[op].built = True;
  return;

fail:
  free_shadow_tiles(dpy, &g_shadow_tiles[op]);
}

// Composite a window's shadow from the 9 shared tiles (replaces the single
// full-size composite). The tiled rects exactly partition the sw x sh shadow.
static void
render_shadow_9patch(Display *dpy, win *w) {
  const shadow_tiles *t = &g_shadow_tiles[w->shadow_opacity_int];
  const int g = gaussian_map->size;
  const int sx = w->a.x + w->shadow_dx;
  const int sy = w->a.y + w->shadow_dy;
  const int sw = w->shadow_width;
  const int sh = w->shadow_height;
  const int mw = sw - 2 * g;   // middle (stretched) width  > 0 by eligibility
  const int mh = sh - 2 * g;   // middle (stretched) height > 0 by eligibility

  if (print_stats) stats_shadow_windows++;

#define COMP(mask, dx, dy, ww, hh) \
  XRenderComposite(dpy, PictOpOver, cshadow_picture, (mask), root_buffer, \
    0, 0, 0, 0, sx + (dx), sy + (dy), (ww), (hh))

  COMP(t->corner_tl, 0,      0,      g,  g);
  COMP(t->corner_tr, sw - g, 0,      g,  g);
  COMP(t->corner_bl, 0,      sh - g, g,  g);
  COMP(t->corner_br, sw - g, sh - g, g,  g);
  COMP(t->edge_top,    g,      0,      mw, g);
  COMP(t->edge_bottom, g,      sh - g, mw, g);
  COMP(t->edge_left,   0,      g,      g,  mh);
  COMP(t->edge_right,  sw - g, g,      g,  mh);
  COMP(t->center,      g,      g,      mw, mh);

#undef COMP
}


static void
paint_root(Display *dpy) {
  if (!root_tile) {
    root_tile = root_create_tile();
  }

  XRenderComposite(
    dpy, PictOpSrc, root_tile, None,
    root_buffer, 0, 0, 0, 0, 0, 0,
    root_width, root_height);
}

static shadowtype shadow_find_type(win *w){
  if(unlikely(!w->window_type) || ! win_type_shadow[w->window_type]){
    return SHADOW_NO;
  }
  // XGetWindowProperty is a round-trip; shadow_type is re-derived on every fade step.
  if (!w->gtk_frame_checked) {
    w->is_gtk_frame = is_gtk_frame_extent(dpy, w->id);
    w->gtk_frame_checked = true;
  }
  if (w->is_gtk_frame) {
    return SHADOW_NO;
  }
  if (w->mode == WINDOW_SOLID && ! w->a.override_redirect) {
    return SHADOW_FULL;
  }
  if (w->mode != WINDOW_SOLID && w->a.override_redirect) {
    // GTK4 may may render popups and menus using non-solid override_redirect windows.
    // Avoid Double-shadow and only draw shadows in case of WINTYPE_NOTIFY. Alternatively,
    // or additionally, we could use _NET_WM_OPAQUE_REGION, s. also
    // https://gitlab.gnome.org/GNOME/gtk/-/issues/3879
    switch(w->window_type){
    case WINTYPE_NOTIFY: return SHADOW_FULL;
    default: return SHADOW_NO;
    }
  }

  // A non-solid (e.g. ARGB) XOR override_redirect window. Render a shadow for those only
  // at the borders but not directly below the window. Examples include:
  // * transparent terminals (ARGB): a center-shadow would make the font less readable
  // * zoom's screen-share (override_redirect): a center-shadow darkens the whole desktop.
  //   Note: currently, we do not track whether a window makes use of the XShape extension.
  //         zoom does, so in the future we may use that instead.
  return SHADOW_NOCENTER;

}

static bool shadow_should_render(shadowtype t){
  switch (t) {
  case SHADOW_UNKNOWN: return false;
  case SHADOW_FULL: return true;
  case SHADOW_NOCENTER: return true;
  case SHADOW_NO: return false;
  }
  assert(false);
  return false;
}

static bool
win_needs_second_pass(const win *w) {
  return shadow_should_render(w->shadow_type)
      || w->mode != WINDOW_SOLID || HAS_FRAME_OPACITY(w);
}

/* The shadow's opacity, from the window's mode, opacity and frame opacity. */
static double
win_shadow_opacity(const win *w) {
  double opacity = shadow_opacity;
  if (w->mode != WINDOW_SOLID) {
    opacity = opacity * ((double)w->opacity) / ((double)OPAQUE);
  }
  if (HAS_FRAME_OPACITY(w)) {
    opacity = opacity * frame_opacity;
  }
  return opacity;
}

/* The shadow opacity step (0..25) a built shadow is kept at. */
static int
shadow_level(double opacity) {
  int op = (int)(opacity * 25);
  if (op < 0) op = 0;
  if (op > 25) op = 25;
  return op;
}

/* XRectangle is 16-bit: a window up to 32767 wide with a 65535 border, plus
 * its shadow, would wrap. Clamp the edges (computed in int) instead; the
 * rectangle then covers at least the on-screen part. */
static XRectangle
clamp_xrect(int x1, int y1, int x2, int y2) {
  XRectangle r;
  if (x1 < SHRT_MIN) x1 = SHRT_MIN;
  if (x1 > SHRT_MAX) x1 = SHRT_MAX;
  if (y1 < SHRT_MIN) y1 = SHRT_MIN;
  if (y1 > SHRT_MAX) y1 = SHRT_MAX;
  if (x2 < x1) x2 = x1;
  if (y2 < y1) y2 = y1;
  if (x2 - x1 > USHRT_MAX) x2 = x1 + USHRT_MAX;
  if (y2 - y1 > USHRT_MAX) y2 = y1 + USHRT_MAX;
  r.x = x1;
  r.y = y1;
  r.width = x2 - x1;
  r.height = y2 - y1;
  return r;
}

static XserverRegion
win_extents(Display *dpy, win *w) {
  XRectangle r;
  int x1 = w->a.x;
  int y1 = w->a.y;
  int x2 = x1 + w->a.width + w->a.border_width * 2;
  int y2 = y1 + w->a.height + w->a.border_width * 2;

  if(unlikely(w->shadow_type == SHADOW_UNKNOWN)){
    w->shadow_type = shadow_find_type(w);
  }

  if (shadow_should_render(w->shadow_type)) {
    int gsize = gaussian_map->size;
    int win_w = w->a.width + w->a.border_width * 2;
    int win_h = w->a.height + w->a.border_width * 2;

    double opacity = win_shadow_opacity(w);

    w->shadow_dx = shadow_offset_x;
    w->shadow_dy = shadow_offset_y;

    // 9-patch fast path: a shadow on a window bigger than the blur kernel is
    // just corners+edges+solid-center, all size-independent. Composite it from
    // shared tiles so a resize or fade step never rebuilds an O(w*h) mask.
    // SHADOW_NOCENTER's cleared center is applied as a paint-time clip instead.
    // Windows too small to tile keep the per-window path.
    if (w->shadow_type != SHADOW_UNKNOWN && gsize > 0 && win_w > gsize && win_h > gsize) {
      int op = shadow_level(opacity);
      ensure_shadow_tiles(dpy, op);
      if (w->shadow) {
        XRenderFreePicture(dpy, w->shadow);
        w->shadow = None;
      }
      if (g_shadow_tiles[op].built) {
        w->shadow_9patch = True;
        w->shadow_opacity_int = op;
        w->shadow_width = win_w + gsize;
        w->shadow_height = win_h + gsize;
      } else {
        w->shadow_9patch = False;
        w->shadow = shadow_picture(
          dpy, opacity, w->shadow_type,
          win_w, win_h, &w->shadow_width, &w->shadow_height);
        w->shadow_opacity_int = op;
      }
    } else {
      w->shadow_9patch = False;
      if (!w->shadow) {
        w->shadow = shadow_picture(
          dpy, opacity, w->shadow_type,
          win_w, win_h,
          &w->shadow_width, &w->shadow_height);
        w->shadow_opacity_int = shadow_level(opacity);
      }
    }

    int sx = w->a.x + w->shadow_dx;
    int sy = w->a.y + w->shadow_dy;

    if (sx < x1) x1 = sx;
    if (sy < y1) y1 = sy;
    if (sx + w->shadow_width > x2) x2 = sx + w->shadow_width;
    if (sy + w->shadow_height > y2) y2 = sy + w->shadow_height;
  }
  r = clamp_xrect(x1, y1, x2, y2);
  w->extents_rect = r;
  if(! w->extents){
    w->extents = XFixesCreateRegion(dpy, &r, 1);
  } else {
    XFixesSetRegion(dpy, w->extents, &r, 1);
  }
  return w->extents;

}

/* Shadow geometry and opacity depend on the current rendering mode.  The
 * shared 9-patch path has no per-window Picture, so invalidating only
 * w->shadow leaves stale tiles after opacity/focus changes. */
static void
invalidate_shadow(Display *dpy, win *w) {
  if (w->shadow) {
    XRenderFreePicture(dpy, w->shadow);
    w->shadow = None;
  }
  w->shadow_9patch = False;
  w->shadow_opacity_int = 0;
  w->shadow_type = SHADOW_UNKNOWN;

  if (w->extents) {
    add_extents_damage(dpy, w);
    win_extents(dpy, w);
    add_extents_damage(dpy, w);
  }
}

static XserverRegion
border_size(Display *dpy, win *w) {
  XserverRegion border;

  /*
   * if window doesn't exist anymore,  this will generate an error
   * as well as not generate a region.  Perhaps a better XFixes
   * architecture would be to have a request that copies instead
   * of creates, that way you'd just end up with an empty region
   * instead of an invalid XID.
   */

  set_ignore(dpy, NextRequest(dpy));
  border = XFixesCreateRegionFromWindow(
    dpy, w->id, WindowRegionBounding);

  /* translate this */
  set_ignore(dpy, NextRequest(dpy));
  XFixesTranslateRegion(dpy, border,
    w->a.x + w->a.border_width,
    w->a.y + w->a.border_width);

  return border;
}

static Window
find_client_win(Display *dpy, Window win, int depth) {
  Window root, parent;
  Window *children;
  unsigned int nchildren;
  unsigned int i;
  Window client = 0;

  if(win_is_client(win)){
    return win;
  }

  if (depth >= MAX_CLIENT_DEPTH) return 0;

  if (!XQueryTree(dpy, win, &root,
      &parent, &children, &nchildren)) {
    return 0;
  }

  for (i = 0; i < nchildren; i++) {
    client = find_client_win(dpy, children[i], depth + 1);
    if (client) break;
  }

  if (children) XFree((char *)children);

  return client;
}

static Window
cached_client_win(Display *dpy, win *w) {
  if (!w->client_win) w->client_win = find_client_win(dpy, w->id, 0);
  return w->client_win;
}

static void
invalidate_client_cache(Window client) {
  for (win *w = list; w; w = w->next) {
    if (w->client_win == client) w->client_win = None;
  }
}

static void
get_frame_extents(win* w,
                  unsigned int *left,
                  unsigned int *right,
                  unsigned int *top,
                  unsigned int *bottom) {
  unsigned long *extents;
  Atom type;
  int format;
  unsigned long nitems, after;
  unsigned char *data = NULL;
  int result;
  Window client_window = 0;

  *left = 0;
  *right = 0;
  *top = 0;
  *bottom = 0;

  client_window = cached_client_win(dpy, w);
  if (!client_window) {
    w->hidden_type = win_state_is_hidden( w->id) ? HIDDEN_YES : HIDDEN_NO;
    return;
  }

  if(w->id != client_window){
    // i3 in tabbed mode changes the _NET_WM_STATE attribute from
    // _NET_WM_STATE_FOCUSED to _NET_WM_STATE_HIDDEN when switching tabs. Further, i3
    // spans a "container" window around the client, while only the client has the
    // _NET_WM_STATE attribute set. Thus, although fastcompmgr normally only listens to
    // events of "container" windows, in this case, we also have to register for
    // "Property" changes of the client window:
    win_register_client_events(client_window);
  }
  w->hidden_type = win_state_is_hidden(client_window) ? HIDDEN_YES : HIDDEN_NO;

  // FIXME: determine the active window on fastcompmgr startup and set opacity accordingly
  // if(win_has_focus(client_window)){
  //   fprintf(stderr, "YES, HAS FOCUS: 0x%lx\n", client_window);
  // }

  result = XGetWindowProperty(
    dpy, client_window, atom_net_frame_extents,
    0L, 4L, False, XA_CARDINAL,
    &type, &format, &nitems, &after,
    (unsigned char **)&data);

  if (result == Success) {
    if (data && type == XA_CARDINAL && format == 32 && nitems == 4 && after == 0) {
      extents = (unsigned long *)data;
      *left =
        (unsigned int)extents[0];
      *right =
        (unsigned int)extents[1];
      *top =
        (unsigned int)extents[2];
      *bottom =
        (unsigned int)extents[3];
    }
    XFree(data);
  }
}

static Bool
win_paint_needed(win* w, CompRect* ignore_reg){
  // if invisible, ignore it
    if (unlikely(w->a.x + w->a.width < 1 || w->a.y + w->a.height < 1
        || w->a.x >= root_width || w->a.y >= root_height)) {
      return False;
    }

    switch (w->hidden_type) {
    case HIDDEN_UNKNOWN: {
      fprintf(stderr, "fastcompmgr warning: hidden state still unknown in "
                      "win_paint_needed: 0x%lx\n", w->id);
      Window client_window = cached_client_win(dpy, w);
      if (!client_window) {
        // We already tried to find a client on add_win - give up for now.
        w->hidden_type = HIDDEN_IGNORE;
        break;
      }

      win_register_client_events(client_window);
      if(win_state_is_hidden(client_window)){
        w->hidden_type = HIDDEN_YES;
        return false;
      } else {
        w->hidden_type = HIDDEN_NO;
      }
      break;
    }
    case HIDDEN_YES: return false;
    case HIDDEN_NO: break;
    case HIDDEN_IGNORE: break;
    }

    // Unmapped, destroyed or translucent windows must not contribute to the ignore region.
    // Same applies to override_redirect windows, which some screenshooter apps employ
    // (s. e.g. xfce4-screenshooter
    // screenshooter-capture.c::get_rectangle_screenshot_composited )
    if (w->a.map_state != IsViewable || w->destroyed || !OPACITY_IS_OPAQUE(w->opacity) ||
        w->mode != WINDOW_SOLID || w->a.override_redirect){
      return True;
    }
    CompRect w_rect = {.x1 = w->a.x, .y1 = w->a.y,
                   .x2 = w->a.x + w->a.width, .y2 = w->a.y + w->a.height,
                   .w = w->a.width , .h = w->a.height };
    return rect_paint_needed(ignore_reg, &w_rect);
}

/* Where w's picture lands on the root. */
static void
win_paint_rect(const win *w, int *x, int *y, int *wid, int *hei) {
#if HAS_NAME_WINDOW_PIXMAP
  *x = w->a.x;
  *y = w->a.y;
  *wid = w->a.width + w->a.border_width * 2;
  *hei = w->a.height + w->a.border_width * 2;
#else
  *x = w->a.x + w->a.border_width;
  *y = w->a.y + w->a.border_width;
  *wid = w->a.width;
  *hei = w->a.height;
#endif
}

static void
paint_all(Display *dpy, XserverRegion region, CompRect bounds) {
  win *w;
  win *t = 0;
  Bool ignore_region_is_dirty = g_paint_ignore_region_is_dirty;
  g_paint_ignore_region_is_dirty = False;

#if MONITOR_REPAINT
  root_buffer = root_picture;
#else
  if (unlikely(!root_buffer)) {
    Pixmap rootPixmap = XCreatePixmap(
      dpy, root, root_width, root_height,
      DefaultDepth(dpy, g_screen));
    if (!rootPixmap) {
      fprintf(stderr, "Unable to create the compositor back buffer.\n");
      exit(1);
    }

    root_buffer = XRenderCreatePicture(dpy, rootPixmap,
      XRenderFindVisualFormat(dpy, DefaultVisual(dpy, g_screen)),
      0, 0);
    XFreePixmap(dpy, rootPixmap);
    if (!root_buffer) {
      fprintf(stderr, "Unable to create the compositor back-buffer picture.\n");
      exit(1);
    }
  }
#endif

  XFixesSetPictureClipRegion(dpy, root_picture, 0, 0, region);
  XFixesCopyRegion(dpy, screen_damage, region);

#if MONITOR_REPAINT
  XRenderComposite(
    dpy, PictOpSrc, black_picture, None,
    root_picture, 0, 0, 0, 0, 0, 0,
    root_width, root_height);
#endif

#if DEBUG_REPAINT
  printf("paint:");
#endif

  CompRect ignore_reg = {0};
#if ! MONITOR_REPAINT
  /* Direct paint: try the first solid window from the top once per frame.
   * Skipped when the walk must refresh every window's paint_needed. */
  Bool try_direct = !(ignore_region_is_dirty || clip_changed);
  static XserverRegion direct_above, direct_rest;
  Bool direct_above_used = False;
#endif
  for (w = list; w; w = w->next) {
    // Don't do this here, otherwise we get artifacts after move.
    // if (w->need_configure){
    //   do_configure_win(dpy, w);
    // }

#if CAN_DO_USABLE
    if (!w->usable) continue;
#endif

    /* never painted, ignore it */
    if (likely(!w->damaged)) continue;

    // Note that undamaged windows should not contribute to the ignore
    // region. Otherwise VBoxManager makes other windows disappear during startup.
    if(unlikely(ignore_region_is_dirty || clip_changed)){
      // maybe_todo: pass only clipped rects, actually visible on screen.
      // Now we may choose the ignore region from a big window which
      // resides largely outside the screen.
      w->paint_needed = win_paint_needed(w, &ignore_reg);
    }
    if(!w->paint_needed) continue;

    if (unlikely(w->unredir.unredirected || w->unredir_companion)) {
      /* The server draws it: occlude what lies below, paint nothing, and keep
       * the copy to the root out of all of it. Redirected windows above it
       * do not clip it, so painting them there would damage it and repaint
       * in a loop. */
      if (!w->border_size) w->border_size = border_size(dpy, w);
      XFixesSubtractRegion(dpy, screen_damage, screen_damage, w->border_size);
      XFixesSubtractRegion(dpy, region, region, w->border_size);
      continue;
    }

    if (!w->picture) {
      XRenderPictureAttributes pa;
      XRenderPictFormat *format;
      Drawable draw = w->id;

#if HAS_NAME_WINDOW_PIXMAP
      if (has_name_pixmap && !w->pixmap) {
        set_ignore(dpy, NextRequest(dpy));
        w->pixmap = XCompositeNameWindowPixmap(dpy, w->id);
      }
      if (w->pixmap) draw = w->pixmap;
#endif

      format = XRenderFindVisualFormat(dpy, w->a.visual);
      pa.subwindow_mode = IncludeInferiors;
      w->picture = XRenderCreatePicture(
        dpy, draw, format, CPSubwindowMode, &pa);
    }

#if DEBUG_REPAINT
    printf(" 0x%x", w->id);
#endif

    if (!w->border_size) {
      w->border_size = border_size (dpy, w);
    }

    if (unlikely(!w->extents)) {
      win_extents(dpy, w);
    }

#if ! MONITOR_REPAINT
    if (try_direct) {
      if (!direct_above) {
        direct_above = XFixesCreateRegion(dpy, 0, 0);
        direct_rest = XFixesCreateRegion(dpy, 0, 0);
      }
      if (win_needs_second_pass(w) || !OPACITY_IS_OPAQUE(w->opacity)) {
        /* Painted over the window below: it must stay out of the damage. */
        if (direct_above_used) {
          XFixesUnionRegion(dpy, direct_above, direct_above, w->extents);
        } else {
          XFixesCopyRegion(dpy, direct_above, w->extents);
          direct_above_used = True;
        }
      } else {
        /* One try: the damage left outside this window, plus the part under
         * windows painted above it, must be empty. */
        int n = 0;
        XRectangle *rects;
        try_direct = False;
        XFixesSubtractRegion(dpy, direct_rest, region, w->border_size);
        if (direct_above_used) {
          XFixesIntersectRegion(dpy, direct_above, direct_above, region);
          XFixesUnionRegion(dpy, direct_rest, direct_rest, direct_above);
        }
        rects = XFixesFetchRegion(dpy, direct_rest, &n);
        if (rects) XFree(rects);
        if (n == 0) {
          /* Straight to the screen; root_buffer keeps old pixels here, but
           * each frame repaints all of its damage there before copying. */
          int x, y, wid, hei;
          win_paint_rect(w, &x, &y, &wid, &hei);
          XFixesSetPictureClipRegion(dpy, root_picture, 0, 0, region);
          set_ignore(dpy, NextRequest(dpy));
          XRenderComposite(
            dpy, PictOpSrc, w->picture,
            None, root_picture, 0, 0, 0, 0,
            x, y, wid, hei);
          if (print_stats) stats_direct_paints++;
          return;
        }
      }
    }
#endif

    if (w->mode == WINDOW_SOLID && !HAS_FRAME_OPACITY(w)) {
      int x, y, wid, hei;

      win_paint_rect(w, &x, &y, &wid, &hei);

      /* Its whole rectangle (border included) misses the damage: the clip,
       * subtract and composite would change nothing. */
      int bw2 = w->a.border_width * 2;
      if (w->a.x < bounds.x2 && w->a.y < bounds.y2
          && w->a.x + w->a.width + bw2 > bounds.x1
          && w->a.y + w->a.height + bw2 > bounds.y1) {
        set_ignore(dpy, NextRequest(dpy));
        XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, region);

        set_ignore(dpy, NextRequest(dpy));
        XFixesSubtractRegion(dpy, region, region, w->border_size);

        XRenderComposite(
          dpy, PictOpSrc, w->picture,
          None, root_buffer, 0, 0, 0, 0,
          x, y, wid, hei);
      } else if (print_stats) {
        stats_skipped_windows++;
      }
    }

    if (win_needs_second_pass(w)) {
      if (!w->border_clip) {
        w->border_clip = XFixesCreateRegion(dpy, 0, 0);
      }
      XFixesCopyRegion(dpy, w->border_clip, region);
      w->prev_trans = t;
      t = w;
    }
  }

#if DEBUG_REPAINT
  printf("\n");
  fflush(stdout);
#endif

  XFixesSetPictureClipRegion(dpy,
    root_buffer, 0, 0, region);
  paint_root(dpy);

  for (w = t; w; w = w->prev_trans) {
    XFixesSetPictureClipRegion(dpy,
      root_buffer, 0, 0, w->border_clip);

    if(shadow_should_render(w->shadow_type)) {
      if (print_stats) stats_shadow_windows++;
      if (w->shadow_9patch) {
        if (print_stats) stats_shadow_windows--;
        if (w->shadow_type == SHADOW_NOCENTER) {
          // Same result as make_transparent_shadowcenter(): no shadow under the window.
          static XserverRegion shadow_clip;
          XRectangle wr = clamp_xrect(w->a.x, w->a.y,
            w->a.x + w->a.width + w->a.border_width * 2,
            w->a.y + w->a.height + w->a.border_width * 2);
          if (!shadow_clip) shadow_clip = XFixesCreateRegion(dpy, 0, 0);
          XFixesSetRegion(dpy, shadow_clip, &wr, 1);
          XFixesSubtractRegion(dpy, shadow_clip, w->border_clip, shadow_clip);
          XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, shadow_clip);
        }
        render_shadow_9patch(dpy, w);
      } else if (w->shadow) {
        XRenderComposite(
          dpy, PictOpOver, cshadow_picture, w->shadow,
          root_buffer, 0, 0, 0, 0,
          w->a.x + w->shadow_dx, w->a.y + w->shadow_dy,
          w->shadow_width, w->shadow_height);
      }
    }

    if (!OPACITY_IS_OPAQUE(w->opacity) && !w->alpha_pict) {
      w->alpha_pict = solid_picture(
        dpy, False, (double)w->opacity / OPAQUE, 0, 0, 0);
    }
    if (HAS_FRAME_OPACITY(w) && !w->alpha_border_pict) {
      w->alpha_border_pict = solid_picture(
        dpy, False, frame_opacity, 0, 0, 0);
    }

    if (w->mode != WINDOW_SOLID || HAS_FRAME_OPACITY(w)) {
      int x, y, wid, hei;
      // 2024-11-26: Without the next two lines, the Microsoft-Teams screen-share
      // window has a broken frame instead of a shadow, with a "startup-frozen"
      // picture. Inspired by xcompmgr's commit 5a7d139f (2012-08-11).
      XFixesIntersectRegion(dpy, w->border_clip, w->border_clip, w->border_size);
      XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, w->border_clip);

#if HAS_NAME_WINDOW_PIXMAP
      x = w->a.x;
      y = w->a.y;
      wid = w->a.width + w->a.border_width * 2;
      hei = w->a.height + w->a.border_width * 2;
#else
      x = w->a.x + w->a.border_width;
      y = w->a.y + w->a.border_width;
      wid = w->a.width;
      hei = w->a.height;
#endif

      set_ignore(dpy, NextRequest(dpy));

      if (!HAS_FRAME_OPACITY(w)) {
        XRenderComposite(
          dpy, PictOpOver, w->picture, w->alpha_pict,
          root_buffer, 0, 0, 0, 0, x, y, wid, hei);
      } else {
        /* TODO - clean me */
        unsigned int t = w->top_width;
        unsigned int l = w->left_width;
        unsigned int b = w->bottom_width;
        unsigned int r = w->right_width;

        if (l > (unsigned int)wid) l = wid;
        if (r > (unsigned int)wid - l) r = (unsigned int)wid - l;
        if (t > (unsigned int)hei) t = hei;
        if (b > (unsigned int)hei - t) b = (unsigned int)hei - t;

        /* top */
        XRenderComposite(
          dpy, PictOpOver, w->picture, w->alpha_border_pict, root_buffer,
          0, 0, 0, 0, x, y, wid, t);

        /* left */
        XRenderComposite(
          dpy, PictOpOver, w->picture, w->alpha_border_pict, root_buffer,
          0, t, 0, t, x, y + t, l, hei - t);

        /* bottom */
        XRenderComposite(
          dpy, PictOpOver, w->picture, w->alpha_border_pict, root_buffer,
          l, hei - b, l, hei - b, x + l, y + hei - b, wid - l - r, b);

        /* right */
        XRenderComposite(
          dpy, PictOpOver, w->picture, w->alpha_border_pict, root_buffer,
          wid - r, t, wid - r, t, x + wid - r, y + t, r, hei - t);

        /* body */
        XRenderComposite(
          dpy, PictOpOver, w->picture, w->alpha_pict, root_buffer,
          l, t, l, t, x + l, y + t, wid - l - r, hei - t - b);
      }
    }
  }

#if ! MONITOR_REPAINT
  if (unlikely(g_unredir_count)) {
    /* never paint into an unredirected window's area */
    XFixesSetPictureClipRegion(dpy, root_picture, 0, 0, screen_damage);
  }
  XFixesSetPictureClipRegion(dpy, root_buffer, 0, 0, screen_damage);
  XRenderComposite(
    dpy, PictOpSrc, root_buffer, None,
    root_picture, 0, 0, 0, 0,
    0, 0, root_width, root_height);
#endif // ! MONITOR_REPAINT
}

/* Add damage that lies inside bounds (x1, y1, x2, y2). */
static void
add_damage_bounded(Display *dpy, XserverRegion damage, CompRect bounds) {
  if (all_damage_is_dirty) {
    XFixesUnionRegion(dpy, all_damage, all_damage, damage);
    if (bounds.x1 < g_damage_bounds.x1) g_damage_bounds.x1 = bounds.x1;
    if (bounds.y1 < g_damage_bounds.y1) g_damage_bounds.y1 = bounds.y1;
    if (bounds.x2 > g_damage_bounds.x2) g_damage_bounds.x2 = bounds.x2;
    if (bounds.y2 > g_damage_bounds.y2) g_damage_bounds.y2 = bounds.y2;
  } else {
    XFixesCopyRegion(dpy, all_damage, damage);
    all_damage_is_dirty = True;
    g_damage_bounds = bounds;
  }
}

static void
add_damage(Display *dpy, XserverRegion damage) {
  add_damage_bounded(dpy, damage, DAMAGE_BOUNDS_ALL);
}

/* The window's extents region, as win_extents last set it. */
static void
add_extents_damage(Display *dpy, win *w) {
  const XRectangle *r = &w->extents_rect;
  add_damage_bounded(dpy, w->extents, (CompRect){
    r->x, r->y, r->x + r->width, r->y + r->height, 0, 0 });
}


static void
add_damage_if_hidden_changed(Window window, bool is_reparent_event) {
  win *w = find_win_any_parent(window);
  if(unlikely(!w)){
    return;
  }
  if(is_reparent_event){
    win_register_client_events(window);
  }
  hiddentype hidden_type = win_state_is_hidden(window) ? HIDDEN_YES : HIDDEN_NO;
  // _NET_WM_STATE may change without altering _NET_WM_STATE_HIDDEN, so
  // check, if there's need for action.
  if(w->hidden_type == hidden_type){
    return;
  }
  w->hidden_type = hidden_type;
  /* repair_win may have skipped a hidden window's first damage, so it may
   * have no extents yet */
  if (!w->extents) win_extents(dpy, w);
  add_extents_damage(dpy, w);
  clip_changed = True;
  set_paint_ignore_region_dirty();
}

static bool
win_outside_root(const win *w) {
  int wid = w->a.width + w->a.border_width * 2;
  int hei = w->a.height + w->a.border_width * 2;
  return w->a.x >= root_width || w->a.y >= root_height
    || w->a.x + wid <= 0 || w->a.y + hei <= 0;
}

static void
repair_win(Display *dpy, win *w) {
  XserverRegion parts;
  CompRect bounds;

  /* The server draws an unredirected window: leave its damage unsubtracted
   * so XDamageReportNonEmpty sends no more events for it until
   * unredir_rearm_damage subtracts it on redirect. */
  if (unlikely(w->unredir.unredirected || w->unredir_companion)) return;
  /* Hidden under one: the same, so its drawing wakes no paint;
   * unredir_unpark_win repaints it once it may show again. */
  if (unlikely(g_unredir_count) && win_unredir_covered(w)) {
    w->unredir_parked = true;
    return;
  }
  if (unlikely(w->unredir_parked)) {
    unredir_unpark_win(dpy, w);
    return;
  }

  /* Hidden (_NET_WM_STATE_HIDDEN) or entirely off the root window: nothing
   * to paint. Re-arm the report only; add_damage_if_hidden_changed or
   * do_configure_win damages its full extents once it may show again. */
  if (unlikely(w->hidden_type == HIDDEN_YES || win_outside_root(w))) {
    set_ignore(dpy, NextRequest(dpy));
    XDamageSubtract(dpy, w->damage, None, None);
    w->damaged = 1;
    if (print_stats) stats_hidden_damage++;
    return;
  }

  if (!w->damaged) {
    /* The first DamageNotify after a map/unmap represents a new window
     * image. Repaint its complete extents, as the original implementation
     * did, rather than deferring a possibly incomplete damage region. */
    parts = win_extents(dpy, w);
    set_ignore(dpy, NextRequest(dpy));
    XDamageSubtract(dpy, w->damage, None, None);
    bounds = (CompRect){ w->extents_rect.x, w->extents_rect.y,
      w->extents_rect.x + w->extents_rect.width,
      w->extents_rect.y + w->extents_rect.height, 0, 0 };
  } else {
    parts = g_xregion_tmp;
    set_ignore(dpy, NextRequest(dpy));
    XDamageSubtract(dpy, w->damage, None, parts);
    XFixesTranslateRegion(dpy, parts,
      w->a.x + w->a.border_width,
      w->a.y + w->a.border_width);
    bounds = (CompRect){ w->a.x, w->a.y,
      w->a.x + w->a.width + w->a.border_width * 2,
      w->a.y + w->a.height + w->a.border_width * 2, 0, 0 };
  }

  /* Fully occluded at the last paint, and nothing has changed the stacking or
   * geometry since: the damage would paint nothing. The subtract above re-arms
   * the damage report. Whatever later reveals the window (configure, unmap,
   * shape, opacity) damages the occluder's old extents, which contain this
   * window, so it repaints in full from its current pixmap. */
  if (!w->paint_needed && w->damaged
      && !clip_changed && !g_paint_ignore_region_is_dirty) {
    if (print_stats) stats_hidden_damage++;
    return;
  }

  add_damage_bounded(dpy, parts, bounds);
  w->damaged = 1;
}

#if 0
static const char*
wintype_name(wintype type) {
  const char *t;

  switch (type) {
    case WINTYPE_DESKTOP:
      t = "desktop";
      break;
    case WINTYPE_DOCK:
      t = "dock";
      break;
    case WINTYPE_TOOLBAR:
      t = "toolbar";
      break;
    case WINTYPE_MENU:
      t = "menu";
      break;
    case WINTYPE_UTILITY:
      t = "utility";
      break;
    case WINTYPE_SPLASH:
      t = "slash";
      break;
    case WINTYPE_DIALOG:
      t = "dialog";
      break;
    case WINTYPE_NORMAL:
      t = "normal";
      break;
    case WINTYPE_DROPDOWN_MENU:
      t = "dropdown";
      break;
    case WINTYPE_POPUP_MENU:
      t = "popup";
      break;
    case WINTYPE_TOOLTIP:
      t = "tooltip";
      break;
    case WINTYPE_NOTIFY:
      t = "notification";
      break;
    case WINTYPE_COMBO:
      t = "combo";
      break;
    case WINTYPE_DND:
      t = "dnd";
      break;
    default:
      t = "unknown";
      break;
  }

  return t;
}
#endif

static wintype
get_wintype_prop(Display * dpy, Window w) {
  Atom actual;
  int format;
  unsigned long n, left, j;
  unsigned char *data = NULL;
  wintype type = WINTYPE_UNKNOWN;

  // One request for at most MAX_WINTYPE_ATOMS atoms: a client may store any
  // number of them, and the first known type wins.
  set_ignore(dpy, NextRequest(dpy));

  int result = XGetWindowProperty(
    dpy, w, atom_win_type, 0L, MAX_WINTYPE_ATOMS, False, XA_ATOM,
    &actual, &format, &n, &left, &data);

  if (unlikely(result != Success)) return WINTYPE_UNKNOWN;

  if (likely(data != None && actual == XA_ATOM && format == 32)) {
    for (j = 0; j < n && type == WINTYPE_UNKNOWN; ++j) {
      Atom a = ((Atom *)data)[j];
      int i;
      for (i = 1; i < NUM_WINTYPES; ++i) {
        if (a == win_type[i]) {
          /* known type */
          type = i;
          break;
        }
      }
    }
  }
  if (data != None) XFree((void *) data);

  return type;
}

static wintype
determine_wintype(Display *dpy, Window w, Window top, int depth) {
  static int budget; /* windows left to check in this lookup */
  Window root_return, parent_return;
  Window *children = NULL;
  unsigned int nchildren, i;
  wintype type;

  if (depth == 0) budget = MAX_WINTYPE_NODES - 1;
  else if (budget-- <= 0) return WINTYPE_UNKNOWN;

  type = get_wintype_prop(dpy, w);
  if (type != WINTYPE_UNKNOWN) return type;

  if (depth >= MAX_CLIENT_DEPTH) goto free_out;

  set_ignore(dpy, NextRequest(dpy));
  if (unlikely(!XQueryTree(dpy, w, &root_return, &parent_return,
                  &children, &nchildren))) {
    goto free_out;
  }

  for (i = 0; i < nchildren && i < MAX_WINTYPE_CHILDREN; i++) {
    type = determine_wintype(dpy, children[i], top, depth + 1);
    if (type != WINTYPE_UNKNOWN) goto free_out;
  }

  if (w != top) {
    type = WINTYPE_UNKNOWN;
  } else {
    type = WINTYPE_NORMAL;
  }

free_out:
  if (children) XFree((void *)children);
  return type;
}

static unsigned int
get_opacity_prop(Display *dpy, win *w, unsigned int def);
static uint
win_suggest_opacity(win *w, bool *is_userdefined);
static int
get_bypass_compositor_prop(Display *dpy, win *w);

static void
handle_ConfigureNotify(Display *dpy, XConfigureEvent *ce);

static void
handle_shape_notify(Display *dpy, XShapeEvent *se) {
  win *w = find_win(se->window);

  if (!w) return;
  if (w->border_size) {
    XFixesDestroyRegion(dpy, w->border_size);
    w->border_size = None;
  }
  if (w->extents) add_extents_damage(dpy, w);
  clip_changed = True;
  set_paint_ignore_region_dirty();
}

static void
map_win(Display *dpy, Window id,
        unsigned long sequence, Bool fade) {
  win *w = find_win(id);

  if (unlikely(!w)) return;

  w->a.map_state = IsViewable;
  w->window_type = determine_wintype(dpy, w->id, w->id, 0);
  w->gtk_frame_checked = false; /* property events are not selected while unmapped */

#if 0
  printf("window 0x%x type %s\n",
    w->id, wintype_name(w->window_type));
#endif

  /* select before reading the property
     so that no property changes are lost */
  XSelectInput(dpy, id, PropertyChangeMask | FocusChangeMask);
  if (has_shape) XShapeSelectInput(dpy, id, ShapeNotifyMask);

  w->opacity = win_suggest_opacity(w, &w->userdefined_opacity);
  if (unredir_fullscreen) {
    w->bypass_compositor = get_bypass_compositor_prop(dpy, w);
  }

  determine_mode(dpy, w);

#if CAN_DO_USABLE
  w->damage_bounds.x = w->damage_bounds.y = 0;
  w->damage_bounds.width = w->damage_bounds.height = 0;
#endif
  w->damaged = 0;
  w->paint_needed = True;

  if (fade && win_type_fade[w->window_type]) {
    set_fade(
      dpy, w, 0, get_opacity_percent(dpy, w),
      fade_in_step, 0, True, True);
  }

  set_paint_ignore_region_dirty();

  /* if any configure events happened while
     the window was unmapped, then configure
     the window to its correct place */
  // if (w->need_configure) {
  //   handle_ConfigureNotify(dpy, &w->queue_configure);
  // }
}

static void
finish_unmap_win(Display *dpy, win *w) {
  w->damaged = 0;
#if CAN_DO_USABLE
  w->usable = False;
#endif

  if (w->extents != None) {
    add_extents_damage(dpy, w);
  }

#if HAS_NAME_WINDOW_PIXMAP
  if (w->pixmap) {
    XFreePixmap(dpy, w->pixmap);
    w->pixmap = None;
  }
#endif

  if (w->picture) {
    set_ignore(dpy, NextRequest(dpy));
    XRenderFreePicture(dpy, w->picture);
    w->picture = None;
  }

  if (w->border_size) {
    set_ignore(dpy, NextRequest(dpy));
      XFixesDestroyRegion(dpy, w->border_size);
      w->border_size = None;
  }

  if (w->shadow) {
    XRenderFreePicture(dpy, w->shadow);
    w->shadow = None;
  }

  clip_changed = True;
}

#if HAS_NAME_WINDOW_PIXMAP
static void
unmap_callback(Display *dpy, win *w) {
  finish_unmap_win(dpy, w);
}
#endif

static void
unmap_win(Display *dpy, Window id, Bool fade) {
  win *w = find_win(id);

  if (!w) return;
  unredir_drop_win(dpy, w, True);

    /* don't care about properties anymore */
  set_ignore(dpy, NextRequest(dpy));
  XSelectInput(dpy, w->id, 0);

  w->a.map_state = IsUnmapped;
  /* its next map must report damage again */
  if (w->unredir_parked) unredir_unpark_win(dpy, w);
  set_paint_ignore_region_dirty();


#if HAS_NAME_WINDOW_PIXMAP
  if (w->pixmap && fade && win_type_fade[w->window_type]) {
    set_fade(dpy, w, w->opacity * 1.0 / OPAQUE, 0.0,
             fade_out_step, unmap_callback, False, True);
  } else
#endif
    finish_unmap_win(dpy, w);
}

static bool is_gtk_frame_extent(Display *dpy, Window w){
  Atom type;
  int format;
  unsigned long nitems, after;
  unsigned char *data = NULL;
  int result;

  /* The property is 4 CARDINALs: read only those, so a huge value costs
   * nothing; anything longer, shorter or of another type is not a frame. */
  result = XGetWindowProperty(dpy, w, atom_gtk_frame_extents, 0, 4,
    false, XA_CARDINAL, &type, &format, &nitems, &after, (unsigned char **)&data);
  if (result == Success && data != NULL) {
    bool valid = type == XA_CARDINAL && format == 32 && nitems == 4 && after == 0;
    XFree((void *)data);
    return valid;
  }
  return false;
}

/* Get the opacity prop from window
   not found: default
   otherwise the value
 */
static bool
get_opacity_prop_for_window(Display *dpy, Window window, unsigned int *opacity) {
  Atom actual;
  int format;
  unsigned long n, left;

  unsigned char *data = NULL;
  int result = XGetWindowProperty(
    dpy, window, atom_opacity, 0L, 1L, False,
    XA_CARDINAL, &actual, &format, &n, &left, &data);

  if (result == Success && data != NULL && actual == XA_CARDINAL
      && format == 32 && n == 1 && left == 0) {
    /* Xlib hands format-32 data back as sign-extended longs */
    *opacity = (uint32_t)((unsigned long *)data)[0];
    XFree((void *)data);
    return true;
  }
  if (data) XFree((void *)data);
  return false;
}

static unsigned int
get_opacity_prop(Display *dpy, win *w, unsigned int def) {
  unsigned int opacity;
  if (get_opacity_prop_for_window(dpy, w->id, &opacity)) return opacity;

  Window client = cached_client_win(dpy, w);
  if (client && client != w->id
      && get_opacity_prop_for_window(dpy, client, &opacity)) return opacity;
  return def;
}

static bool
get_bypass_compositor_for_window(Display *dpy, Window window, int *bypass) {
  Atom actual;
  int format;
  unsigned long n, left;

  unsigned char *data = NULL;
  int result = XGetWindowProperty(
    dpy, window, atom_net_wm_bypass_compositor, 0L, 1L, False,
    XA_CARDINAL, &actual, &format, &n, &left, &data);

  if (result == Success && data != NULL && actual == XA_CARDINAL
      && format == 32 && n == 1) {
    *bypass = (int)((unsigned long *)data)[0];
    XFree((void *)data);
    return true;
  }
  if (data) XFree((void *)data);
  return false;
}

/* _NET_WM_BYPASS_COMPOSITOR of the client window (openbox sets nothing on
 * the frame), falling back to the toplevel itself. */
static int
get_bypass_compositor_prop(Display *dpy, win *w) {
  int bypass;
  Window client = cached_client_win(dpy, w);

  if (client && get_bypass_compositor_for_window(dpy, client, &bypass))
    return bypass;
  if (client != w->id && get_bypass_compositor_for_window(dpy, w->id, &bypass))
    return bypass;
  return BYPASS_COMPOSITOR_NONE;
}

/*
 * Get the opacity property from the window in a percent format
 * not found: default
 * otherwise: the value
*/

static double
get_opacity_percent(Display *dpy, win *w) {
  double def = win_type_opacity[w->window_type];
  unsigned int opacity =
    get_opacity_prop(dpy, w, (unsigned int)(OPAQUE * def));

  return opacity * 1.0 / OPAQUE;
}

static void
determine_mode(Display *dpy, win *w) {
  int mode;
  XRenderPictFormat *format;

  /* if trans prop == -1 fall back on  previous tests*/

  if (w->alpha_pict) {
    XRenderFreePicture(dpy, w->alpha_pict);
    w->alpha_pict = None;
  }

  if (w->alpha_border_pict) {
    XRenderFreePicture(dpy, w->alpha_border_pict);
    w->alpha_border_pict = None;
  }

  if (w->shadow_pict) {
    XRenderFreePicture(dpy, w->shadow_pict);
    w->shadow_pict = None;
  }

  if (w->a.class == InputOnly) {
    format = 0;
  } else {
    format = XRenderFindVisualFormat(dpy, w->a.visual);
  }

  if (format && format->type == PictTypeDirect
      && format->direct.alphaMask) {
    mode = WINDOW_ARGB;
  } else if (!OPACITY_IS_OPAQUE(w->opacity)) {
    mode = WINDOW_TRANS;
  } else {
    mode = WINDOW_SOLID;
  }

  w->mode = mode;

  if (w->extents) {
    add_extents_damage(dpy, w);
  }
}

static void
set_opacity(Display *dpy, win *w, unsigned long opacity) {
  if (fade_trans) {
    double old_opacity = (double)w->opacity / OPAQUE;
    w->opacity = opacity;
    set_fade(dpy, w, old_opacity,
      (double)w->opacity / OPAQUE,
      fade_out_step, 0, True, False);
  } else {
    w->opacity = opacity;
    determine_mode(dpy, w);
    invalidate_shadow(dpy, w);
  }
  set_paint_ignore_region_dirty();
}


static uint
win_suggest_opacity(win* w, bool* is_userdefined){
  uint default_op = (uint)(win_type_opacity[w->window_type]*OPAQUE);
  uint actual_opacity = get_opacity_prop(g_dpy, w, default_op);
  *is_userdefined = actual_opacity != default_op;
  return actual_opacity;
}


static void
add_win(Display *dpy, Window id, Window prev) {
  win *new;
  win **p;

  // A window reparented to root again is already tracked: drop the old entry
  // (and its Damage) so the window is re-read on top, not added twice.
  if (find_win(id)) destroy_win(dpy, id, False);

  new = calloc(1, sizeof(win));
  if (unlikely(!new)) return;

  if (prev) {
    for (p = &list; *p; p = &(*p)->next) {
      if ((*p)->id == prev && !(*p)->destroyed)
        break;
    }
  } else {
    p = &list;
  }

  new->id = id;
  set_ignore(dpy, NextRequest(dpy));

  if (unlikely(!XGetWindowAttributes(dpy, id, &new->a))) {
    free(new);
    return;
  }

#if HAS_NAME_WINDOW_PIXMAP
  new->pixmap = None;
#endif
  new->picture = None;

  if (new->a.class == InputOnly) {
    // we used calloc, so no need to set zeroes
    // new->damage_sequence = 0;
    new->damage = None;
  } else {
    new->damage_sequence = NextRequest(dpy);
    set_ignore(dpy, NextRequest(dpy));
    new->damage = XDamageCreate(dpy, id, XDamageReportNonEmpty);
  }

  new->alpha_pict = None;
  new->alpha_border_pict = None;
  new->shadow_pict = None;
  new->border_size = None;
  new->extents = None;
  new->shadow = None;
  new->shadow_9patch = False;

  // we used calloc, so no need to set zeroes
  // new->shadow_dx = 0;
  // new->shadow_dy = 0;
  // new->shadow_width = 0;
  // new->shadow_height = 0;
  // new->window_type = WINTYPE_UNKNOWN;
  // new->prev_trans = 0;
  // new->left_width = 0;
  // new->right_width = 0;
  // new->top_width = 0;
  // new->bottom_width = 0;
  // new->need_configure = False;
  // new->destroyed = False;
  // new->damaged = 0;
// #if CAN_DO_USABLE
  // new->usable = False;
// #endif

  new->opacity = OPAQUE;

  new->border_clip = None;
  get_frame_extents(new,
    &new->left_width, &new->right_width,
    &new->top_width, &new->bottom_width);

  new->next = *p;
  *p = new;

  if (new->a.map_state == IsViewable) {
    new->window_type = determine_wintype(dpy, id, id, 0);
    new->opacity = win_suggest_opacity(new, &new->userdefined_opacity);
    map_win(dpy, id, new->damage_sequence - 1, True);
  }
}

static void
set_paint_ignore_region_dirty(void){
  g_paint_ignore_region_is_dirty = True;
}

void
restack_win(Display *dpy, win *w, Window new_above) {
  Window old_above;

  if (w->next) {
    old_above = w->next->id;
  } else {
    old_above = None;
  }

  if (old_above != new_above) {
    win **prev;

    /* unhook */
    for (prev = &list; *prev; prev = &(*prev)->next) {
      if ((*prev) == w) break;
    }

    *prev = w->next;

    /* rehook */
    for (prev = &list; *prev; prev = &(*prev)->next) {
      if ((*prev)->id == new_above && !(*prev)->destroyed)
        break;
    }

    w->next = *prev;
    *prev = w;
  }
}

static void
do_configure_win(Display *dpy, win* w){
  XConfigureEvent* ce = &w->queue_configure;
  int dx = ce->x - w->a.x;
  int dy = ce->y - w->a.y;
  bool border_changed = w->a.border_width != ce->border_width;

  w->need_configure = False;
  w->a.x = ce->x;
  w->a.y = ce->y;
  if (w->configure_size_changed || border_changed) {

#if HAS_NAME_WINDOW_PIXMAP
    if (w->pixmap) {
      XFreePixmap(dpy, w->pixmap);
      w->pixmap = None;
      if (w->picture) {
        XRenderFreePicture(dpy, w->picture);
        w->picture = None;
      }
    }
#endif

    if (w->shadow) {
      XRenderFreePicture(dpy, w->shadow);
      w->shadow = None;
    }
  }

  w->a.width = ce->width;
  w->a.height = ce->height;
  w->a.border_width = ce->border_width;
  bool override_changed = w->a.override_redirect != ce->override_redirect;
  w->a.override_redirect = ce->override_redirect;
  if (override_changed) invalidate_shadow(dpy, w);

  // border_size is this window's bounding region in screen coordinates, so it
  // only changes when this window itself moves/resizes - invalidate it here so
  // paint_all rebuilds it. Previously paint_all destroyed+recreated border_size
  // (and extents) for *every* painted window on *every* clip_changed, needlessly
  // churning regions of non-moving windows during a drag.
  // ponytail: reshapes (XShape) without a configure are not tracked here, same
  // as the rest of the code; the next configure refreshes it.
  if (w->border_size && (w->configure_size_changed || border_changed)) {
    XFixesDestroyRegion(dpy, w->border_size);
    w->border_size = None;
  } else if (w->border_size && (dx || dy)) {
    XFixesTranslateRegion(dpy, w->border_size, dx, dy);
  }

  if (w->a.map_state != IsUnmapped
#if CAN_DO_USABLE
    && w->usable
#endif
      ) {
    // both, the old and new window position/size are damaged.
    if (likely(w->extents != None)) {
      add_extents_damage(dpy, w);
    }
    win_extents(dpy, w);
  add_extents_damage(dpy, w);
  }

  clip_changed = True;
  w->configure_size_changed = false;
  set_paint_ignore_region_dirty();
}

Bool g_configure_needed = False;

static void
handle_ConfigureNotify(Display *dpy, XConfigureEvent *ce) {
  win *w = find_win(ce->window);

  if (unlikely(!w)) {
    if (ce->window == root) {
      if (root_buffer) {
        XRenderFreePicture(dpy, root_buffer);
        root_buffer = None;
      }
      root_width = ce->width;
      root_height = ce->height;
      update_unredir_layout();
      if (all_damage && root_width > 0 && root_height > 0) {
        XRectangle full = { 0, 0, (unsigned short)root_width,
          (unsigned short)root_height };
        XFixesSetRegion(dpy, all_damage, &full, 1);
        all_damage_is_dirty = True;
        g_damage_bounds = DAMAGE_BOUNDS_ALL;
      }
      clip_changed = True;
      set_paint_ignore_region_dirty();
    }
    return;
  }
  // save the configure event for later. While on the one hand, we're only
  // interested in the final position and size (after timeout), a change in size
  // invalidates the pixmap, so remember any resize event.
  g_configure_needed = True;
  w->need_configure = True;
  if (w->a.width != ce->width || w->a.height != ce->height
      || w->a.border_width != ce->border_width) {
    w->configure_size_changed = true;
  }

  w->queue_configure = *ce;

  // w->a.override_redirect = ce->override_redirect;
  restack_win(dpy, w, ce->above);
}

static void
circulate_win(Display *dpy, XCirculateEvent *ce) {
  win *w = find_win(ce->window);
  Window new_above;

  if (!w) return;

  if (ce->place == PlaceOnTop) {
    new_above = list->id;
  } else {
    new_above = None;
  }

  restack_win(dpy, w, new_above);
  clip_changed = True;
}

/* Frees exactly the entry `target`. Matching by XID could free a different
 * destroyed entry with the same id while its fade is still queued. */
static void
finish_destroy_win(Display *dpy, win *target) {
  win **prev, *w;

  for (prev = &list; (w = *prev); prev = &w->next) {
    if (w == target) {
      finish_unmap_win(dpy, w);
      *prev = w->next;

      if (w->alpha_pict) {
        XRenderFreePicture(dpy, w->alpha_pict);
        w->alpha_pict = None;
      }

      if (w->alpha_border_pict) {
        XRenderFreePicture(dpy, w->alpha_border_pict);
        w->alpha_border_pict = None;
      }

      if (w->shadow_pict) {
        XRenderFreePicture(dpy, w->shadow_pict);
        w->shadow_pict = None;
      }

      /* fix leak, from freedesktop repo */
      if (w->shadow) {
        XRenderFreePicture (dpy, w->shadow);
        w->shadow = None;
      }

      if (w->damage != None) {
        set_ignore(dpy, NextRequest(dpy));
        XDamageDestroy(dpy, w->damage);
        w->damage = None;
      }

      cleanup_fade(dpy, w);

      if (w->border_clip) {
        XFixesDestroyRegion(dpy, w->border_clip);
        w->border_clip = None;
      }
      if(w->extents){
        XFixesDestroyRegion(dpy, w->extents);
        w->extents = None;
      }
      free(w);
      break;
    }
  }
}

#if HAS_NAME_WINDOW_PIXMAP
static void
destroy_callback(Display *dpy, win *w) {
  finish_destroy_win(dpy, w);
}
#endif

static void
destroy_win(Display *dpy, Window id, Bool fade) {
  win *w = find_win(id);

  if (w) {
    unredir_drop_win(dpy, w, False);
    w->destroyed = True;
  }

  set_paint_ignore_region_dirty();

#if HAS_NAME_WINDOW_PIXMAP
  if (w && w->pixmap && fade && win_type_fade[w->window_type]) {
    set_fade(dpy, w, w->opacity * 1.0 / OPAQUE,
      0.0, fade_out_step, destroy_callback,
      False, True);
  } else
#endif
  {
    finish_destroy_win(dpy, w);
  }
}

#if 0
static void
dump_win(win *w) {
  printf("\t%08lx: %d x %d + %d + %d(%d)\n", w->id,
    w->a.width, w->a.height,
    w->a.x, w->a.y, w->a.border_width);
}


static void
dump_wins(void) {
  win *w;

  printf("windows:\n");
  for (w = list; w; w = w->next) {
    dump_win(w);
  }
}
#endif

static void
damage_win(Display *dpy, XDamageNotifyEvent *de) {
  win *w = find_win(de->drawable);

  if (unlikely(!w)) return;

#if CAN_DO_USABLE
  if (!w->usable) {
    if (w->damage_bounds.width == 0 || w->damage_bounds.height == 0) {
      w->damage_bounds = de->area;
    } else {
      if (de->area.x < w->damage_bounds.x) {
        w->damage_bounds.width += (w->damage_bounds.x - de->area.x);
        w->damage_bounds.x = de->area.x;
      }
      if (de->area.y < w->damage_bounds.y) {
        w->damage_bounds.height += (w->damage_bounds.y - de->area.y);
        w->damage_bounds.y = de->area.y;
      }
      if (de->area.x + de->area.width
          > w->damage_bounds.x + w->damage_bounds.width) {
        w->damage_bounds.width =
          de->area.x + de->area.width - w->damage_bounds.x;
      }
      if (de->area.y + de->area.height
          > w->damage_bounds.y + w->damage_bounds.height) {
        w->damage_bounds.height =
          de->area.y + de->area.height - w->damage_bounds.y;
      }
    }

#if 0
    printf("unusable damage %d, %d: %d x %d bounds %d, %d: %d x %d\n",
      de->area.x,
      de->area.y,
      de->area.width,
      de->area.height,
      w->damage_bounds.x,
      w->damage_bounds.y,
      w->damage_bounds.width,
      w->damage_bounds.height);
#endif

    if (w->damage_bounds.x <= 0
        && w->damage_bounds.y <= 0
        && w->a.width <= w->damage_bounds.x + w->damage_bounds.width
        && w->a.height <= w->damage_bounds.y + w->damage_bounds.height) {
      clip_changed = True;
      if (win_type_fade[w->window_type]) {
        set_fade(dpy, w, 0, get_opacity_percent(dpy, w),
                 fade_in_step, 0, True, True);
      }
      w->usable = True;
    }
  }

  if (w->usable)
#endif
  {
    /* The first damage paints the whole window at once. Later damage only
     * marks the window: its report stays unsubtracted, so the server sends
     * no more DamageNotify for it, and flush_damage subtracts it once just
     * before the next paint instead of once per application frame. */
    if (!w->damaged) {
      repair_win(dpy, w);
      /* now painted: a candidate for the unredirect check */
      if (w->damaged && unredir_fullscreen) g_unredir_check_needed = True;
    } else {
      w->damage_pending = true;
      g_damage_pending = True;
    }
  }
}

static int
error(Display *dpy, XErrorEvent *ev) {
  int o;
  const char *name = "Unknown";

  if (should_ignore(dpy, ev->serial)) {
    return 0;
  }

  if (ev->request_code == composite_opcode
      && ev->minor_code == X_CompositeRedirectSubwindows) {
    fprintf(stderr, "Another composite manager is already running\n");
    exit(1);
  }

  o = ev->error_code - xfixes_error;
  switch (o) {
    case BadRegion:
      name = "BadRegion";
      break;
    default:
      break;
  }

  o = ev->error_code - damage_error;
  switch (o) {
    case BadDamage:
      name = "BadDamage";
      break;
    default:
      break;
  }

  o = ev->error_code - render_error;
  switch (o) {
    case BadPictFormat:
      name ="BadPictFormat";
      break;
    case BadPicture:
      name ="BadPicture";
      break;
    case BadPictOp:
      name ="BadPictOp";
      break;
    case BadGlyphSet:
      name ="BadGlyphSet";
      break;
    case BadGlyph:
      name ="BadGlyph";
      break;
    default:
      break;
  }

  /* lean: at most 20 lines per second, so a client racing create/destroy
   * cannot flood the log; the count of dropped lines is printed with the
   * next error after the second ends. */
  static int64_t err_window;
  static int err_printed, err_dropped;
  int64_t now = get_time_in_milliseconds();
  if (now - err_window >= 1000) {
    if (err_dropped)
      fprintf(stderr, "%d more X errors suppressed\n", err_dropped);
    err_window = now;
    err_printed = err_dropped = 0;
  }
  if (err_printed >= 20) {
    err_dropped++;
    return 0;
  }
  err_printed++;
  fprintf(stderr, "error %d (%s) request %d minor %d serial %lu\n",
      ev->error_code, name, ev->request_code,
      ev->minor_code, ev->serial);

/*  abort();      this is just annoying to most people */
  return 0;
}

static void
expose_root(Display *dpy, Window root, XRectangle *rects, int nrects) {
  XFixesSetRegion(dpy, g_xregion_tmp, rects, nrects);
  add_damage(dpy, g_xregion_tmp);
}

#if DEBUG_EVENTS
static int
ev_serial(XEvent *ev) {
  if ((ev->type & 0x7f) != KeymapNotify) {
    return ev->xany.serial;
  }
  return NextRequest(ev->xany.display);
}

static char *
ev_name(XEvent *ev) {
  static char buf[128];
  // what?? switch (ev->type & 0x7f) {
  switch (ev->type) {
    case FocusIn:
      return "FocusIn";
    case FocusOut:
      return "FocusOut";
    case CreateNotify:
      return "CreateNotify";
    case ConfigureNotify:
      return "ConfigureNotify";
    case DestroyNotify:
      return "DestroyNotify";
    case Expose:
      return "Expose";
    case MapNotify:
      return "Map";
    case UnmapNotify:
      return "Unmap";
    case ReparentNotify:
      return "Reparent";
    case CirculateNotify:
      return "Circulate";
    case PropertyNotify:
      return "PropertyNotify";
    default:
      if (ev->type == damage_event + XDamageNotify) {
        return "Damage";
      }
      sprintf(buf, "Event %d", ev->type);
      return buf;
  }
}

static Window
ev_window(XEvent *ev) {
  switch (ev->type) {
    case Expose:
      return ev->xexpose.window;
    case MapNotify:
      return ev->xmap.window;
    case UnmapNotify:
      return ev->xunmap.window;
    case ReparentNotify:
      return ev->xreparent.window;
    case CirculateNotify:
      return ev->xcirculate.window;
    default:
      if (ev->type == damage_event + XDamageNotify) {
        return ((XDamageNotifyEvent *)ev)->drawable;
      }
      return 0;
  }
}
#endif

static bool
parse_int_option(const char *text, int min, int max, int *value) {
  char *end;
  long parsed;

  errno = 0;
  parsed = strtol(text, &end, 10);
  if (errno || end == text || *end != '\0' || parsed < min || parsed > max) {
    return false;
  }
  *value = (int)parsed;
  return true;
}

static bool
parse_double_option(const char *text, double min, double max, double *value) {
  char *end;
  double parsed;

  errno = 0;
  parsed = strtod(text, &end);
  if (errno || end == text || *end != '\0' || !isfinite(parsed)
      || parsed < min || parsed > max) {
    return false;
  }
  *value = parsed;
  return true;
}

static void
invalid_option(const char *option, const char *value) {
  fprintf(stderr, "Invalid value for %s: %s\n", option, value);
  exit(2);
}

void
usage(char *program, int exitcode) {
  fprintf(stderr, "%s v0.6.1\n", program);
  fprintf(stderr, "usage: %s [options]\n", program);

  fprintf(stderr,
      R"SOMERANDOMTEXT(Options
    -d display
    Which display should be managed
    -r radius
    The blur radius for shadows. (default 12)
    -o opacity
    The translucency for shadows. (default .75)
    -l left-offset
    The left offset for shadows. (default -15)
    -t top-offset
    The top offset for shadows. (default -15)
    -I fade-in-step
    Opacity change between steps while fading in. (default 0.028)
    -O fade-out-step
    Opacity change between steps while fading out. (default 0.03)
    -D fade-delta-time
    The time between steps in a fade in milliseconds. (default 10)
    -m opacity
    The opacity for menu, dropdown-menu, popup-menu, and combo windows. (default 1.0)
    -c
    Enable client-side shadows on windows.
    -C
    Avoid drawing shadows on dock/panel windows.
    -f
    Fade windows in/out when opening/closing.
    -F
    Fade windows during opacity changes.
    -i opacity
    Opacity of inactive windows. (0.0 - 1.0)
    -e opacity
    Opacity of window titlebars and borders. (0.0 - 1.0)
    -S
    Enable synchronous operation (for debugging).
    -h, --help
    Show this help text.
    --shadow-red value
    Red color value of shadow (0.0 - 1.0, defaults to 0).
    --shadow-green value
    Green color value of shadow (0.0 - 1.0, defaults to 0).
    --shadow-blue value
    Blue color value of shadow (0.0 - 1.0, defaults to 0).
    --refresh-rate N
    Refresh rate in Hz of the fallback paint timer (0 = autodetect via XRandR,
    default). Paints follow the display's vblank through the X Present
    extension, at most one per vblank, and the first change after idle paints
    at once; the rate then no longer limits paints. The timer paces paints
    only without Present, or while no vblank arrives (monitor off).
    --print-stats
    Print one-line rendering statistics once per second to stderr.
    vblanks counts vblank events; vblank-paints, first-paints (first change
    after idle, painted at once) and timer-paints (fallback timer) add up to
    paints.
    --unredir-fullscreen
    Unredirect only the topmost window of a monitor while it is opaque and
    covers its monitor, or covers it and sets _NET_WM_BYPASS_COMPOSITOR=1
    (=2 keeps it composited). Solid windows above it in an allow zone leave
    compositing with it; any other window above it that overlaps it brings it
    back at once. Other changes composite it again 1 s after they happen.
    --unredir-allow-zone WxH+X+Y
    With --unredir-fullscreen, look past solid windows that start inside this
    X geometry on their monitor and fit its width; the zone's height only
    bounds where a window starts, so a growing notification stack still
    counts (a negative offset anchors to the monitor's right or bottom edge),
    e.g. 620x360-0+40 for top-right dunst notifications. Up to 8 times.
    --unredir-allow-argb
    With --unredir-fullscreen, count a fully opaque 32-bit ARGB window as
    solid, e.g. dunst popups, which are always ARGB. A window that really is
    transparent then shows black where it is transparent.
    )SOMERANDOMTEXT"
  );
  fprintf(stderr, "\n");

  exit(exitcode);
}

static Bool
register_cm (Display *dpy)
{
  Window w;
  Atom a;
  static char net_wm_cm[] = "_NET_WM_CM_Sxx";

  snprintf (net_wm_cm, sizeof (net_wm_cm), "_NET_WM_CM_S%d", g_screen);
  a = XInternAtom (dpy, net_wm_cm, False);
  w = XGetSelectionOwner (dpy, a);
  if (w != None) {
    XTextProperty tp;
    char **strs;
    int count;
    Atom winNameAtom = XInternAtom (dpy, "_NET_WM_NAME", False);

    if (!XGetTextProperty (dpy, w, &tp, winNameAtom) &&
        !XGetTextProperty (dpy, w, &tp, XA_WM_NAME))
    {
      fprintf (stderr,
         "Another composite manager is already running (0x%lx)\n",
         (unsigned long) w);
      return False;
    }
    if (XmbTextPropertyToTextList (dpy, &tp, &strs, &count) == Success)
    {
      fprintf (stderr,
         "Another composite manager is already running (%s)\n", strs[0]);
      XFreeStringList (strs);
    }
    XFree (tp.value);
    return False;
  }

  w = XCreateSimpleWindow (dpy, RootWindow (dpy, g_screen), 0, 0, 1, 1, 0, None,
          None);

  Xutf8SetWMProperties (dpy, w, "fastcompmgr", "fastcompmgr", NULL, 0, NULL, NULL,
      NULL);

  XSetSelectionOwner (dpy, a, w, 0);
  return True;
}

static void run_configures(Display *dpy){
  win *w;
  for (w = list; w; w = w->next) {
    if (w->need_configure && !w->destroyed){
      do_configure_win(dpy, w);
    }
  }
}

/* Returns whether it painted. */
static Bool
do_paint(Display *dpy){
   int64_t started_at;
   int64_t submitted_at;

   if (!all_damage_is_dirty) return False;
   started_at = get_time_in_milliseconds();
   paint_all(dpy, all_damage, g_damage_bounds);
   if (synchronize) {
     XSync(dpy, False);
   } else {
     XFlush(dpy);
   }
   submitted_at = get_time_in_milliseconds();
   if (print_stats) {
     stats_paints++;
     stats_submit_ms += submitted_at - started_at;
   }
   g_last_paint_ms = submitted_at;
   all_damage_is_dirty = False;
   clip_changed = False;
   return True;
}

static void
report_stats(void) {
  int64_t now;
  int64_t elapsed;

  if (!print_stats) return;
  now = get_time_in_milliseconds();
  if (!stats_started_ms) {
    stats_started_ms = now;
    return;
  }
  elapsed = now - stats_started_ms;
  if (elapsed < 1000) return;

  fprintf(stderr,
    "fastcompmgr stats: events=%llu damage=%llu paints=%llu vblanks=%llu vblank-paints=%llu first-paints=%llu timer-paints=%llu direct-paints=%llu hidden-damage=%llu skipped-windows=%llu shadows=%llu submit-ms=%llu interval-ms=%lld\n",
    (unsigned long long)stats_events,
    (unsigned long long)stats_damage_events,
    (unsigned long long)stats_paints,
    (unsigned long long)stats_vblanks,
    (unsigned long long)stats_vblank_paints,
    (unsigned long long)stats_first_paints,
    (unsigned long long)stats_timer_paints,
    (unsigned long long)stats_direct_paints,
    (unsigned long long)stats_hidden_damage,
    (unsigned long long)stats_skipped_windows,
    (unsigned long long)stats_shadow_windows,
    (unsigned long long)stats_submit_ms,
    (long long)elapsed);
  stats_events = stats_damage_events = stats_paints = 0;
  stats_vblanks = stats_vblank_paints = stats_first_paints = 0;
  stats_timer_paints = stats_direct_paints = 0;
  stats_hidden_damage = stats_skipped_windows = 0;
  stats_shadow_windows = stats_submit_ms = 0;
  stats_started_ms = now;
}

/* --unredir-fullscreen: read the monitors (whole root without RandR 1.5)
 * and resolve the allow zones on each of them. */
static void
update_unredir_layout(void) {
  int ev_base, err_base, n = 0, i, m;
  XRRMonitorInfo *mons = NULL;

  if (!unredir_fullscreen) return;
  if (XRRQueryExtension(dpy, &ev_base, &err_base))
    mons = XRRGetMonitors(dpy, root, True, &n);
  g_nmonitors = 0;
  for (i = 0; mons && i < n && i < UNREDIR_MAX_MONITORS; i++) {
    g_monitors[g_nmonitors++] = (unredir_zone){
      mons[i].x, mons[i].y, mons[i].width, mons[i].height };
  }
  if (mons) XRRFreeMonitors(mons);
  if (!g_nmonitors) {
    g_monitors[0] = (unredir_zone){ 0, 0, root_width, root_height };
    g_nmonitors = 1;
  }

  g_unredir_nzones = 0;
  for (m = 0; m < g_nmonitors; m++) {
    for (i = 0; i < g_unredir_nspecs; i++) {
      g_unredir_zones[g_unredir_nzones++] = unredir_zone_resolve(
        &g_unredir_zone_specs[i], &g_monitors[m]);
    }
  }
}

/* Is this a painted window the unredirect decision looks at? */
static bool
win_unredir_candidate(win *w) {
  return w->a.map_state == IsViewable && !w->destroyed
    && w->a.class != InputOnly && w->damaged
    && w->hidden_type != HIDDEN_YES;
}

/* A ConfigureNotify waits for the next paint (run_configures applies it);
 * decide on its geometry without applying it early. */
static unredir_win
win_to_unredir(win *w) {
  const XConfigureEvent *ce = &w->queue_configure;
  bool pending = w->need_configure;
  int bw = pending ? ce->border_width : w->a.border_width;

  return (unredir_win){
    pending ? ce->x : w->a.x, pending ? ce->y : w->a.y,
    (pending ? ce->width : w->a.width) + bw * 2,
    (pending ? ce->height : w->a.height) + bw * 2,
    unredir_counts_solid(w->mode == WINDOW_SOLID, w->mode == WINDOW_ARGB,
                         OPACITY_IS_OPAQUE(w->opacity), HAS_FRAME_OPACITY(w),
                         unredir_allow_argb),
    w->bypass_compositor };
}

/* Unredirect this one window; root's RedirectSubwindows gave each child its
 * own redirect owned by us, so only this child leaves compositing. */
static void
unredirect_win(Display *dpy, win *w) {
  XCompositeUnredirectWindow(dpy, w->id, CompositeRedirectManual);
  /* It draws straight to the screen now; its pixmap is stale. */
#if HAS_NAME_WINDOW_PIXMAP
  if (w->pixmap) {
    set_ignore(dpy, NextRequest(dpy));
    XFreePixmap(dpy, w->pixmap);
    w->pixmap = None;
  }
#endif
  if (w->picture) {
    set_ignore(dpy, NextRequest(dpy));
    XRenderFreePicture(dpy, w->picture);
    w->picture = None;
  }
  g_unredir_count++;
  clip_changed = True;
  set_paint_ignore_region_dirty();
  if (print_stats)
    fprintf(stderr, "fastcompmgr: unredirected window 0x%lx%s\n", w->id,
      w->unredir_companion ? " (above game)" : "");
}

/* repair_win left the damage of an unredirected window unsubtracted, which
 * stops its events; subtract it so the next drawing reports again. */
static void
unredir_rearm_damage(Display *dpy, win *w) {
  if (!w->damage) return;
  set_ignore(dpy, NextRequest(dpy));
  XDamageSubtract(dpy, w->damage, None, None);
}

/* Composite the window again; paint_all re-creates its pixmap and picture. */
static void
redirect_win(Display *dpy, win *w) {
  g_unredir_count--;
  XCompositeRedirectWindow(dpy, w->id, CompositeRedirectManual);
  unredir_rearm_damage(dpy, w);
  win_extents(dpy, w);
  add_extents_damage(dpy, w);
  clip_changed = True;
  set_paint_ignore_region_dirty();
  if (print_stats)
    fprintf(stderr, "fastcompmgr: redirected window 0x%lx%s\n", w->id,
      w->unredir_companion ? " (above game)" : "");
}

/* An unredirected window is unmapped or destroyed: redirect it again right
 * away if it still exists, and forget its state. */
static void
unredir_drop_win(Display *dpy, win *w, Bool exists) {
  if (!w->unredir.unredirected && !w->unredir_companion) return;
  w->unredir = (unredir_state){0};
  w->unredir_companion = false;
  g_unredir_count--;
  if (exists) {
    /* it may be gone already by the time we see the UnmapNotify */
    set_ignore(dpy, NextRequest(dpy));
    XCompositeRedirectWindow(dpy, w->id, CompositeRedirectManual);
    unredir_rearm_damage(dpy, w);
  }
  clip_changed = True;
  set_paint_ignore_region_dirty();
  if (print_stats)
    fprintf(stderr, "fastcompmgr: dropped unredirected window 0x%lx\n", w->id);
}

/* Does an unredirected window stacked above w hide all of it?
 * lean: only the game (not allow-zone companions) counts as a cover, and its
 * bounding rectangle is used; a shaped game would hide less. */
static bool
win_unredir_covered(win *w) {
  unredir_win uw;

  if (!g_unredir_count || w->a.map_state != IsViewable || w->destroyed)
    return false;
  uw = win_to_unredir(w);
  for (win *p = list; p != w; p = p->next) {
    unredir_win pw;

    if (!p) return false;
    if (!p->unredir.unredirected || p->destroyed
        || p->a.map_state != IsViewable) continue;
    pw = win_to_unredir(p);
    if (unredir_win_covers(&pw, &uw)) return true;
  }
  return false;
}

/* repair_win left the damage of a window hidden under an unredirected one
 * unsubtracted; subtract it so it reports again, and repaint all of it. */
static void
unredir_unpark_win(Display *dpy, win *w) {
  w->unredir_parked = false;
  unredir_rearm_damage(dpy, w);
  if (w->a.map_state == IsViewable && !w->destroyed) {
    win_extents(dpy, w);
  add_extents_damage(dpy, w);
    w->damaged = 1;
  }
}

/* Is a delayed redirect due now? */
static bool
unredir_redirect_due(int64_t now) {
  if (!g_unredir_count) return false;
  for (win *w = list; w; w = w->next) {
    if (unredir_timeout(&w->unredir, now) == 0) return true;
  }
  return false;
}

/* --unredir-fullscreen: per monitor, find the top painted window and
 * unredirect it alone if it covers that monitor opaquely (or asks to bypass
 * the compositor); redirect windows whose condition stayed false 1 s. */
static void
check_unredir(Display *dpy) {
  unredir_walk walk = {0};
  int64_t now;
  win *w;

  if (!unredir_fullscreen) return;
  now = get_time_in_milliseconds();
  /* Only events change the decision; win_to_unredir reads pending
   * geometry, so the configures still wait for the paint throttle. */
  if (!g_unredir_check_needed && !unredir_redirect_due(now)) return;
  g_unredir_check_needed = False;
  for (w = list; w; w = w->next) {
    bool want = false;
    int delay = UNREDIR_DELAY_MS;

    if (win_unredir_candidate(w)) {
      unredir_win uw = win_to_unredir(w);
      want = unredir_walk_window(&walk, &uw, g_monitors, g_nmonitors,
                                 g_unredir_zones, g_unredir_nzones);
      /* Still covering its monitor, but a window above it that cannot be
       * shown with it (e.g. the Alt-Tab list) took the top: redirect at once
       * so that window is visible. */
      int m = want || !w->unredir.unredirected ? -1
        : unredir_covered_monitor(&uw, g_monitors, g_nmonitors);
      if (m >= 0 && unredir_top_qualifies(uw.bypass, uw.solid, uw.x, uw.y,
                                          uw.width, uw.height, &g_monitors[m])) {
        for (win *p = list; p != w; p = p->next) {
          unredir_win pw;
          if (!win_unredir_candidate(p)) continue;
          pw = win_to_unredir(p);
          if (unredir_blocks(&pw, &uw, &g_monitors[m],
                             &g_unredir_zones[m * g_unredir_nspecs],
                             g_unredir_nspecs)) {
            delay = 0;
            break;
          }
        }
      }
    }
    switch (unredir_step(&w->unredir, want, now, delay)) {
      case UNREDIR_UNREDIRECT: unredirect_win(dpy, w); break;
      case UNREDIR_REDIRECT: redirect_win(dpy, w); break;
      case UNREDIR_KEEP: break;
    }
  }

  /* Solid windows in an allow zone above an unredirected game, overlapping
   * it, leave compositing with it, so the X server stacks them; they follow
   * the game back at once. */
  for (w = list; g_unredir_count && w; w = w->next) {
    bool want = false;

    if (w->unredir.unredirected) continue;
    if (win_unredir_candidate(w)) {
      unredir_win pw = win_to_unredir(w);
      for (win *g = w->next; g && !want; g = g->next) {
        unredir_win gw;
        int m;

        if (!g->unredir.unredirected) continue;
        gw = win_to_unredir(g);
        m = unredir_covered_monitor(&gw, g_monitors, g_nmonitors);
        want = m >= 0 && unredir_companion_qualifies(&pw, &gw,
          &g_unredir_zones[m * g_unredir_nspecs], g_unredir_nspecs);
      }
    }
    if (want && !w->unredir_companion) {
      w->unredir_companion = true;
      unredirect_win(dpy, w);
    } else if (!want && w->unredir_companion) {
      redirect_win(dpy, w);
      w->unredir_companion = false;
    }
  }

  /* A cover was redirected, unmapped, moved or restacked: repaint what it
   * hid. */
  for (w = list; w; w = w->next) {
    if (w->unredir_parked && !win_unredir_covered(w))
      unredir_unpark_win(dpy, w);
  }
}

/* Subtract the damage damage_win marked, once per paint. A window unmapped
 * since has nothing to paint; re-arm its report only. */
static void
flush_damage(Display *dpy) {
  if (!g_damage_pending) return;
  g_damage_pending = False;
  for (win *w = list; w; w = w->next) {
    if (!w->damage_pending) continue;
    w->damage_pending = false;
    if (w->destroyed || !w->damage) continue;
    if (w->damaged) repair_win(dpy, w);
    else unredir_rearm_damage(dpy, w);
  }
}

/* Vblank pacing: at most one paint per vblank, the first change after idle
 * at once. Fades step when a paint is allowed, so once per vblank. */
static void
check_paint_vblank(Display *dpy){
  int64_t now = get_time_in_milliseconds();
  Bool wants = g_configure_needed || all_damage_is_dirty || g_damage_pending
    || fades;
  pace_action action = pace_decide(&g_pace, wants, now, g_paint_interval_ms);
  uint64_t *paint_stat = &stats_first_paints;
  uint64_t target_msc;
  uint32_t serial;

  switch (action) {
    case PACE_IDLE:
    case PACE_HOLD:
      break;
    case PACE_WATCHDOG:
      pace_abandon(&g_pace);
      paint_stat = &stats_timer_paints;
      /* fall through */
    case PACE_PAINT:
      if (action == PACE_PAINT && !g_pace.painted_since_vblank
          && now - g_pace.last_msc_ms < g_paint_interval_ms)
        paint_stat = &stats_vblank_paints;
      if (fade_timeout() == 0) {
        run_fades(dpy);
        /* a finished fade can make a window opaque */
        g_unredir_check_needed = True;
      }
      if (g_configure_needed) {
        g_configure_needed = False;
        run_configures(dpy);
      }
      flush_damage(dpy);
      if (do_paint(dpy)) {
        pace_painted(&g_pace, g_last_paint_ms);
        if (print_stats) (*paint_stat)++;
      } else {
        /* Only hidden damage: pace its re-arm like a paint, or a hidden
         * animating window would be re-armed once per frame. */
        pace_painted(&g_pace, now);
      }
      break;
    case PACE_ARM:
    case PACE_QUERY:
      /* sent by the XPending() flush before the next poll() */
      serial = pace_arm(&g_pace, action == PACE_QUERY, now, &target_msc);
      XPresentNotifyMSC(dpy, root, serial, target_msc, 0, 0);
      break;
  }
}

static void
check_paint(Display *dpy){
  if (g_vblank_pacing) {
    check_unredir(dpy);
    check_paint_vblank(dpy);
    return;
  }
  if (fade_timeout() == 0) {
    run_fades(dpy);
    /* a finished fade can make a window opaque */
    g_unredir_check_needed = True;
  }
  check_unredir(dpy);

  if (g_configure_needed || all_damage_is_dirty || g_damage_pending) {
    int64_t now = get_time_in_milliseconds();
    if (now - g_last_paint_ms >= g_paint_interval_ms) {
      if (g_configure_needed) {
        g_configure_needed = False;
        run_configures(dpy);
      }
      flush_damage(dpy);
      /* Only hidden damage: pace its re-arm like a paint, or a hidden
       * animating window would be re-armed once per frame. */
      if (!all_damage_is_dirty) g_last_paint_ms = now;
      if (do_paint(dpy) && print_stats) stats_timer_paints++;
    }
  }
}

static int
paint_timeout(void) {
  int timeout = fade_timeout();

  if (g_vblank_pacing) {
    Bool dirty = g_configure_needed || all_damage_is_dirty || g_damage_pending;
    /* While a notify is pending the vblank steps the fades, not the fade
     * timer; the wait is then the watchdog's, or none when nothing is left
     * to paint. */
    if (dirty || g_pace.notify_pending)
      timeout = pace_timeout(&g_pace, dirty || fades,
        get_time_in_milliseconds(), g_paint_interval_ms);
  } else if (g_configure_needed || all_damage_is_dirty || g_damage_pending) {
    int64_t remaining = g_paint_interval_ms
      - (get_time_in_milliseconds() - g_last_paint_ms);
    int paint_wait = remaining <= 0 ? 0
      : remaining > INT_MAX ? INT_MAX : (int)remaining;
    if (timeout < 0 || paint_wait < timeout) timeout = paint_wait;
  }
  if (unredir_fullscreen) {
    int redirect_wait = g_unredir_check_needed ? 0 : -1;
    if (g_unredir_count && !g_unredir_check_needed) {
      int64_t now = get_time_in_milliseconds();
      for (win *w = list; w; w = w->next) {
        int wait = unredir_timeout(&w->unredir, now);
        if (wait >= 0 && (redirect_wait < 0 || wait < redirect_wait))
          redirect_wait = wait;
      }
    }
    if (redirect_wait >= 0 && (timeout < 0 || redirect_wait < timeout))
      timeout = redirect_wait;
  }
  return timeout;
}

/* Events whose synthetic (XSendEvent) copies must not change our state. */
static Bool
is_forgeable_event(int type) {
  switch (type) {
    case CreateNotify:
    case ConfigureNotify:
    case DestroyNotify:
    case MapNotify:
    case UnmapNotify:
    case ReparentNotify:
    case CirculateNotify:
    case Expose:
    case FocusIn:
    case FocusOut:
    case PropertyNotify:
      return True;
    default:
      return False;
  }
}


int
main(int argc, char **argv) {
  const static struct option longopt[] = {
    { "shadow-red", required_argument, NULL, 0 },
    { "shadow-green", required_argument, NULL, 0 },
    { "shadow-blue", required_argument, NULL, 0 },
    { "help", no_argument, NULL, 0 },
    { "refresh-rate", required_argument, NULL, 0 },
    { "print-stats", no_argument, NULL, 0 },
    { "unredir-fullscreen", no_argument, NULL, 0 },
    { "unredir-allow-zone", required_argument, NULL, 0 },
    { "unredir-allow-argb", no_argument, NULL, 0 },
    { 0, 0, 0, 0 },
  };

  XEvent ev;
  Window root_return, parent_return;
  Window *children;
  unsigned int nchildren;
  int i;
  XRectangle *expose_rects = 0;
  int size_expose = 0;
  int n_expose = 0;
  struct pollfd ufd;
  int p;
  int composite_major, composite_minor;
  double shadow_red = 0.0;
  double shadow_green = 0.0;
  double shadow_blue = 0.0;
  int g_override_refresh_rate = 0;
  char *display = 0;
  int o;
  int longopt_idx;
  Bool no_dock_shadow = False;
  if(!event_init()){
    exit(1);
  }

  for (i = 0; i < NUM_WINTYPES; ++i) {
    win_type_fade[i] = False;
    win_type_shadow[i] = False;
    win_type_opacity[i] = 1.0;
  }

  while ((o = getopt_long(argc, argv, "D:I:O:d:r:o:m:l:t:i:e:schnfFCaS",
                          longopt, &longopt_idx)) != -1) {
    switch (o) {
       // Long options
      case 0:
        switch (longopt_idx) {
          case 0: if (!parse_double_option(optarg, 0, 1, &shadow_red)) invalid_option("--shadow-red", optarg); break;
          case 1: if (!parse_double_option(optarg, 0, 1, &shadow_green)) invalid_option("--shadow-green", optarg); break;
          case 2: if (!parse_double_option(optarg, 0, 1, &shadow_blue)) invalid_option("--shadow-blue", optarg); break;
          case 3: usage(argv[0], 0); break;
          case 4: {
            if (!parse_int_option(optarg, 0, 1000, &g_override_refresh_rate))
              invalid_option("--refresh-rate", optarg);
            break;
          }
          case 5: print_stats = True; break;
          case 6: unredir_fullscreen = True; break;
          case 7: {
            int zx = 0, zy = 0;
            unsigned int zw = 0, zh = 0;
            int zflags = XParseGeometry(optarg, &zx, &zy, &zw, &zh);
            if (!(zflags & WidthValue) || !(zflags & HeightValue)
                || zw == 0 || zh == 0 || zw > 65535 || zh > 65535)
              invalid_option("--unredir-allow-zone", optarg);
            if (g_unredir_nspecs >= UNREDIR_MAX_ZONES) {
              fprintf(stderr, "At most %d --unredir-allow-zone options are allowed.\n",
                UNREDIR_MAX_ZONES);
              exit(2);
            }
            g_unredir_zone_specs[g_unredir_nspecs++] = (unredir_zone_spec){
              zx, zy, (int)zw, (int)zh,
              (zflags & XNegative) != 0, (zflags & YNegative) != 0 };
            break;
          }
          case 8: unredir_allow_argb = True; break;
          default:
            fprintf(stderr, "Bug, unhandeled longopt_idx %d\n", longopt_idx);
            exit(2);
        }
        break;
      // Short options
      case 'd':
        display = optarg;
        break;
      case 'D':
        if (!parse_int_option(optarg, 1, 10000, &fade_delta)) invalid_option("-D", optarg);
        break;
      case 'I':
        if (!parse_double_option(optarg, 0.0001, 1.0, &fade_in_step)) invalid_option("-I", optarg);
        break;
      case 'O':
        if (!parse_double_option(optarg, 0.0001, 1.0, &fade_out_step)) invalid_option("-O", optarg);
        break;
      case 'c':
        for (i = 1; i < NUM_WINTYPES; ++i) {
          win_type_shadow[i] = True;
        }
        win_type_shadow[WINTYPE_DESKTOP] = False;
        // ponytail: menus/popups/tooltips are override_redirect and often
        // ARGB/CSD, so we only know their (oversized) window rect, not the
        // visible shape. A rect shadow then renders as a transparent box
        // around the popup. Skip shadows for these transient types (same as
        // the typical picom shadow-exclude). Upgrade path: honor
        // _NET_WM_OPAQUE_REGION / XShape to draw shape-correct shadows.
        win_type_shadow[WINTYPE_MENU] = False;
        win_type_shadow[WINTYPE_DROPDOWN_MENU] = False;
        win_type_shadow[WINTYPE_POPUP_MENU] = False;
        win_type_shadow[WINTYPE_TOOLTIP] = False;
        win_type_shadow[WINTYPE_COMBO] = False;
        break;
      case 'h': usage(argv[0], 0); break;
      case 'C':
        no_dock_shadow = True;
        break;
      case 'm':
        if (!parse_double_option(optarg, 0, 1, &win_type_opacity[WINTYPE_MENU])) invalid_option("-m", optarg);
        win_type_opacity[WINTYPE_DROPDOWN_MENU] = win_type_opacity[WINTYPE_MENU];
        win_type_opacity[WINTYPE_POPUP_MENU] = win_type_opacity[WINTYPE_MENU];
        win_type_opacity[WINTYPE_COMBO] = win_type_opacity[WINTYPE_MENU];
        break;
      case 'f':
        for (i = 1; i < NUM_WINTYPES; ++i) {
          win_type_fade[i] = True;
        }
        break;
      case 'F':
        fade_trans = True;
        break;
      case 'S':
        synchronize = True;
        break;
      case 'r':
        if (!parse_int_option(optarg, 1, 256, &shadow_radius)) invalid_option("-r", optarg);
        break;
      case 'o':
        if (!parse_double_option(optarg, 0, 1, &shadow_opacity)) invalid_option("-o", optarg);
        break;
      case 'l':
        if (!parse_int_option(optarg, -65535, 65535, &shadow_offset_x)) invalid_option("-l", optarg);
        break;
      case 't':
        if (!parse_int_option(optarg, -65535, 65535, &shadow_offset_y)) invalid_option("-t", optarg);
        break;
      case 'i':
        if (!parse_double_option(optarg, 0, 1, &inactive_opacity)) invalid_option("-i", optarg);
        break;
      case 'e':
        if (!parse_double_option(optarg, 0, 1, &frame_opacity)) invalid_option("-e", optarg);
        break;
      case 'n':
      case 'a':
      case 's':
        fprintf(stderr, "Warning: "
          "-n, -a, and -s have been removed.\n");
        break;
      default:
        usage(argv[0], 1);
        break;
    }
  }

  if (optind != argc) {
    fprintf(stderr, "Unexpected argument: %s\n", argv[optind]);
    usage(argv[0], 1);
  }

  if (g_unredir_nspecs && !unredir_fullscreen) {
    fprintf(stderr, "Warning: --unredir-allow-zone has no effect "
      "without --unredir-fullscreen.\n");
    g_unredir_nspecs = 0;
  }

  if (unredir_allow_argb && !unredir_fullscreen) {
    fprintf(stderr, "Warning: --unredir-allow-argb has no effect "
      "without --unredir-fullscreen.\n");
    unredir_allow_argb = False;
  }

  if (no_dock_shadow) {
    win_type_shadow[WINTYPE_DOCK] = False;
  }

  dpy = XOpenDisplay(display);
  if (!dpy) {
    fprintf(stderr, "Can't open display\n");
    exit(1);
  }
  g_dpy = dpy;

  XSetErrorHandler(error);
  if (synchronize) {
    XSynchronize(dpy, 1);
  }

  g_screen = DefaultScreen(dpy);
  root = RootWindow(dpy, g_screen);

  if (!XRenderQueryExtension(dpy, &render_event, &render_error)) {
    fprintf(stderr, "No render extension\n");
    exit(1);
  }

  if (!XQueryExtension(dpy, COMPOSITE_NAME, &composite_opcode,
                       &composite_event, &composite_error)) {
    fprintf(stderr, "No composite extension\n");
    exit(1);
  }

  XCompositeQueryVersion(dpy, &composite_major, &composite_minor);

#if HAS_NAME_WINDOW_PIXMAP
  if (composite_major > 0 || composite_minor >= 2) {
    has_name_pixmap = True;
  }
#endif

  if (!XDamageQueryExtension(dpy, &damage_event, &damage_error)) {
    fprintf(stderr, "No damage extension\n");
    exit(1);
  }

  if (!XFixesQueryExtension(dpy, &xfixes_event, &xfixes_error)) {
    fprintf(stderr, "No XFixes extension\n");
    exit(1);
  }

  has_shape = XShapeQueryExtension(dpy, &shape_event, &shape_error);

  if(! register_cm(dpy))
    exit(1);

  /* get atoms */
  atom_opacity = XInternAtom(dpy,
    "_NET_WM_WINDOW_OPACITY", False);
  atom_win_type = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE", False);
  atom_pixmap = XInternAtom(dpy,
    "PIXMAP", False);
  atom_wm_state = XInternAtom(dpy,
    "WM_STATE", False);
  atom_net_frame_extents = XInternAtom(dpy,
    "_NET_FRAME_EXTENTS", False);
  atom_gtk_frame_extents = XInternAtom(dpy,
    "_GTK_FRAME_EXTENTS", False);
  atom_net_wm_state = XInternAtom(dpy,
    "_NET_WM_STATE", False);
  atom_net_wm_state_hidden = XInternAtom (dpy,
    "_NET_WM_STATE_HIDDEN", False);
  atom_net_wm_state_focused = XInternAtom (dpy,
    "_NET_WM_STATE_FOCUSED", False);
  atom_net_active_window = XInternAtom (dpy,
    "_NET_ACTIVE_WINDOW", False);
  atom_net_wm_bypass_compositor = XInternAtom (dpy,
    "_NET_WM_BYPASS_COMPOSITOR", False);
  win_type[WINTYPE_DESKTOP] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_DESKTOP", False);
  win_type[WINTYPE_DOCK] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_DOCK", False);
  win_type[WINTYPE_TOOLBAR] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_TOOLBAR", False);
  win_type[WINTYPE_MENU] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_MENU", False);
  win_type[WINTYPE_UTILITY] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_UTILITY", False);
  win_type[WINTYPE_SPLASH] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_SPLASH", False);
  win_type[WINTYPE_DIALOG] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_DIALOG", False);
  win_type[WINTYPE_NORMAL] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_NORMAL", False);
  win_type[WINTYPE_DROPDOWN_MENU] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_DROPDOWN_MENU", False);
  win_type[WINTYPE_POPUP_MENU] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_POPUP_MENU", False);
  win_type[WINTYPE_TOOLTIP] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_TOOLTIP", False);
  win_type[WINTYPE_NOTIFY] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_NOTIFICATION", False);
  win_type[WINTYPE_COMBO] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_COMBO", False);
  win_type[WINTYPE_DND] = XInternAtom(dpy,
    "_NET_WM_WINDOW_TYPE_DND", False);

  gaussian_map = make_gaussian_map(dpy, shadow_radius);
  if (!gaussian_map) {
    fprintf(stderr, "Unable to allocate the shadow blur map.\n");
    exit(1);
  }
  presum_gaussian(gaussian_map);

  if(!root_init()){
    exit(1);
  }
  update_unredir_layout();

  {
    // ponytail: XRRConfigCurrentRate is legacy/per-screen; one global cap. Per-output refresh only if mixed-rate multi-monitor matters.
    int randr_event_base, randr_error_base;
    XRRScreenConfiguration *cfg = XRRQueryExtension(dpy, &randr_event_base,
        &randr_error_base) ? XRRGetScreenInfo(dpy, root) : NULL;
    short rate = cfg ? XRRConfigCurrentRate(cfg) : 0;
    if (cfg) XRRFreeScreenConfigInfo(cfg);
    if (cfg && unredir_fullscreen) {
      /* re-read the monitors when the layout changes */
      g_randr_event = randr_event_base;
      XRRSelectInput(dpy, root, RRScreenChangeNotifyMask);
    }
    g_paint_interval_ms = (rate > 0) ? ((1000 + rate - 1) / rate) : 16;
    if (g_override_refresh_rate > 0)
      g_paint_interval_ms = (1000 + g_override_refresh_rate - 1) / g_override_refresh_rate;
    if (g_paint_interval_ms < 1) g_paint_interval_ms = 1;  // ponytail: floor; interval 0 would disable throttle + spin
  }

  {
    int present_event_base, present_error_base;
    if (XPresentQueryExtension(dpy, &g_present_opcode, &present_event_base,
          &present_error_base)) {
      XPresentSelectInput(dpy, root, PresentCompleteNotifyMask);
      g_vblank_pacing = True;
    }
    if (print_stats)
      fprintf(stderr, "fastcompmgr stats: pacing=%s fallback-interval-ms=%d\n",
        g_vblank_pacing ? "vblank" : "timer", g_paint_interval_ms);
  }

  black_picture = solid_picture(dpy, True, 1, 0, 0, 0);

  // Allow for user-defined shadow color:
  if (!shadow_red && !shadow_green && !shadow_blue)
    cshadow_picture = black_picture;
  else
    cshadow_picture = solid_picture(dpy, True, 1,
        shadow_red, shadow_green, shadow_blue);

  all_damage = XFixesCreateRegion(dpy, 0, 0);
  all_damage_is_dirty = False;
  g_xregion_tmp = XFixesCreateRegion(dpy, 0, 0);
  screen_damage = XFixesCreateRegion(dpy, 0, 0);

  clip_changed = True;
  XGrabServer(dpy);

  XCompositeRedirectSubwindows(
    dpy, root, CompositeRedirectManual);

  XSelectInput(dpy, root,
    SubstructureNotifyMask
    | ExposureMask
    | StructureNotifyMask
    | PropertyChangeMask);

  XQueryTree(dpy, root, &root_return,
    &parent_return, &children, &nchildren);

  for (i = 0; i < nchildren; i++) {
    add_win(dpy, children[i], i ? children[i-1] : None);
  }

  XFree(children);

  XUngrabServer(dpy);

  ufd.fd = ConnectionNumber(dpy);
  ufd.events = POLLIN;

  {
    XRectangle root_rect = { .x=0, .y=0,
                             .width=root_width , .height=root_height };
    XFixesSetRegion(dpy, g_xregion_tmp, &root_rect, 1);
    paint_all(dpy, g_xregion_tmp, DAMAGE_BOUNDS_ALL);
    if (synchronize) {
      XSync(dpy, False);
    } else {
      XFlush(dpy);
    }
    g_last_paint_ms = get_time_in_milliseconds();
    pace_painted(&g_pace, g_last_paint_ms);
  }

  for (;;) {
    unsigned int events_processed = 0;

    /*    dump_wins(); */
    for (;;) {
      // XPending() flushes, then reads what the socket holds without
      // blocking. Readable data is not always an event (an error, or a
      // reply), and XNextEvent() would then block past the paint deadline,
      // so after poll() look again instead of assuming an event is there.
      if (!XPending(dpy)) {
        int poll_result = poll(&ufd, 1, paint_timeout());
        if (unlikely(poll_result == 0)) {
          check_paint(dpy);
          break;
        }
        if (likely(poll_result > 0 || errno == EINTR)) continue;
      }

      XNextEvent(dpy, &ev);
      if (print_stats) stats_events++;
      if (g_vblank_pacing && ev.type == GenericEvent
          && ev.xcookie.extension == g_present_opcode) {
        if (XGetEventData(dpy, &ev.xcookie)) {
          if (ev.xcookie.evtype == PresentCompleteNotify) {
            XPresentCompleteNotifyEvent *ce = ev.xcookie.data;
            if (ce->kind == PresentCompleteKindNotifyMSC
                && pace_event(&g_pace, ce->serial_number, ce->msc,
                     get_time_in_milliseconds())
                && print_stats)
              stats_vblanks++;
          }
          XFreeEventData(dpy, &ev.xcookie);
        }
        goto next_event;
      }
      /* A window's drawing does not change the unredirect decision; its
       * first damage does (damage_win flags it), and so do only some
       * properties (the PropertyNotify case flags those). */
      if (unredir_fullscreen && ev.type != damage_event + XDamageNotify
          && ev.type != PropertyNotify)
        g_unredir_check_needed = True;

      if (likely((ev.type & 0x7f) != KeymapNotify)) {
        discard_ignore(dpy, ev.xany.serial);
      }

#if DEBUG_EVENTS
      fprintf(stderr, "event %s serial 0x%08x window 0x%08lx\n",
          ev_name(&ev), ev_serial(&ev), ev_window(&ev));
#endif

      // Window tracking and root size follow the server alone: any client
      // can XSendEvent() forged structure or Expose events to the root.
      if (unlikely(ev.xany.send_event) && is_forgeable_event(ev.type))
        goto next_event;

      switch (ev.type) {
        case FocusIn: {
          if (!inactive_opacity) break;

          // stop focusing windows the cursor is over.
          // with this, windows dont focus right after being
          // deiconified, this needs to be fixed by blocking
          // the right kind of FocusOut event
          if (ev.xfocus.detail == NotifyPointer) break;

          win *fw = find_win(ev.xfocus.window);
          if (IS_NORMAL_WIN(fw) && ! fw->userdefined_opacity) {
            set_opacity(dpy, fw, OPAQUE);
          }
          break;
        }
        case FocusOut: {
          if (!inactive_opacity) break;

          // this fixes deiconify refocus
          // need != notifygrab here otherwise windows wont
          // lower opacity when grabbed for dragging
          if (ev.xfocus.mode != NotifyGrab
              && ev.xfocus.detail == NotifyVirtual) break;

          win *fw = find_win(ev.xfocus.window);
          if (IS_NORMAL_WIN(fw) && ! fw->userdefined_opacity) {
            set_opacity(dpy, fw, INACTIVE_OPACITY);
          }
          break;
        }
        case CreateNotify:
          //if (ev.xcreatewindow.override_redirect) break;
          add_win(dpy, ev.xcreatewindow.window, 0);
          break;
        case ConfigureNotify:
          handle_ConfigureNotify(dpy, &ev.xconfigure);
          break;
        case DestroyNotify:
          invalidate_client_cache(ev.xdestroywindow.window);
          destroy_win(dpy, ev.xdestroywindow.window, True);
          break;
        case MapNotify:
          map_win(dpy, ev.xmap.window, ev.xmap.serial, True);
          break;
        case UnmapNotify:
          unmap_win(dpy, ev.xunmap.window, True);
          break;
        case ReparentNotify:
          invalidate_client_cache(ev.xreparent.window);
          // Reparent for instance occurs, when the window manager restarts. In the
          // process, events we registered for previously are lost. Events for toplevel
          // windows, as well as PropertyChange events for non-toplevel clients are
          // re-registered in add_win. However, *afterwards* the client may be reparented
          // *again*, from root to its corresponding toplevel window. Thus, we have to
          // register client events again!
          // Note that currently we do NOT check for "stale" window states. Possibly,
          // a hidden window where the client is reparented may remain hidden.
          // I did not see this in pracice though, since we take the _NET_WM_STATE_HIDDEN
          // from the client window and the client *should* be tied to its toplevel window.
          if (ev.xreparent.parent == root) {
            add_win(dpy, ev.xreparent.window, 0);
          } else {
            add_damage_if_hidden_changed(ev.xreparent.window, true);
            // FIXME: we only manage toplevel windows, so does this EVER fire?
            destroy_win(dpy, ev.xreparent.window, True);
          }
          break;
        case CirculateNotify:
          circulate_win(dpy, &ev.xcirculate);
          break;
        case Expose:
          if (ev.xexpose.window == root) {
            int more = ev.xexpose.count + 1;
            if (n_expose == size_expose) {
            if (expose_rects) {
                XRectangle *new_rects = realloc(expose_rects,
                  (size_expose + more) * sizeof(XRectangle));
                if (!new_rects) {
                  fprintf(stderr, "Unable to grow expose-event storage.\n");
                  free(expose_rects);
                  expose_rects = NULL;
                  size_expose = n_expose = 0;
                  break;
                }
                expose_rects = new_rects;
                size_expose += more;
              } else {
                expose_rects = malloc(more * sizeof(XRectangle));
                if (!expose_rects) {
                  fprintf(stderr, "Unable to allocate expose-event storage.\n");
                  size_expose = n_expose = 0;
                  break;
                }
                size_expose = more;
              }
            }
            expose_rects[n_expose].x = ev.xexpose.x;
            expose_rects[n_expose].y = ev.xexpose.y;
            expose_rects[n_expose].width = ev.xexpose.width;
            expose_rects[n_expose].height = ev.xexpose.height;
            n_expose++;
            if (ev.xexpose.count == 0 || n_expose >= MAX_EXPOSE_RECTS) {
              expose_root(dpy, root, expose_rects, n_expose);
              n_expose = 0;
            }
          }
          break;
        case PropertyNotify:
          /* the properties win_to_unredir and win_unredir_candidate read */
          if (unredir_fullscreen
              && (ev.xproperty.atom == atom_opacity
                  || ev.xproperty.atom == atom_net_wm_state
                  || ev.xproperty.atom == atom_net_frame_extents
                  || ev.xproperty.atom == atom_gtk_frame_extents
                  || ev.xproperty.atom == atom_net_wm_bypass_compositor))
            g_unredir_check_needed = True;
          if (ev.xproperty.window == root) {
            for (p = 0; root_background_props[p]; p++) {
              if (ev.xproperty.atom ==
                  XInternAtom(dpy, root_background_props[p], False)) {
                if (root_tile) {
                  XClearArea(dpy, root, 0, 0, 0, 0, True);
                  XRenderFreePicture(dpy, root_tile);
                  root_tile = None;
                  break;
                }
              }
            }
          }
          // if (ev.xproperty.atom == atom_net_active_window) {
          //   fprintf(stderr, "active win changed\n");
          // }

          /* check if Trans property was changed */
          if (ev.xproperty.atom == atom_opacity) {
            /* reset mode and redraw window */
            win *w = find_win_any_parent(ev.xproperty.window);
            if (w) {
              uint opacity = win_suggest_opacity(w, &w->userdefined_opacity);
              set_opacity(dpy, w, opacity);
            }
          } else if (ev.xproperty.atom == atom_net_wm_state) {
            add_damage_if_hidden_changed(ev.xproperty.window, false);
          } else if (ev.xproperty.atom == atom_net_frame_extents
                     || ev.xproperty.atom == atom_gtk_frame_extents) {
            win *w = find_win_any_parent(ev.xproperty.window);
            if (w) {
              get_frame_extents(w, &w->left_width, &w->right_width,
                &w->top_width, &w->bottom_width);
              if (w->border_size) {
                XFixesDestroyRegion(dpy, w->border_size);
                w->border_size = None;
              }
              w->gtk_frame_checked = false;
              invalidate_shadow(dpy, w);
            }
          } else if (ev.xproperty.atom == atom_net_wm_bypass_compositor) {
            win *w = unredir_fullscreen
              ? find_win_any_parent(ev.xproperty.window) : NULL;
            if (w) w->bypass_compositor = get_bypass_compositor_prop(dpy, w);
          } else if (ev.xproperty.atom == atom_win_type) {
            win *w = find_win_any_parent(ev.xproperty.window);
            if (w) {
              w->window_type = determine_wintype(dpy, w->id, w->id, 0);
              invalidate_shadow(dpy, w);
            }
          }
          break;
        case SelectionClear:
          fprintf(stderr, "Another composite manager started and took the _NET_WM_CM_Sn "
	          "selection. Bye.\n");
          exit(0);
          break;
        default:
          if (g_randr_event >= 0
              && ev.type == g_randr_event + RRScreenChangeNotify) {
            XRRUpdateConfiguration(&ev);
            update_unredir_layout();
          } else if (has_shape && ev.type == shape_event + ShapeNotify) {
            handle_shape_notify(dpy, (XShapeEvent *)&ev);
          } else if (likely(ev.type == damage_event + XDamageNotify)) {
            if (print_stats) stats_damage_events++;
            damage_win(dpy, (XDamageNotifyEvent *)&ev);
          }
          break;
      }

next_event:
      if (++events_processed >= EVENT_BATCH_MAX) {
        check_paint(dpy);
        break;
      }
    }

    check_paint(dpy);
    report_stats();
  }
}
