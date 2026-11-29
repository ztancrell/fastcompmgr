#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>

#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Clients may send the compositor forged structure events and odd window
 * trees: a forged root resize or DestroyNotify must not freeze a window,
 * and a deep tree or a long _NET_WM_WINDOW_TYPE list must not crash it. */
static int
hostile_client_check(Display *display, int screen) {
  Window root = RootWindow(display, screen);
  XSetWindowAttributes attrs;
  attrs.background_pixel = WhitePixel(display, screen);
  attrs.override_redirect = True;
  Window window = XCreateWindow(display, root, 20, 20, 100, 100, 0,
    CopyFromParent, InputOutput, CopyFromParent,
    CWBackPixel | CWOverrideRedirect, &attrs);
  XMapWindow(display, window);
  XSync(display, False);
  usleep(500000);

  XEvent event;
  memset(&event, 0, sizeof event);
  event.xconfigure.type = ConfigureNotify;
  event.xconfigure.event = event.xconfigure.window = root;
  event.xconfigure.width = event.xconfigure.height = 1;
  XSendEvent(display, root, False, StructureNotifyMask, &event);
  memset(&event, 0, sizeof event);
  event.xdestroywindow.type = DestroyNotify;
  event.xdestroywindow.event = root;
  event.xdestroywindow.window = window;
  XSendEvent(display, root, False, SubstructureNotifyMask, &event);

  XSetWindowBackground(display, window, BlackPixel(display, screen));
  XClearWindow(display, window);
  XSync(display, False);
  usleep(500000);

  XImage *image = XGetImage(display, root, 70, 70, 1, 1, AllPlanes, ZPixmap);
  unsigned long pixel = image ? XGetPixel(image, 0, 0) : WhitePixel(display, screen);
  if (image) XDestroyImage(image);
  if (pixel != BlackPixel(display, screen)) {
    fprintf(stderr, "Window stopped updating after forged root events.\n");
    return 1;
  }

  long types[1000];
  for (int i = 0; i < 1000; i++) types[i] = XA_PRIMARY;
  XChangeProperty(display, window, XInternAtom(display, "_NET_WM_WINDOW_TYPE", False),
    XA_ATOM, 32, PropModeReplace, (unsigned char *)types, 1000);
  Window parent = window;
  for (int i = 0; i < 2000; i++) {
    parent = XCreateSimpleWindow(display, parent, 0, 0, 10, 10, 0, 0, 0);
    XMapWindow(display, parent);
  }
  XUnmapWindow(display, window);
  XMapWindow(display, window);
  XSync(display, False);
  usleep(200000);
  XDestroyWindow(display, window);
  XSync(display, False);
  return 0;
}

int
main(void) {
  Display *display = XOpenDisplay(NULL);
  if (!display) {
    fprintf(stderr, "Unable to open DISPLAY.\n");
    return 1;
  }

  int screen = DefaultScreen(display);
  Window window = XCreateSimpleWindow(display, RootWindow(display, screen),
    20, 20, 240, 160, 0, BlackPixel(display, screen), WhitePixel(display, screen));
  if (!window) {
    fprintf(stderr, "Unable to create test window.\n");
    XCloseDisplay(display);
    return 1;
  }

  XStoreName(display, window, "fastcompmgr lifecycle test");
  XMapWindow(display, window);
  XSync(display, False);
  XUnmapWindow(display, window);
  XSync(display, False);
  XMapWindow(display, window);
  XMoveResizeWindow(display, window, 40, 40, 320, 200);
  XSync(display, False);
  XDestroyWindow(display, window);
  XSync(display, False);
  int result = hostile_client_check(display, screen);
  XCloseDisplay(display);
  return result;
}
