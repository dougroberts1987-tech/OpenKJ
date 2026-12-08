/*
 * "Auto-Create New Song" background builder.
 *
 * This file is part of OpenKJ and is licensed under the GPL v3 or later.
 */

#include "karaokebuilder.h"
#include "okjtools.h"
#include "vocalseparator.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRegularExpression>
#include <QTextStream>
#include <QThread>
#include <QUrl>
#include <QUrlQuery>
#include <algorithm>
#include <cmath>
#include <spdlog/spdlog.h>

namespace {

const char *kSepModel = "UVR-MDX-NET-Inst_HQ_3.onnx";
const char *kAlignModelDir = "omnilingual-ctc";

std::shared_ptr<spdlog::logger> logger() {
    auto l = spdlog::get("logger");
    if (!l) l = spdlog::default_logger();
    return l;
}

QString exe(const QString &base) {
#ifdef Q_OS_WIN
    return base + ".exe";
#else
    return base;
#endif
}

QString alignTool() {
    for (const auto &c : {OkjTools::appToolsDir() + "/" + exe("okj-align"),
                          QCoreApplication::applicationDirPath() + "/" + exe("okj-align")})
        if (QFileInfo(c).isFile())
            return c;
    return {};
}

QString alignModelDir() { return OkjTools::modelsDir() + "/" + kAlignModelDir; }

QString fontFile() {
    QStringList c{QCoreApplication::applicationDirPath() + "/Roboto-Bold.ttf",
                  OkjTools::appToolsDir() + "/Roboto-Bold.ttf",
                  "C:/Windows/Fonts/Roboto-Bold.ttf",
                  "C:/Windows/Fonts/arialbd.ttf"};
    QDir g("/usr/share/fonts/truetype/google-fonts/ofl/roboto");
    for (const auto &f : g.entryList({"Roboto*.ttf"}))
        c << g.filePath(f);
    for (const auto &f : c)
        if (QFileInfo(f).isFile())
            return f;
    return {};
}

QString assEscape(QString s) {
    s.replace('\\', '/');
    s.replace('{', '(');
    s.replace('}', ')');
    s.replace('\n', ' ');
    return s;
}

QString assTime(double t) {
    if (t < 0) t = 0;
    int cs = static_cast<int>(std::lround(t * 100));
    int h = cs / 360000;
    cs %= 360000;
    int m = cs / 6000;
    cs %= 6000;
    int s = cs / 100;
    cs %= 100;
    return QString("%1:%2:%3.%4").arg(h).arg(m, 2, 10, QChar('0')).arg(s, 2, 10, QChar('0')).arg(cs, 2, 10, QChar('0'));
}

bool isCjk(QChar c) {
    ushort u = c.unicode();
    return (u >= 0x3040 && u <= 0x30FF) || (u >= 0x3400 && u <= 0x9FFF) || (u >= 0xF900 && u <= 0xFAFF);
}

} // namespace

KaraokeBuilder::KaraokeBuilder(QObject *parent) : QObject(parent) {
    m_net = new QNetworkAccessManager(this);
}

KaraokeBuilder::~KaraokeBuilder() {
    if (m_proc) {
        m_proc->disconnect(this);
        m_proc->kill();
        m_proc->waitForFinished(3000);
        delete m_proc;
    }
}

QString KaraokeBuilder::missingComponents() {
    QStringList missing;
    if (OkjTools::ytDlp().isEmpty()) missing << "yt-dlp";
    if (OkjTools::ffmpeg().isEmpty()) missing << "ffmpeg";
    if (OkjTools::vocalSep().isEmpty()) missing << "okj-vocalsep";
    if (alignTool().isEmpty()) missing << "okj-align";
    if (!QFileInfo(OkjTools::modelsDir() + "/" + kSepModel).isFile()) missing << kSepModel;
    if (!QFileInfo(alignModelDir() + "/model.int8.onnx").isFile()) missing << "lyrics timing model";
    if (fontFile().isEmpty()) missing << "Roboto font";
    return missing.join(", ");
}

// ------------------------------------------------------------------ lyrics text

