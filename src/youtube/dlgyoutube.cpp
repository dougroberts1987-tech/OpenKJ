/*
 * "Add from YouTube" dialog.
 *
 * This file is part of OpenKJ and is licensed under the GPL v3 or later.
 */

#include "dlgyoutube.h"
#include "okjtools.h"
#include "vocalseparator.h"
#include "src/models/tablemodelkaraokesongs.h"

#include <QCheckBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QRadioButton>
#include <QButtonGroup>
#include <QRegularExpression>
#include <QSettings>
#include <QStandardPaths>
#include <QTableWidget>
#include <QUrl>
#include <QVBoxLayout>
#include <spdlog/spdlog.h>

namespace {

QString fmtDuration(int secs) {
    if (secs <= 0)
        return QStringLiteral("?");
    return QString("%1:%2").arg(secs / 60).arg(secs % 60, 2, 10, QChar('0'));
}

QSettings &store() { return OkjTools::settings(); }

std::shared_ptr<spdlog::logger> logger() {
    auto l = spdlog::get("logger");
    if (!l) l = spdlog::default_logger();
    return l;
}

const char *kVideoFormat =
        "bv*[height<=480][vcodec^=avc1]+ba[ext=m4a]/bv*[height<=480]+ba/b[height<=480]/b";

} // namespace

