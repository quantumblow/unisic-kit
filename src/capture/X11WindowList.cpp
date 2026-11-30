#include "X11WindowList.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QGuiApplication>

// QNativeInterface::QX11Application (display()) is declared in the platform
// header, not pulled by <QGuiApplication> alone (same as X11Hotkeys).
#if __has_include(<QtGui/qguiapplication_platform.h>)
#include <QtGui/qguiapplication_platform.h>
#endif

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include <unistd.h>

namespace {

// Xlib's default error handler exits the process. Every call below runs against
// window ids the client list just handed us, so a window can close in between -
// that must remove the window from the list, not kill Unisic. The trap is RAII
// so the previous handler (Qt's, if it installed one) is restored.
int g_xError = 0;
int trapHandler(Display *, XErrorEvent *event)
{
    g_xError = event->error_code;
    return 0;
}
class ErrorTrap
{
public:
    explicit ErrorTrap(Display *dpy) : m_dpy(dpy) { m_prev = XSetErrorHandler(&trapHandler); }
    ~ErrorTrap()
    {
        // Deliver pending errors while OUR handler is still installed, so a bad
        // window id cannot surface later against the restored one.
        XSync(m_dpy, False);
        XSetErrorHandler(m_prev);
    }
    static bool failed() { return g_xError != 0; }

private:
    Display *m_dpy = nullptr;
    XErrorHandler m_prev = nullptr;
};

struct Atoms {
    bool ready = false;
    Atom clientList = None;
    Atom clientListStacking = None;
    Atom netWmName = None;
    Atom utf8String = None;
    Atom netWmPid = None;
    Atom netWmWindowType = None;
    Atom netWmWindowTypeNormal = None;
    Atom netWmWindowTypeDialog = None;
    Atom netWmState = None;
    Atom netWmStateHidden = None;
    Atom netWmStateSkipTaskbar = None;
    Atom netWmStateSkipPager = None;
    Atom netActiveWindow = None;
};

// One interned table per X connection. Qt may hand us a different Display after
// a platform restart, which is why the cache is keyed on the pointer.
const Atoms &atoms(Display *dpy)
{
    static Atoms a;
    static Display *cachedFor = nullptr;
    if (cachedFor != dpy) {
        a = Atoms{};
        cachedFor = dpy;
    }
    if (!a.ready) {
        a.clientList = XInternAtom(dpy, "_NET_CLIENT_LIST", False);
        a.clientListStacking = XInternAtom(dpy, "_NET_CLIENT_LIST_STACKING", False);
        a.netWmName = XInternAtom(dpy, "_NET_WM_NAME", False);
        a.utf8String = XInternAtom(dpy, "UTF8_STRING", False);
        a.netWmPid = XInternAtom(dpy, "_NET_WM_PID", False);
        a.netWmWindowType = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
        a.netWmWindowTypeNormal = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_NORMAL", False);
        a.netWmWindowTypeDialog = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DIALOG", False);
        a.netWmState = XInternAtom(dpy, "_NET_WM_STATE", False);
        a.netWmStateHidden = XInternAtom(dpy, "_NET_WM_STATE_HIDDEN", False);
        a.netWmStateSkipTaskbar = XInternAtom(dpy, "_NET_WM_STATE_SKIP_TASKBAR", False);
        a.netWmStateSkipPager = XInternAtom(dpy, "_NET_WM_STATE_SKIP_PAGER", False);
        a.netActiveWindow = XInternAtom(dpy, "_NET_ACTIVE_WINDOW", False);
        a.ready = true;
    }
    return a;
}

Display *display()
{
    if (!qApp || QGuiApplication::platformName() != QLatin1String("xcb"))
        return nullptr;
    auto *x11 = qApp->nativeInterface<QNativeInterface::QX11Application>();
    return x11 ? static_cast<Display *>(x11->display()) : nullptr;
}

QVector<Atom> atomList(Display *dpy, Window w, Atom prop)
{
    QVector<Atom> out;
    Atom type = None;
    int format = 0;
    unsigned long n = 0;
    unsigned long after = 0;
    unsigned char *data = nullptr;
    if (XGetWindowProperty(dpy, w, prop, 0, 256, False, XA_ATOM, &type, &format, &n,
                           &after, &data)
            == Success
        && data) {
        if (type == XA_ATOM && format == 32) {
            const auto *values = reinterpret_cast<const Atom *>(data);
            for (unsigned long i = 0; i < n; ++i)
                out.append(values[i]);
        }
        XFree(data);
    }
    return out;
}

unsigned long card32(Display *dpy, Window w, Atom prop)
{
    Atom type = None;
    int format = 0;
    unsigned long n = 0;
    unsigned long after = 0;
    unsigned char *data = nullptr;
    unsigned long value = 0;
    if (XGetWindowProperty(dpy, w, prop, 0, 1, False, XA_CARDINAL, &type, &format, &n,
                           &after, &data)
            == Success
        && data) {
        if (type == XA_CARDINAL && format == 32 && n >= 1)
            value = *reinterpret_cast<const unsigned long *>(data);
        XFree(data);
    }
    return value;
}

QString textProperty(Display *dpy, Window w, Atom prop)
{
    Atom type = None;
    int format = 0;
    unsigned long n = 0;
    unsigned long after = 0;
    unsigned char *data = nullptr;
    QString out;
    if (XGetWindowProperty(dpy, w, prop, 0, 1024, False, AnyPropertyType, &type, &format,
                           &n, &after, &data)
            == Success
        && data) {
        if (format == 8) {
            if (type == atoms(dpy).utf8String)
                out = QString::fromUtf8(reinterpret_cast<const char *>(data), int(n));
            else
                out = QString::fromLatin1(reinterpret_cast<const char *>(data), int(n));
        }
        XFree(data);
    }
    return out;
}

// The client window's top-level ancestor (the WM frame for a
// server-side-decorated window, the client itself when nothing reparents it -
// a client-side-decorated app keeps its header bar inside its own window).
Window topLevelWindow(Display *dpy, Window w)
{
    Window cur = w;
    for (int depth = 0; depth < 64; ++depth) {
        Window rootRet = 0;
        Window parent = 0;
        Window *children = nullptr;
        unsigned int n = 0;
        if (!XQueryTree(dpy, cur, &rootRet, &parent, &children, &n))
            return cur;
        if (children)
            XFree(children);
        if (parent == 0 || parent == rootRet)
            return cur;
        cur = parent;
    }
    return cur;
}

bool frameGeometry(Display *dpy, Window frame, QRect *out)
{
    XWindowAttributes wa;
    if (!XGetWindowAttributes(dpy, frame, &wa))
        return false;
    if (wa.map_state != IsViewable)
        return false;
    // x/y are the origin INSIDE the border, so the outer frame starts
    // border_width earlier; the recording must include that pixel row.
    const int bw = wa.border_width;
    *out = QRect(wa.x - bw, wa.y - bw, wa.width + 2 * bw, wa.height + 2 * bw);
    return true;
}

QVector<Window> clientList(Display *dpy, bool stacking)
{
    QVector<Window> out;
    Window root = DefaultRootWindow(dpy);
    const Atom prop = stacking ? atoms(dpy).clientListStacking : atoms(dpy).clientList;
    Atom type = None;
    int format = 0;
    unsigned long n = 0;
    unsigned long after = 0;
    unsigned char *data = nullptr;
    if (XGetWindowProperty(dpy, root, prop, 0, 4096, False, XA_WINDOW, &type, &format, &n,
                           &after, &data)
            == Success
        && data) {
        if (type == XA_WINDOW && format == 32) {
            const auto *values = reinterpret_cast<const Window *>(data);
            for (unsigned long i = 0; i < n; ++i)
                out.append(values[i]);
        }
        XFree(data);
    }
    return out;
}

bool isOwnWindow(Display *dpy, Window w)
{
    const unsigned long pid = card32(dpy, w, atoms(dpy).netWmPid);
    if (pid != 0 && pid == static_cast<unsigned long>(::getpid()))
        return true;
    // A few toolkits never set _NET_WM_PID; the class is the fallback. Compare
    // both the application name (unisic-dev in a dev build) and the binary name.
    XClassHint hint{};
    QString cls;
    if (XGetClassHint(dpy, w, &hint)) {
        if (hint.res_class)
            cls = QString::fromLatin1(hint.res_class);
        if (cls.isEmpty() && hint.res_name)
            cls = QString::fromLatin1(hint.res_name);
        if (hint.res_name)
            XFree(hint.res_name);
        if (hint.res_class)
            XFree(hint.res_class);
    }
    if (cls.isEmpty())
        return false;
    const QStringList own{
        QCoreApplication::applicationName().toLower(),
        QFileInfo(QCoreApplication::applicationFilePath()).baseName().toLower(),
    };
    return own.contains(cls.toLower());
}

bool isRecordable(Display *dpy, Window w)
{
    const Atoms &a = atoms(dpy);
    // NORMAL and DIALOG are windows a user records; an unset type means NORMAL.
    const QVector<Atom> types = atomList(dpy, w, a.netWmWindowType);
    bool acceptable = types.isEmpty();
    for (Atom t : types) {
        if (t == a.netWmWindowTypeNormal || t == a.netWmWindowTypeDialog) {
            acceptable = true;
            break;
        }
    }
    if (!acceptable)
        return false; // dock, desktop, toolbar, menu, splash, notification, ...
    // Skip-taskbar/pager and hidden windows are panels or minimized windows; a
    // minimized window has no live pixmap, so it is not a target.
    const QVector<Atom> states = atomList(dpy, w, a.netWmState);
    for (Atom s : states) {
        if (s == a.netWmStateHidden || s == a.netWmStateSkipTaskbar
            || s == a.netWmStateSkipPager)
            return false;
    }
    return !isOwnWindow(dpy, w);
}

QString windowClass(Display *dpy, Window w)
{
    XClassHint hint{};
    QString out;
    if (XGetClassHint(dpy, w, &hint)) {
        if (hint.res_class)
            out = QString::fromLatin1(hint.res_class);
        if (out.isEmpty() && hint.res_name)
            out = QString::fromLatin1(hint.res_name);
        if (hint.res_name)
            XFree(hint.res_name);
        if (hint.res_class)
            XFree(hint.res_class);
    }
    return out;
}

QString windowTitle(Display *dpy, Window w)
{
    QString title = textProperty(dpy, w, atoms(dpy).netWmName);
    if (!title.isEmpty())
        return title;
    char *name = nullptr;
    if (XFetchName(dpy, w, &name) && name) {
        title = QString::fromLatin1(name);
        XFree(name);
    }
    return title;
}

} // namespace