QStringList KaraokeBuilder::splitWords(const QString &line) {
    QStringList out;
    const auto parts = line.simplified().split(' ', Qt::SkipEmptyParts);
    for (const auto &p : parts) {
        bool cjk = std::any_of(p.begin(), p.end(), [](QChar c) { return isCjk(c); });
        if (!cjk) {
            out << p;
            continue;
        }
        // Chinese / Japanese lines have no spaces: one "word" per character
        QString pending;
        for (QChar c : p) {
            if (isCjk(c)) {
                if (!pending.isEmpty()) { out << pending; pending.clear(); }
                out << QString(c);
            } else {
                pending += c;
            }
        }
        if (!pending.isEmpty()) out << pending;
    }
    return out;
}

QString KaraokeBuilder::normalizeWord(const QString &w) {
    QString n;
    for (QChar c : w.toLower()) {
        if (c.isLetterOrNumber() || c == '\'')
            n += c;
        else if (c == QChar(0x2019))
            n += '\'';
    }
    return n;
}

QVector<LyricLine> KaraokeBuilder::parseLrc(const QString &lrc) {
    static const QRegularExpression stamp(R"(\[(\d+):(\d+(?:[.:]\d+)?)\])");
    QVector<LyricLine> out;
    for (const auto &raw : lrc.split('\n')) {
        QString line = raw.trimmed();
        QVector<double> times;
        auto it = stamp.globalMatch(line);
        int lastEnd = 0;
        while (it.hasNext()) {
            auto m = it.next();
            if (m.capturedStart() != lastEnd) break;
            QString sec = m.captured(2);
            sec.replace(':', '.');
            times << m.captured(1).toInt() * 60.0 + sec.toDouble();
            lastEnd = m.capturedEnd();
        }
        if (times.isEmpty()) continue;
        QString text = line.mid(lastEnd).trimmed();
        // strip inline word stamps of "enhanced" LRC: <00:12.34>
        text.remove(QRegularExpression(R"(<\d+:\d+(?:[.:]\d+)?>)"));
        text = text.simplified();
        for (double t : times) {
            LyricLine l;
            l.start = t;
            l.text = text;
            l.words = splitWords(text);
            out << l;
        }
    }
    std::stable_sort(out.begin(), out.end(), [](const LyricLine &a, const LyricLine &b) { return a.start < b.start; });
    QVector<LyricLine> filtered;
    for (const auto &l : out)
        if (!l.words.isEmpty())
            filtered << l;
    return filtered;
}

QVector<LyricLine> KaraokeBuilder::parsePlain(const QString &plain) {
    QVector<LyricLine> out;
    static const QRegularExpression section(R"(^\s*[\[\(][^\]\)]*[\]\)]\s*$)");
    for (const auto &raw : plain.split('\n')) {
        QString text = raw.simplified();
        if (text.isEmpty() || section.match(text).hasMatch())
            continue;
        LyricLine l;
        l.text = text;
        l.words = splitWords(text);
        if (!l.words.isEmpty())
            out << l;
    }
    return out;
}

// ------------------------------------------------------------------ video subtitles

