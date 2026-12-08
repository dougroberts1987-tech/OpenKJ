/*
 * "Add from YouTube" dialog: search YouTube (or paste a link), download the
 * video with yt-dlp, add it to the karaoke database and hand it to the
 * normal "add song to singer" flow. Optionally queues AI vocal removal.
 *
 * This file is part of OpenKJ and is licensed under the GPL v3 or later.
 */

#ifndef DLGYOUTUBE_H
#define DLGYOUTUBE_H

#include <QDialog>
#include <QProcess>
#include "karaokebuilder.h"

class QLineEdit;
class QCheckBox;
class QPushButton;
class QTableWidget;
class QProgressBar;
class QLabel;
class QRadioButton;
class TableModelKaraokeSongs;
class VocalSeparator;

class DlgYouTube : public QDialog {
Q_OBJECT
public:
    DlgYouTube(TableModelKaraokeSongs &songsModel, VocalSeparator &separator, QWidget *parent = nullptr);
    ~DlgYouTube() override;

    void setSearchText(const QString &text);

signals:
    // Emitted when a downloaded song has been added to the karaoke DB
    void songReady(int songId);
    // Emitted when the host chose to auto-create a karaoke video
    void autoCreateRequested(const KaraokeBuilder::Request &req);

private:
    struct Result {
        QString id;
        QString title;
        QString channel;
        int duration{0};
    };

    TableModelKaraokeSongs &m_songs;
    VocalSeparator &m_separator;
    QLineEdit *m_search;
    QRadioButton *m_modeAuto;
    QRadioButton *m_modeAsIs;
    QCheckBox *m_karaokeOnly;
    QPushButton *m_btnSearch;
    QTableWidget *m_table;
    QLineEdit *m_artist;
    QLineEdit *m_title;
    QCheckBox *m_makeAi;
    QPushButton *m_btnPreview;
    QPushButton *m_btnDownload;
    QPushButton *m_btnUpdate;
    QProgressBar *m_progress;
    QLabel *m_status;
    QVector<Result> m_results;
    QProcess *m_proc{nullptr};
    QByteArray m_buf;
    QString m_downloadedPath;
    Result m_downloading;
    bool m_updateChecked{false};

    void search();
    void searchFinished(int exitCode);
    void selectionChanged();
    void download();
    void downloadOutput();
    void downloadFinished(int exitCode);
    void finishSong(const QString &path);
    void updateYtDlp(bool silent);
    void preview();
    void modeChanged();
    bool autoMode() const;
    void setBusy(bool busy);
    QString existingFileFor(const QString &videoId) const;
    static bool looksLikeKaraoke(const QString &title);
    static void splitArtistTitle(const QString &raw, QString &artist, QString &title);
};

#endif // DLGYOUTUBE_H