bool X11WindowList::isAvailable()
{
    return display() != nullptr;
}

QVector<X11WindowInfo> X11WindowList::windows()
{
    QVector<X11WindowInfo> out;
    Display *dpy = display();
    if (!dpy)
        return out;
    ErrorTrap trap(dpy);
    const Atoms &a = atoms(dpy);
    Window root = DefaultRootWindow(dpy);

    QVector<Window> stack = clientList(dpy, /*stacking=*/true);
    if (stack.isEmpty())
        stack = clientList(dpy, /*stacking=*/false);
    const unsigned long activeId = card32(dpy, root, a.netActiveWindow);

    // _NET_CLIENT_LIST_STACKING is BOTTOM to top; the picker wants the most
    // recent window first, so walk it backwards.
    for (int i = stack.size() - 1; i >= 0; --i) {
        const Window w = stack[i];
        if (!isRecordable(dpy, w))
            continue;
        const Window frame = topLevelWindow(dpy, w);
        QRect geom;
        if (!frameGeometry(dpy, frame, &geom))
            continue;
        X11WindowInfo info;
        info.window = w;
        info.frame = frame;
        info.frameGeometry = geom;
        info.title = windowTitle(dpy, w);
        info.application = windowClass(dpy, w);
        info.active = activeId != 0 && activeId == w;
        out.append(info);
    }
    if (ErrorTrap::failed())
        out.clear(); // the connection hiccuped; report "nothing found", not a lie
    return out;
}

X11WindowInfo X11WindowList::recentWindow()
{
    const QVector<X11WindowInfo> all = windows();
    for (const X11WindowInfo &w : all) {
        if (w.active)
            return w;
    }
    // Unisic itself is the active window when this list was opened from its own
    // UI, and it is filtered out of `all`, so the topmost entry is the most
    // recently used OTHER window - the same rule the plan calls for.
    return all.isEmpty() ? X11WindowInfo{} : all.first();
}

X11WindowInfo X11WindowList::window(unsigned long id)
{
    if (id == 0)
        return {};
    const QVector<X11WindowInfo> all = windows();
    for (const X11WindowInfo &w : all) {
        if (w.window == id)
            return w;
    }
    return {};
}

bool X11WindowList::isAlive(unsigned long id)
{
    return id != 0 && window(id).window != 0;
}

QString X11WindowList::idString(unsigned long id)
{
    return QStringLiteral("0x%1").arg(id, 0, 16);
}

unsigned long X11WindowList::idFromString(const QString &id, bool *ok)
{
    bool parsed = false;
    const unsigned long value = id.trimmed().toULong(&parsed, 0);
    if (ok)
        *ok = parsed;
    return parsed ? value : 0;
}
