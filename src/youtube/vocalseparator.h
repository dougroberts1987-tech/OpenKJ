/*
 * Background AI vocal separation queue.
 *
 * For a video karaoke file, creates two alternate versions in the cache dir:
 *   - "No vocals"      (UVR-MDX-NET Inst HQ 3 instrumental)
 *   - "No lead vocal"  (UVR MDX-Net Karaoke 2: lead vocal removed, backing vocals kept)
 * The video stream is copied untouched; only the audio is replaced.
 *
 * This file is part of OpenKJ and is licensed under the GPL v3 or later.
 */

#ifndef VOCALSEPARATOR_H
#define VOCALSEPARATOR_H

#include <QObject>
#include <QProcess>
#include <QQueue>
#include <QTemporaryDir>
#include <memory>

class VocalSeparator : public QObject {
Q_OBJECT
public:
    enum Mode {
        Original = 0,
        NoVocals = 1,
        NoLead = 2
    };

    explicit VocalSeparator(QObject *parent = nullptr);
    ~VocalSeparator() override;

    static QString variantPath(const QString &original, Mode mode);
    static bool hasVariant(const QString &original, Mode mode);
    static bool canProcess(const QString &path);
    static QString modeName(Mode mode);
    // Returns an empty string if the helper tools/models are installed, otherwise what's missing
    static QString missingComponents();

    void enqueue(const QString &path, const QString &displayName);
    bool isPending(const QString &path) const;
    bool isBusy() const { return m_proc != nullptr; }
    QString statusText() const { return m_status; }

signals:
    void statusChanged(const QString &text);
    void variantReady(const QString &originalPath, int mode);
    void jobFailed(const QString &originalPath, const QString &error);

private:
    struct Job {
        QString path;
        QString name;
    };
    enum Step {
        StepExtract,
        StepSeparateFull,
        StepMuxFull,
        StepSeparateLead,
        StepMuxLead,
        StepDone
    };

    QQueue<Job> m_queue;
    Job m_current;
    Step m_step{StepExtract};
    QProcess *m_proc{nullptr};
    std::unique_ptr<QTemporaryDir> m_tmp;
    QString m_status;
    QString m_device;
    QByteArray m_stdoutBuf;
    QString m_errText;

    void startNext();
    void runStep();
    void stepFinished(int exitCode, QProcess::ExitStatus status);
    void fail(const QString &error);
    void setStatus(const QString &text);
    void startProcess(const QString &program, const QStringList &args, bool lowPriority);
    void readOutput();
    QString tmpFile(const QString &name) const;
};

#endif // VOCALSEPARATOR_H