DlgYouTube::DlgYouTube(TableModelKaraokeSongs &songsModel, VocalSeparator &separator, QWidget *parent)
        : QDialog(parent), m_songs(songsModel), m_separator(separator) {
    setWindowTitle(tr("Auto-Create New Song"));
    resize(820, 560);

    auto *layout = new QVBoxLayout(this);

    m_modeAuto = new QRadioButton(tr("Make a karaoke video from the song (lyrics added and synced automatically)"), this);
    m_modeAsIs = new QRadioButton(tr("Use a karaoke video from YouTube as it is"), this);
    auto *modeGroup = new QButtonGroup(this);
    modeGroup->addButton(m_modeAuto);
    modeGroup->addButton(m_modeAsIs);
    (store().value("autoCreateMode", true).toBool() ? m_modeAuto : m_modeAsIs)->setChecked(true);
    layout->addWidget(m_modeAuto);
    layout->addWidget(m_modeAsIs);

    auto *searchRow = new QHBoxLayout();
    m_search = new QLineEdit(this);
    m_search->setPlaceholderText(tr("Artist and song title, or paste a YouTube link"));
    m_search->setClearButtonEnabled(true);
    m_karaokeOnly = new QCheckBox(tr("Karaoke versions"), this);
    m_karaokeOnly->setToolTip(tr("Adds \"karaoke\" to the search so instrumental karaoke videos are found first"));
    m_karaokeOnly->setChecked(store().value("youtubeKaraokeOnly", true).toBool());
    m_btnSearch = new QPushButton(tr("Search YouTube"), this);
    m_btnSearch->setDefault(true);
    searchRow->addWidget(m_search, 1);
    searchRow->addWidget(m_karaokeOnly);
    searchRow->addWidget(m_btnSearch);
    layout->addLayout(searchRow);

    m_table = new QTableWidget(0, 3, this);
    m_table->setHorizontalHeaderLabels({tr("Video title"), tr("Channel"), tr("Length")});
    m_table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_table->verticalHeader()->setVisible(false);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(m_table, 1);

    auto *form = new QFormLayout();
    m_artist = new QLineEdit(this);
    m_title = new QLineEdit(this);
    form->addRow(tr("Artist:"), m_artist);
    form->addRow(tr("Title:"), m_title);
    layout->addLayout(form);

    m_makeAi = new QCheckBox(tr("Make AI vocal-removed versions in the background (\"No vocals\" and \"No lead vocal\")"), this);
    m_makeAi->setToolTip(tr("Use this when the video still has the singer's voice. Takes about 1-4 minutes per song;\n"
                            "pick the version with the Vocals selector next to the Key control while it plays."));
    layout->addWidget(m_makeAi);

    auto *folderRow = new QHBoxLayout();
    auto *folderLabel = new QLabel(this);
    folderLabel->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto updateFolderLabel = [folderLabel]() {
        folderLabel->setText(tr("Saved to: %1").arg(QDir::toNativeSeparators(OkjTools::youtubeDir())));
    };
    updateFolderLabel();
    auto *btnFolder = new QPushButton(tr("Change folder…"), this);
    connect(btnFolder, &QPushButton::clicked, this, [this, updateFolderLabel]() {
        QString dir = QFileDialog::getExistingDirectory(this, tr("Folder for YouTube songs"), OkjTools::youtubeDir());
        if (!dir.isEmpty()) {
            OkjTools::setYoutubeDir(dir);
            updateFolderLabel();
        }
    });
    folderRow->addWidget(folderLabel, 1);
    folderRow->addWidget(btnFolder);
    layout->addLayout(folderRow);

    m_progress = new QProgressBar(this);
    m_progress->setRange(0, 100);
    m_progress->setVisible(false);
    layout->addWidget(m_progress);
    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    layout->addWidget(m_status);

    auto *buttons = new QHBoxLayout();
    m_btnUpdate = new QPushButton(tr("Update YouTube downloader"), this);
    m_btnUpdate->setToolTip(tr("YouTube changes often. If searches or downloads stop working, click this."));
    m_btnPreview = new QPushButton(tr("Watch on YouTube"), this);
    m_btnDownload = new QPushButton(tr("Download and add to singer…"), this);
    auto *btnClose = new QPushButton(tr("Close"), this);
    buttons->addWidget(m_btnUpdate);
    buttons->addStretch(1);
    buttons->addWidget(m_btnPreview);
    buttons->addWidget(m_btnDownload);
    buttons->addWidget(btnClose);
    layout->addLayout(buttons);

    connect(m_btnSearch, &QPushButton::clicked, this, &DlgYouTube::search);
    connect(m_search, &QLineEdit::returnPressed, this, &DlgYouTube::search);
    connect(m_table, &QTableWidget::itemSelectionChanged, this, &DlgYouTube::selectionChanged);
    connect(m_table, &QTableWidget::cellDoubleClicked, this, [this]() { download(); });
    connect(m_btnDownload, &QPushButton::clicked, this, &DlgYouTube::download);
    connect(m_btnPreview, &QPushButton::clicked, this, &DlgYouTube::preview);
    connect(m_btnUpdate, &QPushButton::clicked, this, [this]() { updateYtDlp(false); });
    connect(btnClose, &QPushButton::clicked, this, &QDialog::close);
    connect(m_karaokeOnly, &QCheckBox::toggled, this, [](bool on) { store().setValue("youtubeKaraokeOnly", on); });
    connect(m_modeAuto, &QRadioButton::toggled, this, &DlgYouTube::modeChanged);
    modeChanged();

    selectionChanged();

    if (OkjTools::ytDlp().isEmpty()) {
        m_status->setText(tr("The YouTube downloader (yt-dlp) was not found. Please reinstall this version of OpenKJ."));
        m_btnSearch->setEnabled(false);
        m_btnUpdate->setEnabled(false);
    } else {
        // Keep yt-dlp current: YouTube breaks old versions regularly. Check at most once a day.
        QDateTime last = store().value("youtubeLastUpdateCheck").toDateTime();
        if (!last.isValid() || last.secsTo(QDateTime::currentDateTime()) > 24 * 3600)
            updateYtDlp(true);
    }
}

DlgYouTube::~DlgYouTube() {
    if (m_proc) {
        m_proc->disconnect(this);
        m_proc->kill();
        m_proc->waitForFinished(2000);
    }
}

void DlgYouTube::setSearchText(const QString &text) {
    m_search->setText(text);
    m_search->setFocus();
    m_search->selectAll();
}

