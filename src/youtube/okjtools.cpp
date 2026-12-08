/*
 * Helper tool locations for the YouTube / AI vocal removal add-on.
 *
 * This file is part of OpenKJ and is licensed under the GPL v3 or later.
 */

#include "okjtools.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QSettings>
#include <QStandardPaths>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace OkjTools {

namespace {

QString exeName(const QString &base) {
#ifdef Q_OS_WIN
    return base + ".exe";
#else
    return base;
#endif
}

QSettings &storeImpl() {
    // Same location logic as Settings (ini file in the data dir on Windows/mac)
#ifdef Q_OS_LINUX
    static QSettings s;
#else
    static QSettings s(QStandardPaths::writableLocation(QStandardPaths::DataLocation) + QDir::separator() + "openkj.ini",
                       QSettings::IniFormat);
#endif
    return s;
}

QString firstExisting(const QStringList &candidates) {
    for (const auto &c : candidates) {
        if (!c.isEmpty() && QFileInfo(c).isFile())
            return QDir::toNativeSeparators(c);
    }
    return {};
}

// Copy a bundled tool into the writable per-user tools dir (if newer or missing)
QString userCopyOf(const QString &name) {
    const QString bundled = appToolsDir() + "/" + exeName(name);
    const QString user = userToolsDir() + "/" + exeName(name);
    QFileInfo bi(bundled);
    QFileInfo ui(user);
    if (bi.isFile() && (!ui.isFile() || bi.lastModified() > ui.lastModified())) {
        QDir().mkpath(userToolsDir());
        QFile::remove(user);
        if (QFile::copy(bundled, user)) {
            QFile f(user);
            f.setPermissions(f.permissions() | QFileDevice::ExeOwner | QFileDevice::WriteOwner);
        }
    }
    return firstExisting({user, bundled, QStandardPaths::findExecutable(name)});
}

} // namespace

QString appToolsDir() {
    return QCoreApplication::applicationDirPath() + "/tools";
}

QString userToolsDir() {
    return QStandardPaths::writableLocation(QStandardPaths::DataLocation) + "/tools";
}

QString ytDlp() { return userCopyOf("yt-dlp"); }

QString deno() { return userCopyOf("deno"); }

QString ffmpeg() {
    return firstExisting({appToolsDir() + "/" + exeName("ffmpeg"),
                          QCoreApplication::applicationDirPath() + "/" + exeName("ffmpeg"),
                          QStandardPaths::findExecutable("ffmpeg")});
}

QString vocalSep() {
    return firstExisting({appToolsDir() + "/" + exeName("okj-vocalsep"),
                          QCoreApplication::applicationDirPath() + "/" + exeName("okj-vocalsep"),
                          QStandardPaths::findExecutable("okj-vocalsep")});
}

QString modelsDir() {
    const QStringList candidates{
            qEnvironmentVariable("OKJ_MODELS_DIR"),
            QCoreApplication::applicationDirPath() + "/models",
            QStandardPaths::writableLocation(QStandardPaths::DataLocation) + "/models"};
    for (const auto &c : candidates) {
        if (!c.isEmpty() && QDir(c).exists())
            return c;
    }
    return candidates.at(1);
}

QSettings &settings() { return storeImpl(); }

QString youtubeDir() {
    QString def = QStandardPaths::writableLocation(QStandardPaths::MusicLocation) + "/OpenKJ_YouTube";
    QString dir = storeImpl().value("youtubeDownloadDir", def).toString();
    QDir().mkpath(dir);
    return dir;
}

void setYoutubeDir(const QString &dir) {
    storeImpl().setValue("youtubeDownloadDir", dir);
}

QString vocalCacheDir() {
    QString dir = youtubeDir() + "/AI vocal removal";
    QDir().mkpath(dir);
    return dir;
}

QStringList ytDlpBaseArgs() {
    QStringList args{"--encoding", "utf-8", "--no-warnings", "--ignore-config"};
    const QString d = deno();
    if (!d.isEmpty())
        args << "--js-runtimes" << ("deno:" + d);
    const QString ff = ffmpeg();
    if (!ff.isEmpty())
        args << "--ffmpeg-location" << ff;
    return args;
}

void makeBackground(QProcess &proc, bool lowPriority) {
    auto env = QProcessEnvironment::systemEnvironment();
    env.insert("PYTHONIOENCODING", "utf-8");
    env.insert("PYTHONUTF8", "1");
    proc.setProcessEnvironment(env);
#ifdef Q_OS_WIN
    proc.setCreateProcessArgumentsModifier([lowPriority](QProcess::CreateProcessArguments *a) {
        a->flags |= CREATE_NO_WINDOW;
        if (lowPriority)
            a->flags |= BELOW_NORMAL_PRIORITY_CLASS;
    });
#else
    Q_UNUSED(lowPriority)
#endif
}

bool isVideoFile(const QString &path) {
    static const QStringList exts{"mp4", "mkv", "webm", "avi", "mov", "m4v", "mpg", "mpeg", "wmv", "flv"};
    return exts.contains(QFileInfo(path).suffix().toLower());
}

} // namespace OkjTools
