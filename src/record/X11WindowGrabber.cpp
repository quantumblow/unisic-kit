#include "X11WindowGrabber.h"

#include <QDebug>
#include <QGuiApplication>
#include <chrono>
#include <cstring>
#include <ctime>

#include <sys/ipc.h>
#include <sys/shm.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xcomposite.h>
#include <X11/extensions/Xfixes.h>

namespace {

enum PixFmt { FmtBgr0 = 0, FmtBgra = 1, FmtRgb0 = 2, FmtRgba = 3 };

qint64 monoNs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return qint64(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

// Our private Display makes only our own Xlib calls, so a benign handler here
// swallows an async error (a window that closes mid-query, a pixmap that cannot
// be named) instead of the default handler calling exit() and taking the app
// down. Qt's xcb platform uses the xcb error path, not this global.
int ignoreX11Error(Display *, XErrorEvent *)
{
    return 0;
}

// XShmAttach fails asynchronously (the server can reject the segment: a
// separate IPC namespace in a container, SHM limits, a remote display). Flag it
// so we fall back to plain XGetImage instead of spinning on an XShmGetImage
// that always returns False.
bool g_shmAttachError = false;
int shmAttachErrorHandler(Display *, XErrorEvent *)
{
    g_shmAttachError = true;
    return 0;
}

int resolvePixFmt(const XImage *img)
{
    const bool alpha = (img->depth == 32);
    if (img->byte_order == LSBFirst) {
        if (img->blue_mask == 0xFFul)
            return alpha ? FmtBgra : FmtBgr0;
        if (img->red_mask == 0xFFul)
            return alpha ? FmtRgba : FmtRgb0;
    }
    return FmtBgr0;
}

QImage::Format imageFormatFor(int fmt)
{
    switch (fmt) {
    case FmtBgra: return QImage::Format_ARGB32;
    case FmtRgba: return QImage::Format_RGBA8888;
    case FmtRgb0: return QImage::Format_RGBX8888;
    case FmtBgr0:
    default:      return QImage::Format_RGB32;
    }
}

// The client window's top-level ancestor: the window manager's frame for a
// server-side-decorated window (whose title bar lives in that frame), or the
// client itself when nothing reparents it (a client-side-decorated window draws
// its header bar inside its own area).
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

// Outer frame rect in root coordinates, borders included (x/y name the origin
// inside the border, so the visible frame starts border_width earlier).
QRect frameRect(const XWindowAttributes &wa)
{
    const int bw = wa.border_width;
    return QRect(wa.x - bw, wa.y - bw, wa.width + 2 * bw, wa.height + 2 * bw);
}

} // namespace

X11WindowGrabber::X11WindowGrabber(QObject *parent) : IScreenGrabber(parent) {}

X11WindowGrabber::~X11WindowGrabber()
{
    stop();
}

bool X11WindowGrabber::isAvailable()
{
    return QGuiApplication::platformName() == QLatin1String("xcb");
}

bool X11WindowGrabber::start(unsigned long window, int maxFps, bool wantCursorMeta)
{
    if (m_running.load() || window == 0)
        return false;
    m_window = window;
    m_maxFps = qBound(1, maxFps, 60);
    m_wantCursorMeta = wantCursorMeta;
    m_haveFrame.store(false, std::memory_order_release);
    m_seq = 0;
    m_ptsNs = 0;
    m_formatEmitted = false;
    m_lastCursorSerial = 0;
    m_lastCursorX = 0.0;
    m_lastCursorY = 0.0;
    {
        QMutexLocker lock(&m_mutex);
        m_latest.clear();
        m_cursorSamples.clear();
    }
    m_running.store(true, std::memory_order_release);
    m_thread = std::thread([this] { captureLoop(); });
    return true;
}

void X11WindowGrabber::stop()
{
    m_running.store(false, std::memory_order_release);
    if (m_thread.joinable())
        m_thread.join();
}

QString X11WindowGrabber::pixelFormat() const
{
    switch (m_fmt.load(std::memory_order_relaxed)) {
    case FmtBgra: return QStringLiteral("bgra");
    case FmtRgb0: return QStringLiteral("rgb0");
    case FmtRgba: return QStringLiteral("rgba");
    case FmtBgr0:
    default:      return QStringLiteral("bgr0");
    }
}

bool X11WindowGrabber::latestFrame(QByteArray &out, quint64 *seq, qint64 *ptsNs)
{
    if (!m_haveFrame.load(std::memory_order_acquire))
        return false;
    QMutexLocker lock(&m_mutex);
    out = m_latest; // cheap shared ref: the front buffer is only replaced
    if (seq)
        *seq = m_seq;
    if (ptsNs)
        *ptsNs = m_ptsNs;
    return true;
}

QVector<CursorSample> X11WindowGrabber::takeCursorSamples()
{
    QMutexLocker lock(&m_mutex);
    QVector<CursorSample> out;
    out.swap(m_cursorSamples);
    return out;
}

void X11WindowGrabber::captureLoop()
{
    Display *dpy = XOpenDisplay(nullptr);
    if (!dpy) {
        emit streamError(tr("Could not open the X11 display for recording"));
        return;
    }
    XSetErrorHandler(ignoreX11Error);

    const int screen = DefaultScreen(dpy);
    const Window root = RootWindow(dpy, screen);

    const Window client = Window(m_window);
    const Window frame = topLevelWindow(dpy, client);

    XWindowAttributes fwa;
    if (!XGetWindowAttributes(dpy, frame, &fwa)) {
        emit streamError(tr("The window is gone"));
        XCloseDisplay(dpy);
        return;
    }
    Visual *vis = fwa.visual;
    const int depth = fwa.depth;
    const QRect startRect = frameRect(fwa);
    // The encoder cannot change frame size mid-file, so the output size is the
    // window's size AT START. A later resize is scaled and letterboxed into it.
    const int outW = startRect.width();
    const int outH = startRect.height();
    if (outW < 2 || outH < 2) {
        emit streamError(tr("The window is too small to record"));
        XCloseDisplay(dpy);
        return;
    }

    int compositeEvent = 0, compositeError = 0;
    const bool haveComposite = XCompositeQueryExtension(dpy, &compositeEvent, &compositeError);
    int xfixesEvent = 0, xfixesError = 0;
    const bool haveXFixes = m_wantCursorMeta && XFixesQueryExtension(dpy, &xfixesEvent, &xfixesError);

    struct ShmImage {
        XShmSegmentInfo info{};
        XImage *image = nullptr;
        bool active = false;
    } shm;
    bool redirected = false;
    Pixmap pixmap = None;
    int srcW = 0;
    int srcH = 0;

    auto releaseShm = [&]() {
        if (!shm.active && !shm.image)
            return;
        if (shm.active)
            XShmDetach(dpy, &shm.info);
        if (shm.image) {
            // The data pointer is the shmat() segment, not a malloc buffer:
            // null it so XDestroyImage does not free() it, then detach ourselves.
            shm.image->data = nullptr;
            XDestroyImage(shm.image);
        }
        if (shm.active)
            shmdt(shm.info.shmaddr);
        std::memset(&shm.info, 0, sizeof(shm.info));
        shm.image = nullptr;
        shm.active = false;
    };

    auto setupShm = [&](int w, int h) -> bool {
        releaseShm();
        if (!w || !h || !XShmQueryExtension(dpy))
            return false;
        XImage *img = XShmCreateImage(dpy, vis, depth, ZPixmap, nullptr, &shm.info, w, h);
        if (!img)
            return false;
        shm.info.shmid = shmget(IPC_PRIVATE, size_t(img->bytes_per_line) * img->height,
                                IPC_CREAT | 0600);
        if (shm.info.shmid < 0) {
            XDestroyImage(img);
            return false;
        }
        shm.info.shmaddr = img->data = static_cast<char *>(shmat(shm.info.shmid, nullptr, 0));
        shm.info.readOnly = False;
        if (img->data == reinterpret_cast<char *>(-1)) {
            shmctl(shm.info.shmid, IPC_RMID, nullptr);
            img->data = nullptr;
            XDestroyImage(img);
            return false;
        }
        g_shmAttachError = false;
        XSetErrorHandler(shmAttachErrorHandler);
        XShmAttach(dpy, &shm.info);
        XSync(dpy, False); // deliver the async attach error now
        XSetErrorHandler(ignoreX11Error);
        if (g_shmAttachError) {
            shmdt(shm.info.shmaddr);
            shmctl(shm.info.shmid, IPC_RMID, nullptr);
            img->data = nullptr;
            XDestroyImage(img);
            std::memset(&shm.info, 0, sizeof(shm.info));
            return false;
        }
        // Marked for destruction immediately: the segment lives until the last
        // detach, so a hard crash cannot leak it.
        shmctl(shm.info.shmid, IPC_RMID, nullptr);
        shm.image = img;
        shm.active = true;
        return true;
    };

    auto releasePixmap = [&]() {
        if (pixmap != None) {
            XFreePixmap(dpy, pixmap);
            pixmap = None;
        }
        srcW = srcH = 0;
    };

    // A window the compositor already redirects usually names a pixmap straight
    // away; one that is not redirected needs our automatic redirect first. Not
    // giving up after the first BadMatch is the difference between "works" and
    // "records the screen behind it".
    auto namePixmap = [&](const QRect &rect) -> bool {
        releasePixmap();
        releaseShm();
        if (!haveComposite)
            return false;
        pixmap = XCompositeNameWindowPixmap(dpy, frame);
        XSync(dpy, False);
        if (pixmap == None && !redirected) {
            XCompositeRedirectWindow(dpy, frame, CompositeRedirectAutomatic);
            XSync(dpy, False);
            redirected = true;
            pixmap = XCompositeNameWindowPixmap(dpy, frame);
            XSync(dpy, False);
        }
        if (pixmap == None)
            return false;
        srcW = rect.width();
        srcH = rect.height();
        if (!setupShm(srcW, srcH)) {
            // SHM refused: the loop falls back to XGetImage on the SAME pixmap,
            // so the window is still captured without occlusion.
        }
        return true;
    };

    const qint64 intervalNs = 1000000000LL / m_maxFps;
    bool reportedBadBpp = false;
    bool warnedMinimized = false;
    bool warnedFallback = false;
    const QRect rootBounds(0, 0, DisplayWidth(dpy, screen), DisplayHeight(dpy, screen));

    while (m_running.load(std::memory_order_acquire)) {
        const qint64 t0 = monoNs();

        XWindowAttributes cfwa;
        if (!XGetWindowAttributes(dpy, frame, &cfwa)) {
            emit sourceClosed();
            break;
        }
        XWindowAttributes cwa;
        const bool clientAlive = XGetWindowAttributes(dpy, client, &cwa) != 0;
        if (!clientAlive) {
            emit sourceClosed();
            break;
        }
        if (cfwa.map_state != IsViewable || cwa.map_state != IsViewable) {
            // Minimized: the pixmap stops updating, so freezing on the last
            // frame is honest; ending the recording is not what the user asked.
            if (!warnedMinimized) {
                warnedMinimized = true;
                emit sourceWarning(tr("The window was minimized - the recording holds its last frame until it comes back"));
            }
            const qint64 sleepNs = intervalNs - (monoNs() - t0);
            if (sleepNs > 0)
                std::this_thread::sleep_for(std::chrono::nanoseconds(sleepNs));
            continue;
        }
        warnedMinimized = false;

        const QRect rect = frameRect(cfwa);
        if (pixmap == None || rect.size() != QSize(srcW, srcH)) {
            if (!namePixmap(rect)) {
                // Fallback: the frame's pixels off the root. The title bar is
                // still there, but anything covering the window is baked in -
                // say so once instead of silently recording the wrong pixels.
                if (!warnedFallback) {
                    warnedFallback = true;
                    emit sourceWarning(tr("The window's own pixels are not available - recording it from the screen, where other windows may cover it"));
                }
            }
        }

        XImage *img = nullptr;
        bool owned = false;
        int srcWidth = rect.width();
        int srcHeight = rect.height();
        if (pixmap != None) {
            if (shm.active && XShmGetImage(dpy, pixmap, shm.image, 0, 0, AllPlanes)) {
                img = shm.image;
            } else {
                if (shm.active) {
                    // The pixmap is not SHM-readable (or the segment went bad):
                    // drop it once and use XGetImage from here on.
                    releaseShm();
                }
                img = XGetImage(dpy, pixmap, 0, 0, srcW, srcH, AllPlanes, ZPixmap);
                owned = img != nullptr;
            }
        }
        if (!img) {
            const QRect visible = rect.intersected(rootBounds);
            if (!visible.isEmpty()) {
                img = XGetImage(dpy, root, visible.x(), visible.y(), visible.width(),
                                visible.height(), AllPlanes, ZPixmap);
                owned = img != nullptr;
                srcWidth = visible.width();
                srcHeight = visible.height();
            }
        }

        if (img) {
            if (img->bits_per_pixel != 32) {
                if (!reportedBadBpp) {
                    reportedBadBpp = true;
                    emit streamError(tr("Unsupported X11 pixel depth for recording"));
                }
                if (owned)
                    XDestroyImage(img);
                break;
            }
            if (!m_formatEmitted) {
                m_fmt.store(resolvePixFmt(img), std::memory_order_relaxed);
                m_formatEmitted = true;
                emit formatReady(QSize(outW, outH));
            }

            const int iw = img->width;
            const int ih = img->height;
            QByteArray &back = m_pool[m_poolIdx];
            m_poolIdx = (m_poolIdx + 1) % 3;
            back.resize(qsizetype(outW) * outH * 4);

            double scaleX = 1.0;
            double scaleY = 1.0;
            int offX = 0;
            int offY = 0;
            if (iw == outW && ih == outH) {
                const qsizetype rowBytes = qsizetype(outW) * 4;
                char *dst = back.data();
                for (int y = 0; y < outH; ++y) {
                    std::memcpy(dst, img->data + qsizetype(y) * img->bytes_per_line, rowBytes);
                    dst += rowBytes;
                }
            } else {
                // Fixed canvas, resized window: scale to fit and letterbox on
                // black. Content is preserved; the alternative is an encoder
                // that chokes on a mid-file size change.
                const double s = qMin(double(outW) / iw, double(outH) / ih);
                const int sw = qMax(1, qRound(iw * s));
                const int sh = qMax(1, qRound(ih * s));
                offX = (outW - sw) / 2;
                offY = (outH - sh) / 2;
                scaleX = double(sw) / iw;
                scaleY = double(sh) / ih;
                const QImage::Format fmt = imageFormatFor(m_fmt.load(std::memory_order_relaxed));
                QImage src(reinterpret_cast<uchar *>(img->data), iw, ih, img->bytes_per_line, fmt);
                QImage dst(reinterpret_cast<uchar *>(back.data()), outW, outH, outW * 4, fmt);
                dst.fill(Qt::black);
                const QImage scaled = src.scaled(sw, sh, Qt::IgnoreAspectRatio,
                                                 Qt::FastTransformation);
                for (int y = 0; y < sh; ++y) {
                    std::memcpy(dst.scanLine(offY + y) + qsizetype(offX) * 4, scaled.scanLine(y),
                                qsizetype(sw) * 4);
                }
            }

            QVector<CursorSample> cursor;
            if (haveXFixes) {
                if (XFixesCursorImage *ci = XFixesGetCursorImage(dpy)) {
                    CursorSample s;
                    s.tMonoNs = t0;
                    // Root coordinates -> frame-local -> output canvas.
                    const double gx = double(ci->x) - rect.x();
                    const double gy = double(ci->y) - rect.y();
                    s.visible = gx >= 0 && gy >= 0 && gx < iw && gy < ih;
                    if (s.visible) {
                        m_lastCursorX = gx * scaleX + offX;
                        m_lastCursorY = gy * scaleY + offY;
                    }
                    // Off-window: hold the last on-window point so the smoother
                    // is not fed a jump to another monitor.
                    s.x = m_lastCursorX;
                    s.y = m_lastCursorY;
                    s.shapeId = int(ci->cursor_serial);
                    cursor.append(s);
                    if (ci->cursor_serial != m_lastCursorSerial) {
                        m_lastCursorSerial = ci->cursor_serial;
                        QImage shape(int(ci->width), int(ci->height),
                                     QImage::Format_ARGB32_Premultiplied);
                        for (int y = 0; y < int(ci->height); ++y) {
                            auto *line = reinterpret_cast<QRgb *>(shape.scanLine(y));
                            const unsigned long *srcRow = ci->pixels + qsizetype(y) * ci->width;
                            for (int x = 0; x < int(ci->width); ++x)
                                line[x] = QRgb(srcRow[x] & 0xfffffffful); // premultiplied ARGB
                        }
                        emit cursorShapeChanged(int(ci->cursor_serial), shape,
                                                QPoint(ci->xhot, ci->yhot));
                    }
                    XFree(ci);
                }
            }

            {
                QMutexLocker lock(&m_mutex);
                m_latest = back;
                ++m_seq;
                m_ptsNs = t0;
                if (!cursor.isEmpty() && m_cursorSamples.size() < 4096)
                    m_cursorSamples += cursor;
            }
            m_haveFrame.store(true, std::memory_order_release);

            if (owned)
                XDestroyImage(img);
        }

        const qint64 sleepNs = intervalNs - (monoNs() - t0);
        if (sleepNs > 0)
            std::this_thread::sleep_for(std::chrono::nanoseconds(sleepNs));
    }

    releaseShm();
    releasePixmap();
    if (redirected)
        XCompositeUnredirectWindow(dpy, frame, CompositeRedirectAutomatic);
    XCloseDisplay(dpy);
}