void DlgYouTube::setBusy(bool busy) {
    m_btnSearch->setEnabled(!busy);
    m_btnUpdate->setEnabled(!busy);
    m_search->setEnabled(!busy);
    m_table->setEnabled(!busy);
    if (busy) {
        m_btnDownload->setEnabled(false);
        m_btnPreview->setEnabled(false);
    } else {
        selectionChanged();
    }
}

void DlgYouTube::updateYtDlp(bool silent) {
    if (m_proc)
        return;
    const QString exe = OkjTools::ytDlp();
    if (exe.isEmpty())
        return;
    setBusy(true);
    m_status->setText(tr("Checking for YouTube downloader updates…"));
    m_proc = new QProcess(this);
    OkjTools::makeBackground(*m_proc, false);
    m_proc->setProcessChannelMode(QProcess::MergedChannels);
    connect(m_proc, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this, silent](int code, QProcess::ExitStatus) {
                QString out = QString::fromUtf8(m_proc->readAll()).trimmed();
                m_proc->deleteLater();
                m_proc = nullptr;
                setBusy(false);
                store().setValue("youtubeLastUpdateCheck", QDateTime::currentDateTime());
                logger()->info("[YouTube] yt-dlp -U exit {}: {}", code, out.toStdString());
                QString last = out.section('\n', -1).trimmed();
                if (code == 0) {
                    m_status->setText(silent ? QString() : last);
                } else {
                    m_status->setText(silent ? QString() : tr("Update failed: %1").arg(last));
                }
            });
    connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart)
            return;
        m_proc->deleteLater();
        m_proc = nullptr;
        setBusy(false);
        m_status->setText(tr("Could not start the YouTube downloader."));
    });
    m_proc->start(exe, {"-U"});
}

void DlgYouTube::search() {
    if (m_proc)
        return;
    QString q = m_search->text().trimmed();
    if (q.isEmpty())
        return;
    QStringList args = OkjTools::ytDlpBaseArgs();
    if (q.startsWith("http://", Qt::CaseInsensitive) || q.startsWith("https://", Qt::CaseInsensitive) ||
        q.startsWith("www.", Qt::CaseInsensitive) || q.startsWith("youtu", Qt::CaseInsensitive)) {
        args << "-J" << "--no-playlist" << "--skip-download" << q;
    } else {
        if (autoMode()) {
            if (!q.contains("audio", Qt::CaseInsensitive) && !q.contains("lyric", Qt::CaseInsensitive))
                q += " audio";
        } else if (m_karaokeOnly->isChecked() && !q.contains("karaoke", Qt::CaseInsensitive)) {
            q += " karaoke";
        }
        args << "-J" << "--flat-playlist" << ("ytsearch20:" + q);
    }
    m_results.clear();
    m_table->setRowCount(0);
    setBusy(true);
    m_status->setText(tr("Searching YouTube…"));
    m_buf.clear();
    m_proc = new QProcess(this);
    OkjTools::makeBackground(*m_proc, false);
    connect(m_proc, &QProcess::readyReadStandardOutput, this, [this]() { m_buf += m_proc->readAllStandardOutput(); });
    connect(m_proc, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus) { searchFinished(code); });
    connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart)
            return;
        m_proc->deleteLater();
        m_proc = nullptr;
        setBusy(false);
        m_status->setText(tr("Could not start the YouTube downloader."));
    });
    m_proc->start(OkjTools::ytDlp(), args);
}

