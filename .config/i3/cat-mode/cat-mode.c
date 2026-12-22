#include <X11/XKBlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/scrnsaver.h>
#include <X11/keysym.h>
#include <systemd/sd-bus.h>

#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void notify(const char *message)
{
    fprintf(stderr, "%s\n", message);
    if (fork() == 0) {
        execlp("notify-send", "notify-send", "-a", "Cat mode", "-t", "2000",
               message, (char *)NULL);
        _exit(1);
    }
}

static int release_for_locker(sd_bus_message *message, void *data, sd_bus_error *error)
{
    (void)message;
    (void)error;
    *(bool *)data = true;
    return 0;
}

// i3bar accepts XEmbed tray icons. Keep the window unmapped until it docks.
static void dock_icon(Display *display, Window icon, Atom selection)
{
    Window tray = XGetSelectionOwner(display, selection);
    if (tray == None)
        return;

    XEvent request = { .xclient = {
        .type = ClientMessage,
        .window = tray,
        .message_type = XInternAtom(display, "_NET_SYSTEM_TRAY_OPCODE", False),
        .format = 32,
        .data.l = { CurrentTime, 0 /* SYSTEM_TRAY_REQUEST_DOCK */, icon },
    } };
    XSendEvent(display, tray, False, NoEventMask, &request);
}

static Window create_icon(Display *display, Atom selection)
{
    Window root = DefaultRootWindow(display);
    Window icon = XCreateSimpleWindow(display, root, 0, 0, 14, 14, 0, 0, 0x222222);
    const char name[] = "Cat mode";
    XStoreName(display, icon, name);
    XClassHint hint = { "cat-mode", "CatMode" };
    XSetClassHint(display, icon, &hint);
    XChangeProperty(display, icon, XInternAtom(display, "_NET_WM_NAME", False),
                    XInternAtom(display, "UTF8_STRING", False), 8, PropModeReplace,
                    (const unsigned char *)name, sizeof(name) - 1);

    Atom info = XInternAtom(display, "_XEMBED_INFO", False);
    const unsigned long embed[] = { 0, 1 }; // Protocol version 0, XEMBED_MAPPED
    XChangeProperty(display, icon, info, info, 32, PropModeReplace,
                    (const unsigned char *)embed, 2);
    XSelectInput(display, icon, ExposureMask | ButtonPressMask | ButtonReleaseMask);
    XSelectInput(display, root, StructureNotifyMask);
    dock_icon(display, icon, selection);
    return icon;
}

static void draw_icon(Display *display, Window icon)
{
    static const char cat[14][15] = {
        "..............",
        ".##........##.",
        ".###......###.",
        ".#p##....##p#.",
        ".#pp######pp#.",
        ".############.",
        ".############.",
        "###..####..###",
        "###..####..###",
        "######pp######",
        "#####w..w#####",
        ".###wwwwww###.",
        "..##########..",
        "....######....",
    };
    XWindowAttributes size;
    XGetWindowAttributes(display, icon, &size);
    GC gc = DefaultGC(display, DefaultScreen(display));
    for (int y = 0; y < size.height; ++y) {
        for (int x = 0; x < size.width; ++x) {
            char pixel = cat[(2*y+1)*7 / size.height][(2*x+1)*7 / size.width];
            unsigned long color = pixel == '#' ? 0xffb347 : pixel == 'p' ? 0xf36775 :
                                  pixel == 'w' ? 0xffefcc : 0x222222;
            XSetForeground(display, gc, color);
            XDrawPoint(display, icon, gc, x, y);
        }
    }
}

