#pragma once

#include "common/Channel.hpp"

#include <QDialog>
#include <QHash>
#include <QPointer>
#include <QString>
#include <QVector>

class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;

namespace chatterino {

struct CommandContext;

/// Chillerino: a window for searching and browsing a Twitch channel's clips.
/// Opened with /clips or from the chat header's menu.
class ClipBrowser : public QDialog
{
public:
    /// channel is where "Post in chat" sends a clip's link (may be null)
    static void showFor(const QString &login, const QString &userID,
                        ChannelPtr channel, QWidget *parent);

private:
    struct Clip {
        QString id;
        QString url;
        QString title;
        QString creator;
        QString thumbnailUrl;
        QString createdAt;
        int views = 0;
        double duration = 0;
        bool featured = false;
    };

    ClipBrowser(QString login, QString userID, ChannelPtr channel,
                QWidget *parent);

    void reload();
    void loadPage();
    void refreshList();
    void loadThumbnail(int index);
    const Clip *selectedClip() const;

    QString login_;
    QString userID_;
    std::weak_ptr<Channel> channel_;

    QVector<Clip> clips_;
    QHash<QString, QPixmap> thumbnails_;
    QString cursor_;
    int generation_ = 0;
    bool loading_ = false;

    QLineEdit *search_{};
    QComboBox *period_{};
    QComboBox *sort_{};
    QListWidget *list_{};
    QLabel *status_{};
    QPushButton *more_{};
    QPushButton *open_{};
    QPushButton *copy_{};
    QPushButton *post_{};
};

namespace commands {

/// /clips [channel]: opens the clip browser
QString openClipBrowser(const CommandContext &ctx);

}  // namespace commands

}  // namespace chatterino
