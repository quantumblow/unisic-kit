#include "FfmpegUtil.h"
#include <QBuffer>
#include <QDebug>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QImage>
#include <QMutex>
#include <QProcess>
#include <QStringList>
#include <QTimer>

namespace FfmpegUtil {

// The ffmpeg found in PATH varies: some builds ship one without GPL
// x264. Probe the available video encoders once so both the lossless
// intermediate and the MP4 output can pick a working fallback. An empty set
// means the probe itself failed (no ffmpeg) — callers keep their preferred
// encoder and the existing "ffmpeg could not be started" path reports it.
static QSet<QString> probeFfmpegEncoders()
{
    QSet<QString> found;
    QProcess p;
    p.start(QStringLiteral("ffmpeg"),
            {QStringLiteral("-hide_banner"), QStringLiteral("-encoders")});
    // 20 s, not 5: on Windows the FIRST launch of the freshly installed ffmpeg
    // (not yet scanned by Defender) can take many seconds to answer -encoders.
    // A 5 s timeout used to cache an EMPTY set for the whole process, which hid
    // every hardware encoder, NVENC included, until the app was restarted. An
    // empty answer is also what a missing ffmpeg looks like, so say which one
    // happened instead of leaving a silent false.
    if (!p.waitForFinished(20000)) {
        qWarning() << "FfmpegUtil: ffmpeg -encoders timed out after 20 s;"
                      " no encoder can be detected in this run";
        p.kill();
        p.waitForFinished(2000);
        return found;
    }
    if (p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) {
        qWarning() << "FfmpegUtil: ffmpeg -encoders failed:"
                   << p.readAllStandardError().right(300).trimmed();
    }
    const QList<QByteArray> lines = p.readAllStandardOutput().split('\n');
    for (const QByteArray &line : lines) {
        // " V....D libx264rgb   libx264 H.264 ... (codec h264)"
        // (skip the legend line " V..... = Video")
        const QList<QByteArray> cols = line.simplified().split(' ');
        if (cols.size() >= 2 && cols[0].startsWith('V') && cols[1] != "=")
            found.insert(QString::fromLatin1(cols[1]));
    }
    return found;
}

// Magic-static: the first caller runs the probe, later callers get the cache,
// concurrent callers block until the probe finishes — which makes the warm-up
// from a worker thread in the constructor safe.
const QSet<QString> &encoders()
{
    static const QSet<QString> cached = probeFfmpegEncoders();
    return cached;
}

bool encoderUsable(const QString &name)
{
    return encoders().contains(name) || encoders().isEmpty();
}

// "-h long" lists the expert per-file options, -shortest_buf_duration among
// them since 6.0 (an OPT_EXPERT entry in fftools/ffmpeg_opt.c). ~130 ms and
// ~15 KB of stdout, once per process.
static bool probeShortestBufDuration()
{
    QProcess p;
    p.start(QStringLiteral("ffmpeg"),
            {QStringLiteral("-hide_banner"), QStringLiteral("-h"), QStringLiteral("long")});
    if (!p.waitForFinished(15000))
        return false;
    return p.readAllStandardOutput().contains("-shortest_buf_duration");
}

bool supportsShortestBufDuration()
{
    static const bool cached = probeShortestBufDuration();
    return cached;
}

// The option moved to the muxer in ffmpeg's threading rework; a 9.x build
// rejects it before -i with "cannot be applied to input url" and exits with
// EINVAL before reading a frame. The command has to reach option parsing, so
// the output is rawvideo into the null muxer: no encoder or filter the probe
// could fail on for an unrelated reason.
static bool probeInputThreadQueueSize()
{
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start(QStringLiteral("ffmpeg"),
            {QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"), QStringLiteral("error"),
             QStringLiteral("-thread_queue_size"), QStringLiteral("2"),
             QStringLiteral("-f"), QStringLiteral("lavfi"), QStringLiteral("-i"),
             QStringLiteral("testsrc2=size=16x16:rate=1:duration=0.04"),
             QStringLiteral("-c:v"), QStringLiteral("rawvideo"),
             QStringLiteral("-f"), QStringLiteral("null"), QStringLiteral("-")});
    if (!p.waitForFinished(15000))
        return false;
    return p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0;
}

bool supportsInputThreadQueueSize()
{
    static const bool cached = probeInputThreadQueueSize();
    return cached;
}

QStringList inputQueueArgs(int packets)
{
    if (!supportsInputThreadQueueSize())
        return {};
    return {QStringLiteral("-thread_queue_size"), QString::number(qMax(1, packets))};
}

QString gifPaletteGenFilter(int quality)
{
    const int q = qBound(0, quality, 2);
    return QStringLiteral("palettegen=stats_mode=%1")
        .arg(q == 2 ? QStringLiteral("diff") : QStringLiteral("full"));
}

QString gifPaletteUseFilter(int quality)
{
    const int q = qBound(0, quality, 2);
    const QString dither = q == 0 ? QStringLiteral("bayer:bayer_scale=3")
                                  : (q == 1 ? QStringLiteral("bayer:bayer_scale=5")
                                            : QStringLiteral("sierra2_4a"));
    return QStringLiteral("paletteuse=dither=%1:diff_mode=rectangle").arg(dither);
}

QByteArray encodeStillGif(const QImage &image, int quality)
{
    if (image.isNull())
        return {};
    // PNG on ffmpeg's stdin, GIF back on its stdout: no temp file to name, to
    // clean up, or to leave behind when this fails halfway.
    QByteArray png;
    {
        QBuffer buf(&png);
        buf.open(QIODevice::WriteOnly);
        if (!image.save(&buf, "PNG"))
            return {};
    }

    const int q = qBound(1, quality, 100);
    // A GIF has no quality scale, so the setting buys palette entries instead,
    // and the dither follows the palette. Dither DIRECTION matters here in a
    // way it does not for a photo format: every dither pattern is noise, and
    // noise is what LZW cannot compress. Measured on a 3840x2160 frame -
    // 64 colours cost 287 kB undithered and 312 kB with sierra2_4a, while 256
    // colours cost 386 kB and 416 kB. So the cheap end skips the dither
    // outright (which also suits a screenshot: flat UI colours band far less
    // than a photograph would, and undithered text stays crisp), and only the
    // full palette pays for error diffusion. Sizes then rise with the setting,
    // which is the one thing a quality slider must never get backwards.
    const int colors = q < 40 ? 64 : (q < 75 ? 128 : 256);
    const QString dither = q < 40 ? QStringLiteral("none")
                                  : (q < 75 ? QStringLiteral("bayer:bayer_scale=5")
                                            : QStringLiteral("sierra2_4a"));
    // alpha_threshold keeps GIF's single transparent entry: without it a
    // partly transparent capture composites onto black.
    const QString graph =
        QStringLiteral("split[a][b];[a]palettegen=max_colors=%1[p];[b][p]paletteuse=dither=%2"
                       ":alpha_threshold=128")
            .arg(colors)
            .arg(dither);

    QProcess ff;
    ff.start(QStringLiteral("ffmpeg"),
             {QStringLiteral("-hide_banner"), QStringLiteral("-y"),
              QStringLiteral("-nostats"), QStringLiteral("-loglevel"), QStringLiteral("error"),
              QStringLiteral("-f"), QStringLiteral("image2pipe"), QStringLiteral("-i"),
              QStringLiteral("-"), QStringLiteral("-vf"), graph,
              QStringLiteral("-frames:v"), QStringLiteral("1"),
              QStringLiteral("-f"), QStringLiteral("gif"), QStringLiteral("-")});
    if (!ff.waitForStarted(5000)) {
        qWarning() << "FfmpegUtil: still GIF encode could not start ffmpeg";
        return {};
    }
    ff.write(png);
    ff.closeWriteChannel();
    // 20 s covers a 4K frame with a wide margin (~0.5 s measured) and still
    // returns rather than hanging the caller if ffmpeg wedges.
    if (!ff.waitForFinished(20000)) {
        qWarning() << "FfmpegUtil: still GIF encode timed out";
        ff.kill();
        ff.waitForFinished(1000);
        return {};
    }
    if (ff.exitStatus() != QProcess::NormalExit || ff.exitCode() != 0) {
        qWarning() << "FfmpegUtil: still GIF encode failed:"
                   << ff.readAllStandardError().right(400).trimmed();
        return {};
    }
    return ff.readAllStandardOutput();
}

// A hardware encoder id is either the H.264 one ("nvenc", "qsv", "amf", "mf",
// "vaapi") or its HEVC sibling ("hevc-nvenc", ...). One table keeps the
// listing check and the real encode probe from drifting apart.
static QString hardwareCodecName(const QString &id, bool *hevc)
{
    *hevc = id.startsWith(QLatin1String("hevc-"));
    return *hevc ? id.mid(5) : id;
}

bool hardwareEncoderAvailable(const QString &id)
{
    bool hevc = false;
    const QString base = hardwareCodecName(id, &hevc);
    const QSet<QString> &listed = encoders();
    // VAAPI needs a render node; the Windows encoders are validated by the
    // real encode probe below (a listed QSV/AMF/MF encoder can still fail on a
    // machine whose driver does not implement the codec).
    if (base == QLatin1String("vaapi"))
        return listed.contains(hevc ? QStringLiteral("hevc_vaapi") : QStringLiteral("h264_vaapi"))
               && QFileInfo::exists(QStringLiteral("/dev/dri/renderD128"));
    if (base == QLatin1String("nvenc"))
        return listed.contains(hevc ? QStringLiteral("hevc_nvenc") : QStringLiteral("h264_nvenc"));
    if (base == QLatin1String("qsv"))
        return listed.contains(hevc ? QStringLiteral("hevc_qsv") : QStringLiteral("h264_qsv"));
    if (base == QLatin1String("amf"))
        return listed.contains(hevc ? QStringLiteral("hevc_amf") : QStringLiteral("h264_amf"));
    if (base == QLatin1String("mf"))
        return listed.contains(hevc ? QStringLiteral("hevc_mf") : QStringLiteral("h264_mf"));
    // AV1 NVENC (RTX 40+): the only hardware encoder a WebM can carry here.
    if (!hevc && base == QLatin1String("av1-nvenc"))
        return listed.contains(QStringLiteral("av1_nvenc"));
    return false;
}

bool hevcListed()
{
    const QSet<QString> &listed = encoders();
    if (listed.isEmpty())
        return false; // the probe itself failed: no reliable answer
    return listed.contains(QStringLiteral("libx265"))
           || listed.contains(QStringLiteral("hevc_nvenc"))
           || listed.contains(QStringLiteral("hevc_qsv"))
           || listed.contains(QStringLiteral("hevc_amf"))
           || listed.contains(QStringLiteral("hevc_mf"))
           || listed.contains(QStringLiteral("hevc_vaapi"));
}

bool hardwareEncoderWorks(const QString &id)
{
    // The cache is read from the GUI thread (diagnostics, dev buttons) and
    // from pool-thread encoder resolution - guard the hash, but run the
    // probe itself outside the lock (a concurrent duplicate probe is harmless,
    // both sides insert the same answer; holding the lock through it would
    // block a GUI caller for the probe's full 8 s instead).
    static QMutex cacheMutex;
    static QHash<QString, bool> cache;
    {
        QMutexLocker lock(&cacheMutex);
        const auto it = cache.constFind(id);
        if (it != cache.constEnd())
            return *it;
    }
    bool hevc = false;
    const QString base = hardwareCodecName(id, &hevc);
    if (!hardwareEncoderAvailable(id)) {
        QMutexLocker lock(&cacheMutex);
        cache.insert(id, false);
        return false;
    }
    const QString encoder = base == QLatin1String("av1-nvenc")
                                ? QStringLiteral("av1_nvenc")
                                : (hevc ? QStringLiteral("hevc_") : QStringLiteral("h264_"))
                                      + base;
    QStringList args{QStringLiteral("-hide_banner"), QStringLiteral("-loglevel"),
                     QStringLiteral("error"), QStringLiteral("-y")};
    args << QStringLiteral("-f") << QStringLiteral("lavfi")
         << QStringLiteral("-i") << QStringLiteral("testsrc2=size=320x240:rate=30:duration=0.1");
    if (base == QLatin1String("vaapi")) {
        args << QStringLiteral("-vaapi_device") << QStringLiteral("/dev/dri/renderD128")
             << QStringLiteral("-vf") << QStringLiteral("format=nv12,hwupload")
             << QStringLiteral("-c:v") << encoder;
    } else if (base == QLatin1String("qsv")) {
        args << QStringLiteral("-c:v") << encoder
             << QStringLiteral("-pix_fmt") << QStringLiteral("nv12");
    } else if (base == QLatin1String("mf")) {
        // Media Foundation has no CRF mode; a bitrate still proves the driver
        // path accepts the encoder, which is all this probe claims.
        args << QStringLiteral("-c:v") << encoder
             << QStringLiteral("-b:v") << QStringLiteral("2M")
             << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p");
    } else {
        args << QStringLiteral("-c:v") << encoder
             << QStringLiteral("-pix_fmt") << QStringLiteral("yuv420p");
    }
    args << QStringLiteral("-f") << QStringLiteral("null") << QStringLiteral("-");
    QProcess probe;
    probe.setProcessChannelMode(QProcess::MergedChannels);
    probe.start(QStringLiteral("ffmpeg"), args);
    const bool ok = probe.waitForFinished(15000) && probe.exitStatus() == QProcess::NormalExit
                    && probe.exitCode() == 0;
    if (!ok) {
        const bool timedOut = probe.state() == QProcess::Running;
        if (timedOut) {
            probe.kill();
            probe.waitForFinished(2000);
        }
        // Log WHY: "works=n" alone is undiagnosable in the field (session limits,
        // driver mismatch, a missing device node all look identical without it).
        const QString why = timedOut
                                ? QStringLiteral("timed out after 15 s")
                                : QString::fromUtf8(probe.readAll()).right(400).trimmed();
        qInfo().noquote() << "FfmpegUtil: hardware encoder" << id
                          << "is listed but does not encode here"
                          << (why.isEmpty() ? QString() : QStringLiteral("- %1").arg(why));
    }
    QMutexLocker lock(&cacheMutex);
    cache.insert(id, ok);
    return ok;
}

void stopProcess(QProcess *&process, const QStringList &removeAfter)
{
    const auto removeFiles = [removeAfter] {
        for (const QString &f : removeAfter)
            QFile::remove(f);
    };
    if (!process) {
        removeFiles();
        return;
    }
    QProcess *p = process;
    process = nullptr;
    // Standalone: the recorder version disconnected only p->this; with no owner
    // here, drop ALL of p's connections so a queued signal can't reach a
    // now-irrelevant slot before the self-reaping deleteLater below runs.
    QObject::disconnect(p, nullptr, nullptr, nullptr);
    if (p->state() == QProcess::NotRunning) {
        p->deleteLater();
        removeFiles();
        return;
    }
    // Non-blocking escalation: the old terminate + waitForFinished(1000) +
    // kill + waitForFinished(3000) froze the GUI for up to 4 s per process on
    // every cancel/failure (ffmpeg can be slow to flush after SIGTERM). The
    // detached process reaps itself via finished -> deleteLater, and only then
    // drops removeAfter: Linux could unlink under the writer, Windows refuses
    // while ffmpeg holds the file, and its terminate() is a WM_CLOSE a console
    // ffmpeg never reads, so there the exit is the kill below. The singleShot
    // is parented to p, so it auto-cancels if the process dies sooner.
    QObject::connect(p, &QProcess::finished, p, [p, removeFiles] {
        removeFiles();
        p->deleteLater();
    });
    p->closeWriteChannel();
    p->terminate();
    QTimer::singleShot(1000, p, [p] {
        if (p->state() != QProcess::NotRunning)
            p->kill();
    });
}

} // namespace FfmpegUtil
