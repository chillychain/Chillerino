#pragma once

#include "messages/Image.hpp"
#include "providers/moltorino/MoltorinoAuth.hpp"
#include "providers/twitch/api/TwitchGifs.hpp"
#include "widgets/BaseWidget.hpp"
#include "widgets/DraggablePopup.hpp"

#include <pajlada/signals/scoped-connection.hpp>
#include <QHash>
#include <QSet>

#include <functional>

class QLabel;
class QLineEdit;
class QListWidget;
class QPushButton;
class QTabBar;

namespace chatterino {

class TwitchChannel;
class GifGridDelegate;

/// GIF search, favorites and sending for one Twitch channel. Shown in its own
/// window (GifPickerDialog) and as the GIFs tab of the emote menu.
class GifPicker : public BaseWidget
{
public:
    explicit GifPicker(TwitchChannel *channel, QWidget *parent);
    ~GifPicker() override;

    /// Called after a GIF was sent
    std::function<void()> onSent;

    TwitchChannel *channel() const
    {
        return this->channel_.get();
    }
    void focusSearch();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void scaleChangedEvent(float scale) override;
    void themeChangedEvent() override;

private:
    friend class GifGridDelegate;
    void refreshAccount();
    void resetSearch();
    void loadPage();
    void selectGif();
    void toggleFavorite();
    void sendGif();
    void refreshSend();
    void setStatus(const QString &text);
    void updateViewport();
    void updateHover(int row);
    void retryThumbnail(int row);
    void releaseImages();
    void updateCaption();
    std::shared_ptr<TwitchChannel> channel_;
    MoltorinoAuthToken auth_;
    twitchgifs::Config config_;
    QVector<twitchgifs::Gif> gifs_;
    QString searchTerm_;
    QString sendError_;
    int generation_ = 0;
    int accountGeneration_ = 0;
    int nextOffset_ = 0;
    bool loading_ = false;
    bool configLoading_ = false;
    std::stop_source searchCancellation_;
    QTimer debounce_;
    QTimer cooldownTimer_;
    QTimer viewportUpdate_;
    /// Chillerino: repaints while visible thumbnails are still downloading,
    /// so they appear without having to hover or search again
    QTimer thumbnailRepaint_;
    int thumbnailRepaintTicks_ = 0;
    QHash<int, ImagePtr> thumbnails_;
    QSet<int> retriedThumbnails_;
    ImagePtr hoverImage_;
    int hoveredRow_ = -1;
    QVector<int> rowTops_;
    int layoutWidth_ = -1;
    int layoutCount_ = -1;
    int columns_ = 1;
    QLineEdit *search_{};
    QTabBar *tabs_{};
    QListWidget *grid_{};
    GifGridDelegate *delegate_{};
    QLabel *status_{};
    QLabel *caption_{};
    QPushButton *retry_{};
    QPushButton *favorite_{};
    QPushButton *send_{};
    std::vector<pajlada::Signals::ScopedConnection> connections_;
};

class GifPickerDialog : public DraggablePopup
{
public:
    static void showDialog(TwitchChannel *channel, QWidget *parent = nullptr);

protected:
    void scaleChangedEvent(float scale) override;

private:
    explicit GifPickerDialog(TwitchChannel *channel, QWidget *parent);

    GifPicker *picker_{};
};

}  // namespace chatterino
