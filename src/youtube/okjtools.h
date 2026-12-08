/*
 * Helper tool locations for the YouTube / AI vocal removal add-on.
 *
 * This file is part of OpenKJ and is licensed under the GPL v3 or later.
 */

#ifndef OKJTOOLS_H
#define OKJTOOLS_H

#include <QString>
#include <QStringList>
#include <QProcess>
#include <QSettings>

namespace OkjTools {

// Directory bundled with the program (read only on Windows: Program Files)
QString appToolsDir();
// Per-user writable tools directory (yt-dlp and deno live here so yt-dlp can self-update)
QString userToolsDir();

QString ytDlp();
QString deno();
QString ffmpeg();
QString vocalSep();
QString modelsDir();

QString youtubeDir();
void setYoutubeDir(const QString &dir);
QString vocalCacheDir();

// Common yt-dlp arguments (js runtime, ffmpeg location, utf-8 output)
QStringList ytDlpBaseArgs();

// Make a QProcess run quietly in the background (no console window, lower CPU priority)
void makeBackground(QProcess &proc, bool lowPriority);

bool isVideoFile(const QString &path);

// The same settings store OpenKJ uses
QSettings &settings();

} // namespace OkjTools

#endif // OKJTOOLS_H
