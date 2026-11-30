#include "X11WindowGrabber.h"

X11WindowGrabber::X11WindowGrabber(QObject *parent) : IScreenGrabber(parent) {}

X11WindowGrabber::~X11WindowGrabber() = default;

// Windows has no X11 session: this backend never becomes available, so the
// shared code that names it links and takes its existing fallback path.

bool X11WindowGrabber::isAvailable()
{
    return false;
}

bool X11WindowGrabber::start(unsigned long, int, bool)
{
    emit streamError(tr("Recording a single window is not available on this platform"));
    return false;
}

void X11WindowGrabber::stop() {}

QString X11WindowGrabber::pixelFormat() const
{
    return QStringLiteral("bgr0");
}

bool X11WindowGrabber::latestFrame(QByteArray &, quint64 *, qint64 *)
{
    return false;
}

QVector<CursorSample> X11WindowGrabber::takeCursorSamples()
{
    return {};
}

void X11WindowGrabber::captureLoop() {}