QString KaraokeBuilder::buildAss(const QVector<LyricLine> &lines, const QString &artist, const QString &title,
                                 double duration) {
    QString s;
    QTextStream ts(&s);
    ts << "[Script Info]\nScriptType: v4.00+\nPlayResX: 854\nPlayResY: 480\nWrapStyle: 0\nScaledBorderAndShadow: yes\n\n";
    ts << "[V4+ Styles]\n";
    ts << "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, "
          "Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, "
          "MarginR, MarginV, Encoding\n";
    // sung = gold (&H0000C8FF), not yet sung = white
    ts << "Style: Lyric,Roboto,38,&H0000C8FF,&H00FFFFFF,&H00000000,&H78000000,-1,0,0,0,100,100,0,0,1,3,1,5,40,40,20,1\n";
    ts << "Style: Info,Roboto,30,&H00FFFFFF,&H00FFFFFF,&H00000000,&H78000000,-1,0,0,0,100,100,0,0,1,2,1,5,40,40,20,1\n\n";
    ts << "[Events]\nFormat: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";

    const int n = lines.size();
    const int rowY[2] = {190, 310};
    QVector<double> st(n), en(n), appear(n), disappear(n);
    for (int i = 0; i < n; ++i) {
        st[i] = lines[i].wStart.isEmpty() ? 0 : lines[i].wStart.first();
        en[i] = lines[i].wEnd.isEmpty() ? st[i] + 1 : lines[i].wEnd.last();
    }
    for (int i = 0; i < n; ++i) {
        double a = st[i] - 3.0;
        if (i >= 2) a = std::max(a, disappear[i - 2] + 0.05);
        if (i >= 1) a = std::max(a, st[i - 1] - 0.5); // never show more than one line ahead
        appear[i] = std::max(0.0, std::min(a, st[i] - 0.2));
        double d = en[i] + 1.0;
        if (i + 2 < n) d = std::min(d, std::max(en[i] + 0.15, st[i + 2] - 1.0));
        disappear[i] = std::min(d, duration > 0 ? duration : d);
    }

    // title card
    double firstAppear = n > 0 ? appear[0] : duration;
    if (firstAppear > 2.5) {
        double t1 = std::min(firstAppear - 0.3, 9.0);
        ts << "Dialogue: 0," << assTime(0.3) << "," << assTime(t1) << ",Info,,0,0,0,,{\\fad(400,400)\\pos(427,200)\\fs46}"
           << assEscape(title) << "\n";
        if (!artist.isEmpty())
            ts << "Dialogue: 0," << assTime(0.3) << "," << assTime(t1) << ",Info,,0,0,0,,{\\fad(400,400)\\pos(427,265)\\fs30\\b0}"
               << assEscape(artist) << "\n";
    }

    for (int i = 0; i < n; ++i) {
        const auto &l = lines[i];
        // countdown before a line that follows a long break
        double gapStart = i == 0 ? 0.0 : en[i - 1];
        if (st[i] - gapStart > 9.0 && st[i] > 4.0) {
            for (int k = 3; k >= 1; --k) {
                double t0 = st[i] - k;
                ts << "Dialogue: 1," << assTime(t0) << "," << assTime(t0 + 0.9) << ",Info,,0,0,0,,{\\pos(427,95)\\fs34\\fad(0,250)}"
                   << k << "\n";
            }
        }
        QString text = QString("{\\fad(200,200)\\pos(427,%1)\\k%2}")
                               .arg(rowY[i % 2])
                               .arg(std::max(0L, std::lround((st[i] - appear[i]) * 100)));
        long prevCs = std::lround((st[i] - appear[i]) * 100);
        for (int j = 0; j < l.words.size(); ++j) {
            const bool last = j + 1 >= l.words.size();
            const double next = last ? l.wEnd[j] : l.wStart[j + 1];
            // fill while the word is sung, then hold during any pause before the next word
            double fillEnd = last ? l.wEnd[j] : std::min(next, std::max(l.wEnd[j], l.wStart[j] + 0.15) + 0.3);
            long dur = std::max(1L, std::lround((fillEnd - appear[i]) * 100) - prevCs);
            prevCs += dur;
            text += QString("{\\kf%1}%2").arg(dur).arg(assEscape(l.words[j]));
            long gap = last ? 0 : std::lround((next - appear[i]) * 100) - prevCs;
            if (!last) {
                text += ' ';
                if (gap > 4) {
                    text += QString("{\\k%1}").arg(gap);
                    prevCs += gap;
                }
            }
        }
        ts << "Dialogue: 0," << assTime(appear[i]) << "," << assTime(disappear[i]) << ",Lyric,,0,0,0,," << text << "\n";
    }
    if (n > 0 && duration - en[n - 1] > 4) {
        ts << "Dialogue: 0," << assTime(disappear[n - 1] + 0.3) << "," << assTime(duration - 0.5)
           << ",Info,,0,0,0,,{\\fad(400,600)\\pos(427,240)\\fs26\\b0}" << assEscape(title) << "\n";
    }
    ts.flush();
    return s;
}

// ------------------------------------------------------------------ queue

void KaraokeBuilder::enqueue(const Request &req) {
    m_queue.enqueue(req);
    if (!m_running)
        startNext();
    else
        setStatus(m_stepLabel);
}

QString KaraokeBuilder::name() const {
    return m_cur.artist.isEmpty() ? m_cur.title : m_cur.artist + " - " + m_cur.title;
}

