#pragma once

#include "widgets/DraggablePopup.hpp"

#include <pajlada/signals/signalholder.hpp>
#include <QSet>
#include <QString>
#include <QTimer>

#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

class QToolButton;

namespace chatterino {

class Channel;
class ChannelView;
class Split;
struct Message;
using ChannelPtr = std::shared_ptr<Channel>;
using MessagePtr = std::shared_ptr<const Message>;

namespace activityfeed {
class Feed;
}  // namespace activityfeed

/// Chillerino: Twitch-style activity and mod actions windows. Every event is
/// shown as a card with its category, and categories can be filtered like
/// in Twitch's activity feed and mod actions widgets.
class ChannelEventsPopup final : public DraggablePopup
{
public:
    enum class Kind {
        Activity,
        ModActions,
    };

    /// Opens the window, or brings it to the front if it's already open
    static void showPopup(Kind kind, const ChannelPtr &channel, Split *split);

    /// Twitch, YouTube, Kick and TikTok channels
    static bool supportsChannel(const ChannelPtr &channel);

    /// Bans, timeouts, deletions, chat mode changes and other mod actions
    static bool isModerationMessage(const MessagePtr &message);

private:
    ChannelEventsPopup(Kind kind, ChannelPtr channel, Split *split);

    void setUpHeader(class QVBoxLayout *layout);
    void setUpActivity();
    void setUpModActions();

    void addEvent(const MessagePtr &message, const QString &category);
    void replaceEvent(const MessagePtr &previous,
                      const MessagePtr &replacement);
    void refilter();
    bool isHidden(const QString &category) const;
    void setHidden(const QString &category, bool hidden);
    void updateFilterButton();
    void addEmptyNotice();
    void pollFollowers();

    QSet<QString> seenFollowers_;
    QTimer *followTimer_ = nullptr;
    bool followersLoaded_ = false;
    bool followErrorShown_ = false;

    Kind kind_;
    ChannelPtr source_;
    ChannelPtr shown_;
    std::shared_ptr<activityfeed::Feed> feed_;
    ChannelView *view_ = nullptr;
    QToolButton *filterButton_ = nullptr;

    struct Event {
        MessagePtr message;
        QString category;
        MessagePtr card;
    };
    std::vector<Event> events_;
    bool emptyNoticeShown_ = false;

    pajlada::Signals::SignalHolder signalHolder_;
};

}  // namespace chatterino
