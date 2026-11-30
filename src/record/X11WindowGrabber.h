#pragma once
#include "IScreenGrabber.h"

#include <QByteArray>
#include <QImage>
#include <QMutex>
#include <QVector>
#include <atomic>
#include <thread>

// Frame source for ONE X11 window: captures the window's top-level FRAME through
// XComposite, so a server-side-decorated window's title bar and border are part
// of the recording (they live in the window manager's frame, not the client).
// A client-side-decorated window is not reparented, its frame IS the client, and
// its header bar is already inside the client area - both shapes work without
// asking which kind of window it is.
//
// Mirrors X11ShmGrabber's contract: private capture thread, latest-frame
// handoff, XFixes cursor samples, and the same bgra/bgr0 pixel orders. The
// OUTPUT size is fixed at start(); when the window is resized the new content is
// scaled and letterboxed into that canvas, because the encoder cannot change
// frame size mid-file.
class X11WindowGrabber : public IScreenGrabber
{
    Q_OBJECT
public:
    explicit X11WindowGrabber(QObject *parent = nullptr);
    ~X11WindowGrabber() override;

    // True when qApp runs on a platform this backend grabs (xcb on Linux).
    static bool isAvailable();

    // window: the X11 CLIENT window id (X11WindowInfo::window). The grabber
    // resolves the frame itself. maxFps caps the grab loop; wantCursorMeta
    // enables XFixes cursor sampling.
    bool start(unsigned long window, int maxFps, bool wantCursorMeta = false);
    void stop() override;

    QString pixelFormat() const override;
    bool latestFrame(QByteArray &out, quint64 *seq = nullptr, qint64 *ptsNs = nullptr) override;
    QVector<CursorSample> takeCursorSamples() override;

private:
    void captureLoop();

    unsigned long m_window = 0;
    int m_maxFps = 15;
    bool m_wantCursorMeta = false;
    std::thread m_thread;
    std::atomic<bool> m_running{false};

    QMutex m_mutex;
    QByteArray m_latest;   // front buffer: replaced by assignment only
    QByteArray m_pool[3];  // rotating back buffers: capture thread only
    quint64 m_seq = 0;     // guarded by m_mutex
    qint64 m_ptsNs = 0;    // guarded by m_mutex
    std::atomic<bool> m_haveFrame{false};
    std::atomic<int> m_fmt{0}; // 0=bgr0 1=bgra 2=rgb0 3=rgba
    int m_poolIdx = 0;

    QVector<CursorSample> m_cursorSamples; // guarded by m_mutex
    unsigned long m_lastCursorSerial = 0;  // capture thread only
    double m_lastCursorX = 0.0;
    double m_lastCursorY = 0.0;
    bool m_formatEmitted = false;
};