QString KaraokeBuilder::tmp(const QString &f) const { return m_tmp->path() + "/" + f; }

void KaraokeBuilder::setStatus(const QString &text) {
    m_stepLabel = text;
    QString full = text;
    if (!full.isEmpty() && !m_queue.isEmpty())
        full += tr(" (+%1 waiting)").arg(m_queue.size());
    emit statusChanged(full);
}

void KaraokeBuilder::startNext() {
    if (m_queue.isEmpty()) {
        m_running = false;
        m_tmp.reset();
        setStatus(QString());
        return;
    }
    m_running = true;
    m_cur = m_queue.dequeue();
    m_lines.clear();
    m_synced = false;
    m_audioPath.clear();
    m_audioDuration = 0;
    m_tmp = std::make_unique<QTemporaryDir>(QDir::tempPath() + "/okj-autocreate-XXXXXX");
    QString missing = missingComponents();
    if (!missing.isEmpty()) {
        fail(tr("Auto-Create components are missing: %1").arg(missing));
        return;
    }
    downloadAudio();
}

void KaraokeBuilder::fail(const QString &error) {
    logger()->error("[AutoCreate] {} failed: {}", name().toStdString(), error.toStdString());
    if (m_proc) {
        QProcess *p = m_proc;
        m_proc = nullptr;
        p->disconnect(this);
        p->kill();
        p->deleteLater();
    }
    emit jobFailed(name(), error);
    m_tmp.reset();
    startNext();
}

void KaraokeBuilder::finishJob() {
    m_tmp.reset();
    startNext();
}

void KaraokeBuilder::run(const QString &program, const QStringList &args, const QString &label,
                         std::function<void()> onSuccess, const QString &workDir) {
    m_buf.clear();
    m_err.clear();
    setStatus(label);
    m_proc = new QProcess(this);
    OkjTools::makeBackground(*m_proc, true);
    if (!workDir.isEmpty())
        m_proc->setWorkingDirectory(workDir);
    connect(m_proc, &QProcess::readyReadStandardOutput, this, [this, label]() {
        m_buf += m_proc->readAllStandardOutput();
        int idx;
        while ((idx = m_buf.indexOf('\n')) >= 0) {
            QString line = QString::fromUtf8(m_buf.left(idx)).trimmed();
            m_buf.remove(0, idx + 1);
            static const QRegularExpression ytPct(R"(\[download\]\s+([\d.]+)%)");
            if (line.startsWith("PROGRESS ")) {
                auto p = line.split(' ');
                if (p.size() == 3 && p[2].toInt() > 0)
                    setStatus(QString("%1 %2%").arg(label).arg(p[1].toInt() * 100 / p[2].toInt()));
            } else if (line.startsWith("DEVICE ")) {
                m_device = line.mid(7);
            } else if (line.startsWith("OKJFILE:")) {
                m_audioPath = line.mid(8).trimmed();
            } else if (auto m = ytPct.match(line); m.hasMatch()) {
                setStatus(QString("%1 %2%").arg(label).arg(static_cast<int>(m.captured(1).toDouble())));
            } else if (line.startsWith("ERROR")) {
                m_err += line + "\n";
            }
        }
    });
    connect(m_proc, &QProcess::readyReadStandardError, this, [this]() {
        m_err += QString::fromUtf8(m_proc->readAllStandardError());
        if (m_err.size() > 4000) m_err = m_err.right(4000);
    });
    connect(m_proc, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this, onSuccess](int code, QProcess::ExitStatus st) {
                QProcess *p = m_proc;
                m_proc = nullptr;
                if (p) p->deleteLater();
                if (st != QProcess::NormalExit || code != 0) {
                    QString e = m_err.trimmed().section('\n', -3);
                    fail(e.isEmpty() ? tr("helper exited with code %1").arg(code) : e);
                    return;
                }
                onSuccess();
            });
    connect(m_proc, &QProcess::errorOccurred, this, [this, program](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            fail(tr("Could not start %1").arg(QFileInfo(program).fileName()));
    });
    logger()->info("[AutoCreate] {} {}", program.toStdString(), args.join(' ').toStdString());
    m_proc->start(program, args);
}

// ------------------------------------------------------------------ steps

