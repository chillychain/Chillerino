#pragma once

#include <QWidget>

#include <memory>

class QLabel;
class QTimer;
class QVBoxLayout;

namespace chatterino {

class Channel;

/// Chillerino: pending channel reward redemptions on Kick, for the streamer.
/// Kick's API only shows the logged-in streamer's own rewards
class KickRewardQueuePanel : public QWidget
{
public:
    KickRewardQueuePanel(std::weak_ptr<Channel> channel,
                         QWidget *parent = nullptr);

protected:
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    void refresh();
    void manage(bool accept, const QStringList &ids);
    void setStatus(const QString &text);

    std::weak_ptr<Channel> channel_;
    QVBoxLayout *list_{};
    QLabel *status_{};
    QTimer *timer_{};
    QStringList shownIDs_;
    /// Bumped on every refresh, so late answers are dropped
    int generation_ = 0;
};

}  // namespace chatterino