void DlgYouTube::searchFinished(int exitCode) {
    m_buf += m_proc->readAllStandardOutput();
    QString err = QString::fromUtf8(m_proc->readAllStandardError()).trimmed();
    m_proc->deleteLater();
    m_proc = nullptr;
    setBusy(false);

    QJsonParseError perr{};
    auto doc = QJsonDocument::fromJson(m_buf, &perr);
    if (exitCode != 0 || doc.isNull()) {
        logger()->error("[YouTube] search failed ({}): {}", exitCode, err.toStdString());
        QString detail = err.section('\n', -1);
        m_status->setText(tr("Search failed. Check your internet connection, or click \"Update YouTube downloader\".") +
                          "\n" + (detail.size() > 160 ? detail.left(160) + "…" : detail));
        m_status->setToolTip(err);
        return;
    }
    QJsonObject root = doc.object();
    QJsonArray entries;
    if (root.contains("entries"))
        entries = root.value("entries").toArray();
    else
        entries.append(root);

    for (const auto &v : entries) {
        auto o = v.toObject();
        Result r;
        r.id = o.value("id").toString();
        r.title = o.value("title").toString();
        r.channel = o.value("channel").toString();
        if (r.channel.isEmpty())
            r.channel = o.value("uploader").toString();
        r.duration = static_cast<int>(o.value("duration").toDouble());
        if (r.id.isEmpty() || r.title.isEmpty())
            continue;
        if (o.value("live_status").toString() == "is_live")
            continue;
        m_results.append(r);
    }
    m_table->setRowCount(m_results.size());
    for (int i = 0; i < m_results.size(); ++i) {
        const auto &r = m_results.at(i);
        auto *t = new QTableWidgetItem(r.title);
        t->setToolTip(r.title);
        m_table->setItem(i, 0, t);
        m_table->setItem(i, 1, new QTableWidgetItem(r.channel));
        auto *d = new QTableWidgetItem(fmtDuration(r.duration));
        d->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);
        m_table->setItem(i, 2, d);
    }
    if (m_results.isEmpty()) {
        m_status->setText(tr("No results. Try different words, or untick \"Karaoke versions\" to find the original song."));
    } else {
        m_status->setText(autoMode()
                ? tr("Pick the original song (\"Official Audio\" uploads work best), check Artist and Title, then click Auto-Create.")
                : tr("Pick a video. Karaoke versions without the singer's voice work best. "
                     "If you can only find the original song, tick the AI vocal removal box."));
        m_table->selectRow(0);
    }
}

bool DlgYouTube::looksLikeKaraoke(const QString &title) {
    static const QRegularExpression re(
            "karaoke|instrumental|off[ -]?vocal|backing track|no vocals?|minus one|sing ?along version",
            QRegularExpression::CaseInsensitiveOption);
    return re.match(title).hasMatch();
}

void DlgYouTube::splitArtistTitle(const QString &raw, QString &artist, QString &title) {
    QString s = raw;
    // Drop bracketed noise like (Karaoke Version), [Official Video], 【カラオケ】
    static const QRegularExpression brackets(R"(\s*[\(\[【][^\)\]】]*[\)\]】])");
    s.replace(brackets, "");
    // Drop trailing "| Channel stuff"
    int bar = s.indexOf('|');
    if (bar > 0)
        s = s.left(bar);
    static const QRegularExpression noise(
            R"(\b(karaoke( version)?|instrumental|with lyrics|lyrics?|official( music)? video|hd|4k|sing king)\b)",
            QRegularExpression::CaseInsensitiveOption);
    s.replace(noise, "");
    s = s.simplified();
    static const QRegularExpression sep(R"(\s+[-–—~]\s+|\s*[-–—]\s+|\s+[-–—]\s*)");
    auto m = sep.match(s);
    if (m.hasMatch()) {
        artist = s.left(m.capturedStart()).trimmed();
        title = s.mid(m.capturedEnd()).trimmed();
    } else {
        artist.clear();
        title = s;
    }
    static const QRegularExpression edge(R"(^[\s\-–—:"'“”]+|[\s\-–—:"'“”]+$)");
    artist.replace(edge, "");
    title.replace(edge, "");
}