void KaraokeBuilder::downloadAudio() {
    QStringList args = OkjTools::ytDlpBaseArgs();
    args << "--no-playlist" << "--newline" << "--progress"
         << "-f" << "ba[ext=m4a]/ba"
         << "-o" << tmp("audio.%(ext)s")
         << "--print" << "after_move:OKJFILE:%(filepath)s"
         << ("https://www.youtube.com/watch?v=" + m_cur.videoId);
    run(OkjTools::ytDlp(), args, tr("Auto-Create: downloading \"%1\"").arg(name()), [this]() {
        if (m_audioPath.isEmpty() || !QFileInfo::exists(m_audioPath)) {
            QDir d(m_tmp->path());
            auto files = d.entryList({"audio.*"}, QDir::Files);
            if (!files.isEmpty())
                m_audioPath = d.filePath(files.first());
        }
        if (m_audioPath.isEmpty()) {
            fail(tr("audio download failed"));
            return;
        }
        extractMix();
    });
}

void KaraokeBuilder::extractMix() {
    run(OkjTools::ffmpeg(),
        {"-hide_banner", "-loglevel", "error", "-y", "-i", m_audioPath, "-vn", "-ac", "2", "-ar", "44100", "-f", "f32le",
         tmp("mix.f32")},
        tr("Auto-Create: preparing \"%1\"").arg(name()), [this]() {
            m_audioDuration = QFileInfo(tmp("mix.f32")).size() / (44100.0 * 2 * 4);
            if (m_audioDuration < 5) {
                fail(tr("the downloaded audio is empty"));
                return;
            }
            fetchLyrics();
        });
}

void KaraokeBuilder::fetchLyrics() {
    setStatus(tr("Auto-Create: looking up lyrics for \"%1\"").arg(name()));
    QUrl url(qEnvironmentVariable("OKJ_LRCLIB_URL", "https://lrclib.net") + "/api/search");
    QUrlQuery q;
    q.addQueryItem("track_name", m_cur.title);
    if (!m_cur.artist.isEmpty())
        q.addQueryItem("artist_name", m_cur.artist);
    url.setQuery(q);
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader, "OpenKJ-AutoCreate/2.0.8 (https://github.com/OpenKJ/OpenKJ)");
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    auto *reply = m_net->get(req);
    connect(reply, &QNetworkReply::finished, this, [this, reply]() { lyricsSearchDone(reply, 0); });
}

void KaraokeBuilder::lyricsSearchDone(QNetworkReply *reply, int attempt) {
    reply->deleteLater();
    QJsonArray results;
    if (reply->error() == QNetworkReply::NoError)
        results = QJsonDocument::fromJson(reply->readAll()).array();
    else
        logger()->warn("[AutoCreate] LRCLIB request failed: {}", reply->errorString().toStdString());

    // pick: synced lyrics with the closest duration, else plain lyrics
    int bestSynced = -1, bestPlain = -1;
    double bestSyncedDiff = 1e9, bestPlainDiff = 1e9;
    for (int i = 0; i < results.size(); ++i) {
        auto o = results[i].toObject();
        if (o.value("instrumental").toBool())
            continue;
        double d = o.value("duration").toDouble();
        double diff = d > 0 ? std::fabs(d - m_audioDuration) : 30;
        if (!o.value("syncedLyrics").toString().trimmed().isEmpty() && diff < bestSyncedDiff) {
            bestSynced = i;
            bestSyncedDiff = diff;
        }
        if (!o.value("plainLyrics").toString().trimmed().isEmpty() && diff < bestPlainDiff) {
            bestPlain = i;
            bestPlainDiff = diff;
        }
    }
    if (bestSynced >= 0 && bestSyncedDiff <= 20) {
        m_lines = parseLrc(results[bestSynced].toObject().value("syncedLyrics").toString());
        m_synced = true;
    } else if (bestPlain >= 0 && bestPlainDiff <= 45) {
        m_lines = parsePlain(results[bestPlain].toObject().value("plainLyrics").toString());
        m_synced = false;
    }
    if (!m_lines.isEmpty()) {
        logger()->info("[AutoCreate] Lyrics for {}: {} lines ({})", name().toStdString(), m_lines.size(),
                       m_synced ? "line-timed" : "plain");
        separate();
        return;
    }
    if (attempt == 0) {
        // broader search: free text
        QUrl url(qEnvironmentVariable("OKJ_LRCLIB_URL", "https://lrclib.net") + "/api/search");
        QUrlQuery q;
        q.addQueryItem("q", (m_cur.artist + " " + m_cur.title).simplified());
        url.setQuery(q);
        QNetworkRequest req(url);
        req.setHeader(QNetworkRequest::UserAgentHeader, "OpenKJ-AutoCreate/2.0.8 (https://github.com/OpenKJ/OpenKJ)");
        auto *r = m_net->get(req);
        connect(r, &QNetworkReply::finished, this, [this, r]() { lyricsSearchDone(r, 1); });
        return;
    }
    fallbackToVideo(tr("no lyrics were found"));
}

