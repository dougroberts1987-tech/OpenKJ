/*
 * Background AI vocal separation queue.
 *
 * This file is part of OpenKJ and is licensed under the GPL v3 or later.
 */

#include "vocalseparator.h"
#include "okjtools.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QThread>
#include <spdlog/spdlog.h>

namespace {

struct ModelInfo {
    const char *file;
    int nfft;
    int dimF;
};

const ModelInfo kFullModel{"UVR-MDX-NET-Inst_HQ_3.onnx", 6144, 3072};
const ModelInfo kLeadModel{"UVR_MDXNET_KARA_2.onnx", 5120, 2048};

std::shared_ptr<spdlog::logger> logger() {
    auto l = spdlog::get("logger");
    if (!l) l = spdlog::default_logger();
    return l;
}

} // namespace

VocalSeparator::VocalSeparator(QObject *parent) : QObject(parent) {}

VocalSeparator::~VocalSeparator() {
    if (m_proc) {
        m_proc->disconnect(this);
        m_proc->kill();
        m_proc->waitForFinished(3000);
        delete m_proc;
        m_proc = nullptr;
    }
}

QString VocalSeparator::variantPath(const QString &original, Mode mode) {
    if (mode == Original)
        return original;
    QByteArray hash = QCryptographicHash::hash(QFileInfo(original).absoluteFilePath().toUtf8(),
                                               QCryptographicHash::Sha1).toHex().left(16);
    QString base = QFileInfo(original).completeBaseName();
    base.replace(QRegExp("[^A-Za-z0-9 _\\-\\(\\)\\[\\]]"), "_");
    base = base.left(60).trimmed();
    QString suffix = (mode == NoVocals) ? "no-vocals" : "no-lead";
    return OkjTools::vocalCacheDir() + "/" + base + " " + QString::fromLatin1(hash) + "." + suffix + ".mkv";
}

bool VocalSeparator::hasVariant(const QString &original, Mode mode) {
    if (mode == Original)
        return true;
    QFileInfo fi(variantPath(original, mode));
    return fi.isFile() && fi.size() > 0;
}

bool VocalSeparator::canProcess(const QString &path) {
    return OkjTools::isVideoFile(path);
}

QString VocalSeparator::modeName(Mode mode) {
    switch (mode) {
        case NoVocals:
            return tr("No vocals");
        case NoLead:
            return tr("No lead vocal");
        default:
            return tr("Original");
    }
}

QString VocalSeparator::missingComponents() {
    QStringList missing;
    if (OkjTools::ffmpeg().isEmpty())
        missing << "ffmpeg";
    if (OkjTools::vocalSep().isEmpty())
        missing << "okj-vocalsep";
    QDir models(OkjTools::modelsDir());
    if (!models.exists(kFullModel.file))
        missing << kFullModel.file;
    if (!models.exists(kLeadModel.file))
        missing << kLeadModel.file;
    return missing.join(", ");
}

bool VocalSeparator::isPending(const QString &path) const {
    if (m_proc && m_current.path == path)
        return true;
    for (const auto &j : m_queue)
        if (j.path == path)
            return true;
    return false;
}

void VocalSeparator::enqueue(const QString &path, const QString &displayName) {
    if (!canProcess(path) || isPending(path))
        return;
    if (hasVariant(path, NoVocals) && hasVariant(path, NoLead))
        return;
    m_queue.enqueue({path, displayName});
    logger()->info("[VocalSeparator] Queued {}", path.toStdString());
    if (!m_proc)
        startNext();
    else
        setStatus(m_status);
}

void VocalSeparator::setStatus(const QString &text) {
    m_status = text;
    QString full = text;
    if (!m_queue.isEmpty())
        full += tr(" (+%1 waiting)").arg(m_queue.size());
    emit statusChanged(full);
}

QString VocalSeparator::tmpFile(const QString &name) const {
    return m_tmp->path() + "/" + name;
}

void VocalSeparator::startNext() {
    if (m_queue.isEmpty()) {
        m_tmp.reset();
        setStatus(QString());
        return;
    }
    m_current = m_queue.dequeue();
    QString missing = missingComponents();
    if (!missing.isEmpty()) {
        fail(tr("AI vocal removal components are missing: %1").arg(missing));
        return;
    }
    m_tmp = std::make_unique<QTemporaryDir>(QDir::tempPath() + "/okj-vocalsep-XXXXXX");
    m_step = StepExtract;
    runStep();
}

