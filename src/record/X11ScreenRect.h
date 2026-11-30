#pragma once
#include <QRect>
#include <QSize>
#include <QtGlobal>

namespace UnisicX11 {

// The ROOT-window rect (native pixels) a QScreen covers.
//
// QScreen::geometry() is not one coordinate space on an X11 session at a
// fractional scale: its top-left is already NATIVE (root coordinates), while its
// SIZE is LOGICAL and has to be multiplied by the screen's device pixel ratio.
// The two are the same only when the ratio is 1, which is why this survived
// until a second monitor sat BELOW the primary at 1.25: scaling the position
// again pushed the rect past the root, the clamp in X11ShmGrabber cut the
// bottom off, and a 2560x1600 monitor at +558+2160 (Xft.dpi 120, so logical
// 2048x1280) was recorded as 2560x1060.
inline QRect physicalScreenRect(const QRect &screenGeometry, qreal devicePixelRatio)
{
    const qreal dpr = devicePixelRatio > 0.0 ? devicePixelRatio : 1.0;
    return QRect(screenGeometry.topLeft(),
                 QSize(qRound(screenGeometry.width() * dpr),
                       qRound(screenGeometry.height() * dpr)));
}

} // namespace UnisicX11