void KaraokeBuilder::separate() {
    const int threads = std::max(1, QThread::idealThreadCount() - 1);
    run(OkjTools::vocalSep(),
        {"--model", OkjTools::modelsDir() + "/" + kSepModel, "--nfft", "6144", "--dimf", "3072",
         "--threads", QString::number(threads), "--in", tmp("mix.f32"), "--out", tmp("inst.f32")},
        tr("Auto-Create: separating vocals of \"%1\"").arg(name()), [this]() { makeVocals(); });
}

void KaraokeBuilder::makeVocals() {
    run(OkjTools::ffmpeg(),
        {"-hide_banner", "-loglevel", "error", "-y",
         "-f", "f32le", "-ar", "44100", "-ac", "2", "-i", tmp("mix.f32"),
         "-f", "f32le", "-ar", "44100", "-ac", "2", "-i", tmp("inst.f32"),
         "-filter_complex", "[1:a]volume=-1[n];[0:a][n]amix=inputs=2:normalize=0,pan=mono|c0=0.5*c0+0.5*c1,aresample=16000",
         "-f", "f32le", "-ar", "16000", "-ac", "1", tmp("vocals16k.f32")},
        tr("Auto-Create: preparing \"%1\"").arg(name()), [this]() { align(); });
}

void KaraokeBuilder::align() {
    QFile f(tmp("lyrics.txt"));
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text)) {
        fail(tr("cannot write lyrics file"));
        return;
    }
    QTextStream ts(&f);
    ts.setCodec("UTF-8");
    for (const auto &l : m_lines) {
        ts << "L\t" << (m_synced ? l.start : -1.0) << "\n";
        for (const auto &w : l.words)
            ts << "W\t" << normalizeWord(w) << "\n";
    }
    ts.flush();
    f.close();
    const int threads = std::max(1, QThread::idealThreadCount() - 1);
    run(alignTool(),
        {"--model", alignModelDir() + "/model.int8.onnx", "--tokens", alignModelDir() + "/tokens.txt",
         "--threads", QString::number(threads),
         "--audio", tmp("vocals16k.f32"), "--lyrics", tmp("lyrics.txt"), "--out", tmp("words.txt")},
        tr("Auto-Create: syncing lyrics of \"%1\"").arg(name()), [this]() {
            QFile wf(tmp("words.txt"));
            if (!wf.open(QIODevice::ReadOnly | QIODevice::Text)) {
                fail(tr("lyrics timing produced no output"));
                return;
            }
            const auto rows = QString::fromUtf8(wf.readAll()).split('\n', Qt::SkipEmptyParts);
            int k = 0;
            for (auto &l : m_lines) {
                l.wStart.clear();
                l.wEnd.clear();
                for (int j = 0; j < l.words.size(); ++j, ++k) {
                    auto p = k < rows.size() ? rows[k].split('\t') : QStringList();
                    double s = p.size() >= 3 ? p[1].toDouble() : (l.wStart.isEmpty() ? 0 : l.wEnd.last());
                    double e = p.size() >= 3 ? p[2].toDouble() : s + 0.3;
                    l.wStart << s;
                    l.wEnd << e;
                }
            }
            render();
        });
}