static int run(Display *display, sd_bus *bus, int saver_event, bool *locking)
{
    char tray_name[48];
    snprintf(tray_name, sizeof(tray_name), "_NET_SYSTEM_TRAY_S%d", DefaultScreen(display));
    Atom selection = XInternAtom(display, tray_name, False);
    Atom manager = XInternAtom(display, "MANAGER", False);
    Window icon = create_icon(display, selection);

    struct pollfd fds[] = {
        { .fd = ConnectionNumber(display), .events = POLLIN },
        { .fd = bus ? sd_bus_get_fd(bus) : -1, .events = POLLIN },
    };
    const KeySym sequence[] = { XK_m, XK_e, XK_o, XK_w };
    const size_t length = sizeof(sequence) / sizeof(*sequence);
    size_t matched = 0;

    for (;;) {
        if (bus) {
            int result;
            while ((result = sd_bus_process(bus, NULL)) > 0) {
                if (*locking)
                    return 0;
            }
            if (result < 0)
                return 1;
        }

        while (XPending(display)) {
            XEvent event;
            XNextEvent(display, &event);
            if (event.type == ClientMessage && event.xclient.message_type == manager &&
                (Atom)event.xclient.data.l[1] == selection)
                dock_icon(display, icon, selection);
            if (event.type == Expose && event.xexpose.window == icon && !event.xexpose.count)
                draw_icon(display, icon);
            if (event.type == ButtonRelease && event.xbutton.window == icon &&
                event.xbutton.button == Button1)
                return 0;
            if (event.type == saver_event) {
                const XScreenSaverNotifyEvent *saver = (const void *)&event;
                if (saver->state == ScreenSaverOn || saver->state == ScreenSaverCycle)
                    return 0;
            }

            // Wait for all paws to lift so held keys cannot repeat into the player.
            if (matched == length) {
                if (event.type == KeyRelease) {
                    char keys[32];
                    XQueryKeymap(display, keys);
                    if (memcmp(keys, (char[32]){0}, sizeof(keys)) == 0)
                        return 0;
                }
            } else if (event.type == KeyPress) {
                KeySym key = XkbKeycodeToKeysym(display, event.xkey.keycode, 0, 0);
                matched = key == sequence[matched] ? matched + 1 : (key == sequence[0]);
            }
        }
        if (poll(fds, 2, -1) < 0)
            return 1;
    }
}

int main(int argc, char **argv)
{
    bool managed = argc == 2 && strcmp(argv[1], "--xss-lock") == 0;
    if (argc > 1 && !managed) {
        fputs("Usage: cat-mode [--xss-lock]\n", stderr);
        return 1;
    }

    signal(SIGCHLD, SIG_IGN);
    Display *display = XOpenDisplay(NULL);
    if (!display) {
        fputs("Cannot open X display\n", stderr);
        return 1;
    }

    Window root = DefaultRootWindow(display);
    sd_bus *bus = NULL;
    bool locking = false;
    int saver_event = -1;
    // Manual mode yields to xss-lock. Its own child must survive further idle events.
    if (!managed) {
        int base, error;
        const char *login = "org.freedesktop.login1";
        if (!XScreenSaverQueryExtension(display, &base, &error) ||
            sd_bus_open_system(&bus) < 0 ||
            sd_bus_match_signal(bus, NULL, login, NULL, "org.freedesktop.login1.Session",
                                "Lock", release_for_locker, &locking) < 0 ||
            sd_bus_match_signal(bus, NULL, login, NULL, "org.freedesktop.login1.Manager",
                                "PrepareForSleep", release_for_locker, &locking) < 0) {
            notify("Cat mode unavailable. Could not monitor screen locking.");
            return 1;
        }
        XScreenSaverSelectInput(display, root, ScreenSaverNotifyMask);
        saver_event = base + ScreenSaverNotify;
    }

    // Allow a running manual instance time to release its grab.
    int retries = managed ? 20 : 0;
    while (XGrabKeyboard(display, root, False, GrabModeAsync, GrabModeAsync,
                         CurrentTime) != GrabSuccess) {
        if (retries-- > 0) {
            poll(NULL, 0, 50);
            continue;
        }
        notify("Cat mode unavailable. Keyboard is busy.");
        return 1;
    }

    notify("Cat mode on. Type meow or click the cat to exit.");
    int result = run(display, bus, saver_event, &locking);
    XUngrabKeyboard(display, CurrentTime);
    XCloseDisplay(display);
    sd_bus_unref(bus);
    notify("Cat mode off");
    return result;
}