void VocalSeparator::runStep() {
    // Skip steps whose output already exists
    if (m_step == StepSeparateFull && hasVariant(m_current.path, NoVocals))
        m_step = StepSeparateLead;
    if (m_step == StepSeparateLead && hasVariant(m_current.path, NoLead))
        m_step = StepDone;
    if (m_step == StepDone) {
        logger()->info("[VocalSeparator] Finished {}", m_current.path.toStdString());
        m_tmp.reset();
        startNext();
        return;
    }

    const QString ff = OkjTools::ffmpeg();
    const QString sep = OkjTools::vocalSep();
    const int threads = std::max(1, QThread::idealThreadCount() - 1);
    auto sepArgs = [&](const ModelInfo &m, const QString &out) {
        return QStringList{"--model", OkjTools::modelsDir() + "/" + m.file,
                           "--nfft", QString::number(m.nfft),
                           "--dimf", QString::number(m.dimF),
                           "--threads", QString::number(threads),
                           "--in", tmpFile("mix.f32"),
                           "--out", out};
    };
    auto muxArgs = [&](const QString &audio, const QString &out) {
        return QStringList{"-hide_banner", "-loglevel", "error", "-y",
                           "-i", m_current.path,
                           "-f", "f32le", "-ar", "44100", "-ac", "2", "-i", audio,
                           "-map", "0:v:0?", "-map", "1:a:0",
                           "-c:v", "copy", "-c:a", "aac", "-b:a", "256k",
                           "-shortest", out};
    };

    switch (m_step) {
        case StepExtract:
            setStatus(tr("AI vocals: preparing \"%1\"").arg(m_current.name));
            startProcess(ff, {"-hide_banner", "-loglevel", "error", "-y", "-i", m_current.path,
                              "-vn", "-ac", "2", "-ar", "44100", "-f", "f32le", tmpFile("mix.f32")}, true);
            break;
        case StepSeparateFull:
            setStatus(tr("AI vocals: removing all vocals from \"%1\"").arg(m_current.name));
            startProcess(sep, sepArgs(kFullModel, tmpFile("novocals.f32")), true);
            break;
        case StepMuxFull:
            startProcess(ff, muxArgs(tmpFile("novocals.f32"), tmpFile("novocals.mkv")), true);
            break;
        case StepSeparateLead:
            setStatus(tr("AI vocals: removing lead vocal from \"%1\"").arg(m_current.name));
            startProcess(sep, sepArgs(kLeadModel, tmpFile("nolead.f32")), true);
            break;
        case StepMuxLead:
            startProcess(ff, muxArgs(tmpFile("nolead.f32"), tmpFile("nolead.mkv")), true);
            break;
        case StepDone:
            break;
    }
}

void VocalSeparator::startProcess(const QString &program, const QStringList &args, bool lowPriority) {
    m_stdoutBuf.clear();
    m_errText.clear();
    m_proc = new QProcess(this);
    OkjTools::makeBackground(*m_proc, lowPriority);
    connect(m_proc, &QProcess::readyReadStandardOutput, this, &VocalSeparator::readOutput);
    connect(m_proc, &QProcess::readyReadStandardError, this, [this]() {
        m_errText += QString::fromUtf8(m_proc->readAllStandardError());
        if (m_errText.size() > 4000)
            m_errText = m_errText.right(4000);
    });
    connect(m_proc, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this, &VocalSeparator::stepFinished);
    connect(m_proc, &QProcess::errorOccurred, this, [this, program](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            fail(tr("Could not start %1").arg(QFileInfo(program).fileName()));
    });
    logger()->info("[VocalSeparator] Running {} {}", program.toStdString(), args.join(' ').toStdString());
    m_proc->start(program, args);
}

void VocalSeparator::readOutput() {
    if (!m_proc)
        return;
    m_stdoutBuf += m_proc->readAllStandardOutput();
    int idx;
    while ((idx = m_stdoutBuf.indexOf('\n')) >= 0) {
        QString line = QString::fromUtf8(m_stdoutBuf.left(idx)).trimmed();
        m_stdoutBuf.remove(0, idx + 1);
        if (line.startsWith("DEVICE ")) {
            m_device = line.mid(7) == "gpu" ? tr("GPU") : tr("CPU");
        } else if (line.startsWith("PROGRESS ")) {
            auto parts = line.split(' ');
            if (parts.size() == 3 && parts[2].toInt() > 0) {
                int pct = parts[1].toInt() * 100 / parts[2].toInt();
                QString what = (m_step == StepSeparateFull) ? tr("removing all vocals from")
                                                            : tr("removing lead vocal from");
                setStatus(tr("AI vocals (%1): %2 \"%3\" %4%")
                                  .arg(m_device.isEmpty() ? tr("CPU") : m_device, what, m_current.name)
                                  .arg(pct));
            }
        } else if (line.startsWith("ERROR ")) {
            m_errText += line.mid(6) + "\n";
        }
    }
}

void VocalSeparator::stepFinished(int exitCode, QProcess::ExitStatus status) {
    QProcess *p = m_proc;
    m_proc = nullptr;
    if (p)
        p->deleteLater();
    if (status != QProcess::NormalExit || exitCode != 0) {
        QString err = m_errText.trimmed();
        if (err.isEmpty())
            err = tr("helper exited with code %1").arg(exitCode);
        fail(err);
        return;
    }
    auto finishVariant = [this](const QString &tmpName, Mode mode) {
        const QString dest = variantPath(m_current.path, mode);
        QFile::remove(dest);
        if (!QFile::rename(tmpFile(tmpName), dest) && !QFile::copy(tmpFile(tmpName), dest)) {
            fail(tr("Could not write %1").arg(dest));
            return false;
        }
        logger()->info("[VocalSeparator] Created {}", dest.toStdString());
        emit variantReady(m_current.path, mode);
        return true;
    };
    switch (m_step) {
        case StepExtract:
            m_step = StepSeparateFull;
            break;
        case StepSeparateFull:
            m_step = StepMuxFull;
            break;
        case StepMuxFull:
            QFile::remove(tmpFile("novocals.f32"));
            if (!finishVariant("novocals.mkv", NoVocals))
                return;
            m_step = StepSeparateLead;
            break;
        case StepSeparateLead:
            m_step = StepMuxLead;
            break;
        case StepMuxLead:
            QFile::remove(tmpFile("nolead.f32"));
            if (!finishVariant("nolead.mkv", NoLead))
                return;
            m_step = StepDone;
            break;
        case StepDone:
            break;
    }
    runStep();
}

void VocalSeparator::fail(const QString &error) {
    logger()->error("[VocalSeparator] Failed on {}: {}", m_current.path.toStdString(), error.toStdString());
    if (m_proc) {
        QProcess *p = m_proc;
        m_proc = nullptr;
        p->disconnect(this);
        p->kill();
        p->deleteLater();
    }
    emit jobFailed(m_current.path, error);
    m_tmp.reset();
    startNext();
}
