#pragma once
#include <QRect>
#include <QString>
#include <QVector>

// One recordable top-level window on an X11 session, in the shape a picker
// shows: a title, the application, and the geometry that will actually be
// recorded (the frame, decorations included).
struct X11WindowInfo {
    unsigned long window = 0;  // client window id
    // Top-level frame id. Equal to `window` for a client-side-decorated app
    // (nothing reparents it), otherwise the window manager's frame - which is
    // what carries the title bar on a server-side-decorated one.
    unsigned long frame = 0;
    QString title;             // _NET_WM_NAME (UTF-8), else WM_NAME
    QString application;       // WM_CLASS res_class
    QRect frameGeometry;       // ROOT coordinates, physical px, includes borders
    bool active = false;       // holds _NET_ACTIVE_WINDOW
};

// EWMH window enumeration for recording on an X11 session. This header stays
// free of any <X11/...> include on purpose: Xlib's macros (None, Bool, Window,
// KeyPress, ...) would leak into every TU that includes it (AppContext).
//
// Everything here runs on the GUI thread against Qt's own X connection
// (QX11Application::display()), like X11Hotkeys.
class X11WindowList
{
public:
    // True when qApp runs on the xcb platform and a display is reachable.
    static bool isAvailable();

    // Visible, recordable top-level windows, TOP of the stacking order first.
    // Dock, desktop, toolbar, menu, splash and notification windows are out;
    // normal windows and dialogs are in; Unisic's own windows are out (its
    // process id and class are both checked, because a few apps set no pid).
    static QVector<X11WindowInfo> windows();

    // The window to offer as "the most recent one": _NET_ACTIVE_WINDOW, or -
    // when that is Unisic itself, which is the case when this list was opened
    // from the app - the topmost other window. A default-constructed value
    // (window == 0) when nothing qualifies.
    static X11WindowInfo recentWindow();

    // The window with this id, if it is still in the enumeration.
    static X11WindowInfo window(unsigned long id);

    // Still enumerable (mapped and recordable). A minimized window answers
    // false: its pixmap stops updating, so it must not be treated as a live
    // target even though the client still exists.
    static bool isAlive(unsigned long id);

    // "0x3600007" / back. The string form is what QML and Settings carry.
    static QString idString(unsigned long id);
    static unsigned long idFromString(const QString &id, bool *ok = nullptr);
};