void DlgYouTube::selectionChanged() {
    int row = m_table->currentRow();
    bool has = !m_proc && row >= 0 && row < m_results.size() && !m_table->selectedItems().isEmpty();
    m_btnDownload->setEnabled(has);
    m_btnPreview->setEnabled(has);
    if (!has)
        return;
    const auto &r = m_results.at(row);
    QString artist, title;
    splitArtistTitle(r.title, artist, title);
    m_artist->setText(artist);
    m_title->setText(title);
    bool karaoke = looksLikeKaraoke(r.title);
    QString missing = VocalSeparator::missingComponents();
    m_makeAi->setEnabled(missing.isEmpty() && !autoMode());
    m_makeAi->setChecked(missing.isEmpty() && !karaoke && !autoMode());
    if (!missing.isEmpty())
        m_makeAi->setToolTip(tr("AI vocal removal is not installed (%1)").arg(missing));
}

void DlgYouTube::preview() {
    int row = m_table->currentRow();
    if (row < 0 || row >= m_results.size())
        return;
    QDesktopServices::openUrl(QUrl("https://www.youtube.com/watch?v=" + m_results.at(row).id));
}

QString DlgYouTube::existingFileFor(const QString &videoId) const {
    QDir dir(OkjTools::youtubeDir());
    const QString tag = "[" + videoId + "]";
    for (const auto &f : dir.entryInfoList(QDir::Files)) {
        const QString name = f.fileName();
        if (name.contains(tag) && !name.endsWith(".part") && !name.endsWith(".ytdl") &&
            OkjTools::isVideoFile(name) && f.size() > 0)
            return f.absoluteFilePath();
    }
    return {};
}

void DlgYouTube::download() {
    if (m_proc)
        return;
    int row = m_table->currentRow();
    if (row < 0 || row >= m_results.size())
        return;
    if (m_title->text().trimmed().isEmpty()) {
        QMessageBox::information(this, tr("Song title needed"), tr("Please enter a title for the song."));
        m_title->setFocus();
        return;
    }
    m_downloading = m_results.at(row);
    if (autoMode()) {
        QString missing = KaraokeBuilder::missingComponents();
        if (!missing.isEmpty()) {
            QMessageBox::warning(this, tr("Auto-Create"), tr("Auto-Create is not fully installed: %1").arg(missing));
            return;
        }
        KaraokeBuilder::Request req;
        req.videoId = m_downloading.id;
        req.artist = m_artist->text().trimmed();
        req.title = m_title->text().trimmed();
        req.duration = m_downloading.duration;
        emit autoCreateRequested(req);
        m_status->setText(tr("Creating \"%1\" in the background (usually 2-5 minutes; progress is in the status bar). "
                             "When it's ready it appears in your song list and asks which singer to add it to.")
                                  .arg(req.title));
        return;
    }
    QString existing = existingFileFor(m_downloading.id);
    if (!existing.isEmpty()) {
        finishSong(existing);
        return;
    }

    QStringList args = OkjTools::ytDlpBaseArgs();
    args << "--no-playlist" << "--newline" << "--progress" << "--windows-filenames"
         << "-f" << kVideoFormat
         << "--merge-output-format" << "mp4"
         << "-o" << (OkjTools::youtubeDir() + "/%(title).80B [%(id)s].%(ext)s")
         << "--print" << "after_move:OKJFILE:%(filepath)s"
         << ("https://www.youtube.com/watch?v=" + m_downloading.id);

    m_downloadedPath.clear();
    m_buf.clear();
    setBusy(true);
    m_progress->setValue(0);
    m_progress->setVisible(true);
    m_status->setText(tr("Downloading \"%1\"…").arg(m_downloading.title));
    m_proc = new QProcess(this);
    OkjTools::makeBackground(*m_proc, false);
    m_proc->setProcessChannelMode(QProcess::MergedChannels);
    connect(m_proc, &QProcess::readyRead, this, &DlgYouTube::downloadOutput);
    connect(m_proc, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus) { downloadFinished(code); });
    connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart)
            return;
        m_proc->deleteLater();
        m_proc = nullptr;
        m_progress->setVisible(false);
        setBusy(false);
        m_status->setText(tr("Could not start the YouTube downloader."));
    });
    logger()->info("[YouTube] Downloading {}", m_downloading.id.toStdString());
    m_proc->start(OkjTools::ytDlp(), args);
}

