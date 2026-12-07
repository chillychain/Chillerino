#pragma once

#include "widgets/DraggablePopup.hpp"

#include <pajlada/signals/signalholder.hpp>

#include <memory>

class QLabel;

namespace chatterino {

class Channel;
class ChannelView;
class Split;
struct Message;
using ChannelPtr = std::shared_ptr<Channel>;
using MessagePtr = std::shared_ptr<const Message>;

/// Chillerino: a usercard for a Bilibili chatter. Shows their picture,
/// name, ID and roles in the room, and their messages in this chat.
class BilibiliUserCard final : public DraggablePopup
{
public:
    /// `key` is the chatter's user ID, or "name:" and their name when
    /// Bilibili hides the ID
    static void showFor(const QString &key, const ChannelPtr &channel,
                        Split *split);

private:
    BilibiliUserCard(const QString &key, ChannelPtr channel, Split *split);

    void loadProfile();
    void loadAvatar(const QString &url);
    bool isTheirs(const MessagePtr &message) const;

    QString key_;
    qint64 uid_ = 0;
    QString name_;
    ChannelPtr source_;
    ChannelPtr shown_;
    ChannelView *view_{};
    QLabel *avatar_{};
    QLabel *nameLabel_{};
    QLabel *detailsLabel_{};
    pajlada::Signals::SignalHolder signalHolder_;
};

}  // namespace chatterino