void KaraokeBuilder::render() {
    QFile af(tmp("lyrics.ass"));
    if (!af.open(QIODevice::WriteOnly)) {
        fail(tr("cannot write subtitle file"));
        return;
    }
    af.write(buildAss(m_lines, m_cur.artist, m_cur.title, m_audioDuration).toUtf8());
    af.close();
    QDir().mkpath(tmp("fonts"));
    QFile::copy(fontFile(), tmp("fonts/") + QFileInfo(fontFile()).fileName());
    // relative paths + working directory avoid escaping Windows drive letters in the filter string
    run(OkjTools::ffmpeg(),
        {"-hide_banner", "-loglevel", "error", "-y",
         "-f", "lavfi", "-i", "color=c=0x0d1430:s=854x480:r=25",
         "-i", m_audioPath,
         "-t", QString::number(m_audioDuration, 'f', 2),
         "-vf", "subtitles=lyrics.ass:fontsdir=fonts",
         "-map", "0:v", "-map", "1:a",
         "-c:v", "libx264", "-preset", "veryfast", "-tune", "stillimage", "-crf", "26", "-pix_fmt", "yuv420p",
         "-c:a", "aac", "-b:a", "192k", "-movflags", "+faststart", "out.mp4"},
        tr("Auto-Create: making the karaoke video for \"%1\"").arg(name()), [this]() { muxNoVocals(); },
        m_tmp->path());
}

void KaraokeBuilder::muxNoVocals() {
    QString base = name();
    base.replace(QRegularExpression(R"([<>:"/\\|?*\x00-\x1F])"), "_");
    const QString finalPath = OkjTools::youtubeDir() + "/" + base.left(90).trimmed() + " (Auto-Created) [" + m_cur.videoId + "].mp4";
    QFile::remove(finalPath);
    if (!QFile::rename(tmp("out.mp4"), finalPath) && !QFile::copy(tmp("out.mp4"), finalPath)) {
        fail(tr("could not save %1").arg(finalPath));
        return;
    }
    const QString noVocals = VocalSeparator::variantPath(finalPath, VocalSeparator::NoVocals);
    run(OkjTools::ffmpeg(),
        {"-hide_banner", "-loglevel", "error", "-y", "-i", finalPath,
         "-f", "f32le", "-ar", "44100", "-ac", "2", "-i", tmp("inst.f32"),
         "-map", "0:v:0", "-map", "1:a:0", "-c:v", "copy", "-c:a", "aac", "-b:a", "256k", "-shortest",
         tmp("novocals.mkv")},
        tr("Auto-Create: finishing \"%1\"").arg(name()), [this, finalPath, noVocals]() {
            QFile::remove(noVocals);
            if (!QFile::rename(tmp("novocals.mkv"), noVocals))
                QFile::copy(tmp("novocals.mkv"), noVocals);
            logger()->info("[AutoCreate] Created {}", finalPath.toStdString());
            emit songReady(finalPath, m_cur.artist, m_cur.title, "Auto",
                           static_cast<int>(m_audioDuration * 1000), true);
            finishJob();
        });
}

void KaraokeBuilder::fallbackToVideo(const QString &why) {
    emit notice(tr("Auto-Create: %1 for \"%2\", so the YouTube video was added instead (with AI vocal removal).")
                        .arg(why, name()));
    QStringList args = OkjTools::ytDlpBaseArgs();
    args << "--no-playlist" << "--newline" << "--progress" << "--windows-filenames"
         << "-f" << "bv*[height<=480][vcodec^=avc1]+ba[ext=m4a]/bv*[height<=480]+ba/b[height<=480]/b"
         << "--merge-output-format" << "mp4"
         << "-o" << (OkjTools::youtubeDir() + "/%(title).80B [%(id)s].%(ext)s")
         << "--print" << "after_move:OKJFILE:%(filepath)s"
         << ("https://www.youtube.com/watch?v=" + m_cur.videoId);
    m_audioPath.clear();
    run(OkjTools::ytDlp(), args, tr("Auto-Create: downloading video for \"%1\"").arg(name()), [this]() {
        if (m_audioPath.isEmpty() || !QFileInfo::exists(m_audioPath)) {
            fail(tr("video download failed"));
            return;
        }
        emit songReady(m_audioPath, m_cur.artist, m_cur.title, "YouTube", static_cast<int>(m_audioDuration * 1000),
                       false);
        finishJob();
    });
}