void DlgYouTube::downloadOutput() {
    m_buf += m_proc->readAll();
    static const QRegularExpression pct(R"(\[download\]\s+([\d.]+)%)");
    int idx;
    while ((idx = m_buf.indexOf('\n')) >= 0) {
        QString line = QString::fromUtf8(m_buf.left(idx)).trimmed();
        m_buf.remove(0, idx + 1);
        if (line.startsWith("OKJFILE:")) {
            m_downloadedPath = line.mid(8).trimmed();
            continue;
        }
        auto m = pct.match(line);
        if (m.hasMatch()) {
            m_progress->setValue(static_cast<int>(m.captured(1).toDouble()));
        } else if (line.startsWith("[Merger]")) {
            m_status->setText(tr("Finishing up…"));
        } else if (line.startsWith("ERROR")) {
            m_status->setText(line.size() > 200 ? line.left(200) + "…" : line);
            m_status->setToolTip(line);
            logger()->error("[YouTube] {}", line.toStdString());
        }
    }
}

void DlgYouTube::downloadFinished(int exitCode) {
    m_buf += m_proc->readAll();
    m_buf += '\n';
    downloadOutput();
    m_proc->deleteLater();
    m_proc = nullptr;
    m_progress->setVisible(false);
    setBusy(false);
    if (m_downloadedPath.isEmpty())
        m_downloadedPath = existingFileFor(m_downloading.id);
    if (exitCode != 0 || m_downloadedPath.isEmpty() || !QFileInfo::exists(m_downloadedPath)) {
        QString msg = m_status->text();
        m_status->setText(tr("Download failed. Try another video, or click \"Update YouTube downloader\" and try again.\n%1")
                                  .arg(msg.startsWith("ERROR") ? msg : QString()));
        return;
    }
    finishSong(m_downloadedPath);
}

void DlgYouTube::finishSong(const QString &path) {
    const QString artist = m_artist->text().trimmed();
    const QString title = m_title->text().trimmed();
    int songId = m_songs.getIdForPath(path);
    if (songId < 0) {
        QFileInfo fi(path);
        KaraokeSong song;
        song.id = -1;
        song.artist = artist;
        song.artistL = artist.toLower();
        song.title = title;
        song.titleL = title.toLower();
        song.songid = "YouTube";
        song.songidL = "youtube";
        song.duration = m_downloading.duration * 1000;
        song.filename = fi.fileName();
        song.path = path;
        song.searchString = (fi.completeBaseName() + " " + artist + " " + title + " YouTube").toLower();
        song.plays = 0;
        songId = m_songs.addSong(song);
    }
    if (songId < 0) {
        m_status->setText(tr("The video was downloaded but could not be added to the song database:\n%1").arg(path));
        return;
    }
    QString aiNote;
    if (m_makeAi->isChecked() && m_makeAi->isEnabled()) {
        m_separator.enqueue(path, artist.isEmpty() ? title : artist + " - " + title);
        aiNote = tr(" AI vocal removal is running in the background (see the status bar).");
    }
    m_status->setText(tr("Added \"%1\" to your song list.%2").arg(title, aiNote));
    emit songReady(songId);
}

bool DlgYouTube::autoMode() const {
    return m_modeAuto->isChecked();
}

void DlgYouTube::modeChanged() {
    const bool a = autoMode();
    store().setValue("autoCreateMode", a);
    m_karaokeOnly->setVisible(!a);
    m_makeAi->setVisible(!a);
    m_btnDownload->setText(a ? tr("Auto-Create") : tr("Download and add to singer…"));
    m_search->setPlaceholderText(a ? tr("Artist and song title (the original song), or paste a YouTube link")
                                   : tr("Artist and song title, or paste a YouTube link"));
    selectionChanged();
}
