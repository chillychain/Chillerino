#pragma once

#include "widgets/DraggablePopup.hpp"

#include <pajlada/signals/signalholder.hpp>

#include <memory>

namespace chatterino {

class Channel;
class ChannelView;
class Split;
struct Message;
using ChannelPtr = std::shared_ptr<Channel>;
using MessagePtr = std::shared_ptr<const Message>;

/// A separate window that follows one channel's activity feed (follows, subs,
/// bits, raids, redemptions...) or its moderator actions
class ChannelEventsPopup final : public DraggablePopup
{
public:
    enum class Kind {
        Activity,
        ModActions,
    };

    /// Opens the window, or brings it to the front if it's already open
    static void showPopup(Kind kind, const ChannelPtr &channel, Split *split);

    /// Bans, timeouts, deletions, chat mode changes and other mod actions
    static bool isModerationMessage(const MessagePtr &message);

private:
    ChannelEventsPopup(Kind kind, ChannelPtr channel, Split *split);

    void setUpActivity();
    void setUpModActions();

    Kind kind_;
    ChannelPtr source_;
    ChannelPtr shown_;
    ChannelView *view_ = nullptr;
    pajlada::Signals::SignalHolder signalHolder_;
};

}  // namespace chatterino
