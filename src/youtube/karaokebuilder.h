/*
 * "Auto-Create New Song": builds a karaoke video from a song's audio.
 *
 *   1. look up lyrics on LRCLIB (line-timed if available, otherwise plain)
 *   2. download the song's audio from YouTube
 *   3. separate the vocals (also gives the "No vocals" version)
 *   4. align every word of the lyrics to the vocals (okj-align)
 *   5. render a 480p lyric video with word-by-word highlighting
 *
 * If no lyrics are found, the YouTube video itself is downloaded instead.
 * Jobs run one at a time in the background.
 *
 * This file is part of OpenKJ and is licensed under the GPL v3 or later.
 */

#ifndef KARAOKEBUILDER_H
#define KARAOKEBUILDER_H

#include <QObject>
#include <QProcess>
#include <QQueue>
#include <QTemporaryDir>
#include <QVector>
#include <functional>
#include <memory>

class QNetworkAccessManager;
class QNetworkReply;

struct LyricLine {
    double start{-1};       // seconds, -1 = unknown
    QString text;
    QStringList words;      // display words
    QVector<double> wStart; // filled after alignment
    QVector<double> wEnd;
};

class KaraokeBuilder : public QObject {
Q_OBJECT
public:
    struct Request {
        QString videoId;
        QString artist;
        QString title;
        int duration{0}; // seconds (from YouTube), 0 = unknown
    };

    explicit KaraokeBuilder(QObject *parent = nullptr);
    ~KaraokeBuilder() override;

    void enqueue(const Request &req);
    bool isBusy() const { return m_running; }
    static QString missingComponents();

    // exposed for testing
    static QVector<LyricLine> parseLrc(const QString &lrc);
    static QVector<LyricLine> parsePlain(const QString &plain);
    static QStringList splitWords(const QString &line);
    static QString normalizeWord(const QString &w);
    static QString buildAss(const QVector<LyricLine> &lines, const QString &artist, const QString &title,
                            double duration);

signals:
    void statusChanged(const QString &text);
    // finished: path of the new video; songId text for the DB ("Auto" or "YouTube");
    // noVocalsReady = the AI "No vocals" version was already produced
    void songReady(const QString &path, const QString &artist, const QString &title, const QString &songIdText,
                   int durationMs, bool lyricsVideo);
    void jobFailed(const QString &name, const QString &error);
    void notice(const QString &text);

private:
    QQueue<Request> m_queue;
    Request m_cur;
    bool m_running{false};
    QProcess *m_proc{nullptr};
    QNetworkAccessManager *m_net{nullptr};
    std::unique_ptr<QTemporaryDir> m_tmp;
    QVector<LyricLine> m_lines;
    bool m_synced{false};
    QString m_audioPath;
    double m_audioDuration{0};
    QByteArray m_buf;
    QString m_err;
    QString m_device;
    QString m_stepLabel;

    void startNext();
    void finishJob();
    void fail(const QString &error);
    void setStatus(const QString &text);
    QString name() const;
    QString tmp(const QString &f) const;
    void run(const QString &program, const QStringList &args, const QString &label,
             std::function<void()> onSuccess, const QString &workDir = QString());

    // steps
    void fetchLyrics();
    void lyricsSearchDone(QNetworkReply *reply, int attempt);
    void downloadAudio();
    void extractMix();
    void separate();
    void makeVocals();
    void align();
    void render();
    void muxNoVocals();
    void fallbackToVideo(const QString &why);
};

#endif // KARAOKEBUILDER_H
