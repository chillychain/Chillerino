#include "widgets/dialogs/ChannelEventsPopup.hpp"

#include "common/Channel.hpp"
#include "messages/Message.hpp"
#include "messages/MessageFlag.hpp"
#include "providers/twitch/ActivityChannel.hpp"
#include "singletons/Settings.hpp"
#include "util/Helpers.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/splits/Split.hpp"

#include <QCursor>
#include <QPointer>
#include <QVBoxLayout>

#include <algorithm>
#include <optional>
#include <vector>

namespace chatterino {

namespace {

using namespace Qt::Literals::StringLiterals;

const QSize DEFAULT_POPUP_SIZE{380, 520};

struct PopupKey {
    ChannelEventsPopup::Kind kind;
    const Channel *channel;
};

std::vector<std::pair<QPointer<ChannelEventsPopup>, PopupKey>> &popupKeys()
{
    static std::vector<std::pair<QPointer<ChannelEventsPopup>, PopupKey>> keys;
    return keys;
}

/// Which activity feed event an earlier chat message was, if any. Used to
/// fill a newly opened activity window with what already happened in chat.
std::optional<activityfeed::EventType> earlierEventType(const Message &message)
{
    using activityfeed::EventType;
    const auto &flags = message.flags;
    if (flags.hasAny(MessageFlag::ConnectionNotice, MessageFlag::Debug,
                     MessageFlag::ModerationAction, MessageFlag::Timeout))
    {
        return std::nullopt;
    }
    if (flags.has(MessageFlag::CheerMessage))
    {
        return EventType::Paid;
    }
    if (flags.hasAny(MessageFlag::RedeemedHighlight,
                     MessageFlag::RedeemedChannelPointReward))
    {
        return EventType::Redemption;
    }
    if (flags.has(MessageFlag::WatchStreak))
    {
        return EventType::Milestone;
    }
    if (flags.has(MessageFlag::Subscription))
    {
        if (message.messageText.contains(u"gift"_s, Qt::CaseInsensitive))
        {
            return EventType::GiftSub;
        }
        return EventType::Sub;
    }
    if (flags.has(MessageFlag::System) &&
        message.messageText.contains(u"raiders from"_s, Qt::CaseInsensitive))
    {
        return EventType::Raid;
    }
    return std::nullopt;
}

}  // namespace

bool ChannelEventsPopup::isModerationMessage(const MessagePtr &message)
{
    if (!message)
    {
        return false;
    }
    const auto &flags = message->flags;
    return flags.has(MessageFlag::ModerationAction) ||
           flags.has(MessageFlag::Timeout) ||
           flags.has(MessageFlag::Untimeout) ||
           flags.has(MessageFlag::ClearChat);
}

void ChannelEventsPopup::showPopup(Kind kind, const ChannelPtr &channel,
                                   Split *split)
{
    if (!channel || channel->isEmpty())
    {
        return;
    }

    auto &keys = popupKeys();
    std::erase_if(keys, [](const auto &entry) {
        return entry.first.isNull();
    });
    for (const auto &[popup, key] : keys)
    {
        if (key.kind == kind && key.channel == channel.get())
        {
            popup->show();
            popup->raise();
            popup->activateWindow();
            return;
        }
    }

    auto *popup = new ChannelEventsPopup(kind, channel, split);
    keys.emplace_back(popup, PopupKey{kind, channel.get()});

    QPoint center = QCursor::pos();
    if (split != nullptr && split->window() != nullptr)
    {
        center = split->window()->geometry().center();
    }
    popup->show();
    const auto size = popup->size();
    popup->showAndMoveTo(center - QPoint(size.width() / 2, size.height() / 2),
                         widgets::BoundsChecking::DesiredPosition);
    popup->raise();
    popup->activateWindow();
}

ChannelEventsPopup::ChannelEventsPopup(Kind kind, ChannelPtr channel,
                                       Split *split)
    : DraggablePopup(false, split)
    , kind_(kind)
    , source_(std::move(channel))
{
    this->setAttribute(Qt::WA_DeleteOnClose);
    const auto name = this->source_->getLocalizedName().isEmpty()
                          ? this->source_->getName()
                          : this->source_->getLocalizedName();
    this->setWindowTitle(
        (kind == Kind::Activity ? u"Activity - "_s : u"Mod actions - "_s) +
        name);
    this->enableResize(kind == Kind::Activity
                           ? getSettings()->activityPopupSize
                           : getSettings()->modActionsPopupSize,
                       DEFAULT_POPUP_SIZE);

    auto *container = this->getLayoutContainer();
    auto *layout = new QVBoxLayout(container);
    layout->setContentsMargins(1, 1, 1, 1);
    layout->setSpacing(0);

    this->view_ = new ChannelView(
        this, split, ChannelView::Context::None,
        sanitizeScrollbackLimit(
            getSettings()->scrollbackSplitLimit.getValue()));
    this->view_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    layout->addWidget(this->view_);

    if (kind == Kind::Activity)
    {
        this->setUpActivity();
    }
    else
    {
        this->setUpModActions();
    }

    if (this->shown_)
    {
        this->view_->setSourceChannel(this->source_);
        this->view_->setChannel(this->shown_);
    }
}

void ChannelEventsPopup::setUpActivity()
{
    const auto spec = activityfeed::Feed::sourceSpec(this->source_);
    if (!spec)
    {
        return;
    }
    // Start from the activity feed settings (which alerts, minimum amounts,
    // hidden users), but only follow this channel
    auto feed = activityfeed::Feed::restore({});
    auto config = feed->config();
    config.allOpen = false;
    config.openChatFilter = {};
    config.channels = {*spec};
    feed->setConfig(std::move(config));

    // Bring in what already happened in chat (including the recent history
    // loaded when the channel opened), so the window doesn't start empty
    bool addedEarlier = false;
    for (const auto &message : this->source_->getMessageSnapshot())
    {
        const auto type = earlierEventType(*message);
        if (!type || !feed->config().accepts(*type, message->platform,
                                             message->loginName, -1))
        {
            continue;
        }
        if (!addedEarlier)
        {
            feed->addSystemMessage(u"Earlier in chat:"_s);
            addedEarlier = true;
        }
        feed->appendEvent(*this->source_, message, *type, -1,
                          MessageContext::Repost);
    }

    feed->addSystemMessage(
        addedEarlier
            ? u"New subs, gifted subs, bits, raids, redemptions and watch "
              "streaks will show up below as they happen."_s
            : u"Subs, gifted subs, bits, raids, redemptions and watch streaks "
              "in this channel will show up here as they happen. Which "
              "events show (and follows) can be changed in the activity feed "
              "settings."_s);
    this->shown_ = feed;
}

void ChannelEventsPopup::setUpModActions()
{
    auto mirror = std::make_shared<Channel>(this->source_->getName(),
                                            Channel::Type::None);
    for (const auto &message : this->source_->getMessageSnapshot())
    {
        if (isModerationMessage(message))
        {
            mirror->addMessage(message, MessageContext::Repost);
        }
    }

    const std::weak_ptr<Channel> weakMirror = mirror;
    this->signalHolder_.managedConnect(
        this->source_->messageAppended,
        [weakMirror](MessagePtr &message, std::optional<MessageFlags>) {
            if (!isModerationMessage(message))
            {
                return;
            }
            if (auto shared = weakMirror.lock())
            {
                shared->addMessage(message, MessageContext::Repost);
            }
        });
    this->signalHolder_.managedConnect(
        this->source_->messageReplaced,
        [weakMirror](size_t, const MessagePtr &previous,
                     const MessagePtr &replacement) {
            if (!isModerationMessage(previous) &&
                !isModerationMessage(replacement))
            {
                return;
            }
            if (auto shared = weakMirror.lock())
            {
                if (isModerationMessage(previous))
                {
                    shared->replaceMessage(previous, replacement);
                }
                else
                {
                    shared->addMessage(replacement, MessageContext::Repost);
                }
            }
        });

    if (mirror->getMessageSnapshot().empty())
    {
        mirror->addSystemMessage(
            u"Bans, timeouts, deleted messages and chat mode changes in this "
            "channel will show up here."_s);
    }
    this->shown_ = mirror;
}

}  // namespace chatterino
