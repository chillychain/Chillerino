#include "widgets/dialogs/ChannelEventsPopup.hpp"

#include "common/Channel.hpp"
#include "messages/Message.hpp"
#include "messages/MessageFlag.hpp"
#include "providers/twitch/ActivityChannel.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/Settings.hpp"
#include "singletons/Theme.hpp"
#include "util/Helpers.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/splits/Split.hpp"

#include <QCheckBox>
#include <QCursor>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPointer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>
#include <optional>
#include <vector>

namespace chatterino {

namespace {

using namespace Qt::Literals::StringLiterals;

const QSize DEFAULT_POPUP_SIZE{400, 560};
constexpr size_t MAX_EVENTS = 1500;

struct PopupKey {
    ChannelEventsPopup::Kind kind;
    const Channel *channel;
};

std::vector<std::pair<QPointer<ChannelEventsPopup>, PopupKey>> &popupKeys()
{
    static std::vector<std::pair<QPointer<ChannelEventsPopup>, PopupKey>> keys;
    return keys;
}

struct EventCategory {
    QString id;
    QString name;
    QString icon;
    QColor color;
};

/// The categories Twitch's activity feed can filter, which Chillerino can
/// show, plus Chillerino's own (tips and shares from other platforms)
const std::vector<EventCategory> &activityCategories()
{
    static const std::vector<EventCategory> categories{
        {u"bits"_s, u"Bits"_s, u"◆"_s, QColor(0x91, 0x47, 0xff)},
        {u"charity"_s, u"Charity Donations"_s, u"♥"_s,
         QColor(0x00, 0xb5, 0xad)},
        {u"combos"_s, u"Combos"_s, u"✦"_s, QColor(0xff, 0x69, 0x05)},
        {u"followers"_s, u"Followers"_s, u"♡"_s, QColor(0x1f, 0x69, 0xff)},
        {u"gifted"_s, u"Gifted Subs"_s, u"✉"_s, QColor(0xff, 0x75, 0xe6)},
        {u"hypetrain"_s, u"Hype Train"_s, u"⚡"_s, QColor(0xff, 0x69, 0x05)},
        {u"modiversary"_s, u"Mod Anniversary"_s, u"⚔"_s,
         QColor(0x00, 0xad, 0x03)},
        {u"polls"_s, u"Polls"_s, u"☰"_s, QColor(0x38, 0x7a, 0xff)},
        {u"powerups"_s, u"Power-ups"_s, u"✷"_s, QColor(0xeb, 0x04, 0x00)},
        {u"predictions"_s, u"Predictions"_s, u"◎"_s, QColor(0x38, 0x7a, 0xff)},
        {u"raids"_s, u"Raids"_s, u"⚑"_s, QColor(0xff, 0xc4, 0x00)},
        {u"rewards"_s, u"Reward Requests"_s, u"◉"_s, QColor(0x00, 0xb5, 0xad)},
        {u"shoutouts"_s, u"Shoutouts"_s, u"✪"_s, QColor(0x91, 0x47, 0xff)},
        {u"subs"_s, u"Subs"_s, u"★"_s, QColor(0x91, 0x47, 0xff)},
        {u"watchstreaks"_s, u"Watch Streaks"_s, u"⟳"_s,
         QColor(0x00, 0xc8, 0xaf)},
        {u"tips"_s, u"Super Chats & Tips"_s, u"⬤"_s, QColor(0xff, 0xb3, 0x1a)},
        {u"shares"_s, u"Shares"_s, u"⇪"_s, QColor(0x8a, 0x8a, 0x8a)},
    };
    return categories;
}

/// The categories Twitch's mod actions feed can filter, which Chillerino can
/// show, plus clear chat, AutoMod and anything else
const std::vector<EventCategory> &modCategories()
{
    static const std::vector<EventCategory> categories{
        {u"warnings"_s, u"Chat Warnings"_s, u"⚠"_s, QColor(0xff, 0xb3, 0x1a)},
        {u"deletions"_s, u"Message Deletions"_s, u"✕"_s,
         QColor(0xeb, 0x04, 0x00)},
        {u"terms"_s, u"Blocked and Permitted Terms"_s, u"⊘"_s,
         QColor(0xa9, 0x70, 0xff)},
        {u"shoutouts"_s, u"Shoutouts"_s, u"✪"_s, QColor(0x91, 0x47, 0xff)},
        {u"suspicious"_s, u"Suspicious Users"_s, u"⚐"_s,
         QColor(0xff, 0x82, 0x80)},
        {u"bans"_s, u"Bans and Unbans"_s, u"⛔"_s, QColor(0xeb, 0x04, 0x00)},
        {u"raids"_s, u"Raids"_s, u"⚑"_s, QColor(0xff, 0xc4, 0x00)},
        {u"modvip"_s, u"Mods and VIPs"_s, u"⚔"_s, QColor(0x00, 0xad, 0x03)},
        {u"timeouts"_s, u"Timeouts and Untimeouts"_s, u"⏱"_s,
         QColor(0xff, 0x69, 0x05)},
        {u"chatmodes"_s, u"Chat Mode Changes"_s, u"⚙"_s,
         QColor(0x1f, 0x69, 0xff)},
        {u"unbanrequests"_s, u"Unban Requests"_s, u"✉"_s,
         QColor(0x00, 0xb5, 0xad)},
        {u"clearchat"_s, u"Clear Chat"_s, u"⎚"_s, QColor(0xeb, 0x04, 0x00)},
        {u"automod"_s, u"AutoMod"_s, u"⚙"_s, QColor(0x38, 0x7a, 0xff)},
        {u"other"_s, u"Other Mod Actions"_s, u"•"_s, QColor(0x8a, 0x8a, 0x8a)},
    };
    return categories;
}

const std::vector<EventCategory> &categoriesFor(ChannelEventsPopup::Kind kind)
{
    return kind == ChannelEventsPopup::Kind::Activity ? activityCategories()
                                                      : modCategories();
}

const EventCategory *findCategory(ChannelEventsPopup::Kind kind,
                                  const QString &id)
{
    for (const auto &category : categoriesFor(kind))
    {
        if (category.id == id)
        {
            return &category;
        }
    }
    return nullptr;
}

QStringSetting &hiddenSetting(ChannelEventsPopup::Kind kind)
{
    return kind == ChannelEventsPopup::Kind::Activity
               ? getSettings()->activityHiddenCategories
               : getSettings()->modActionsHiddenCategories;
}

bool isPowerUp(const Message &message)
{
    return message.noticeType == u"animated-message"_s ||
           message.noticeType == u"gigantified-emote-message"_s ||
           !message.messageEffect.isEmpty() ||
           message.flags.has(MessageFlag::GigantifiedEmote);
}

/// Which activity category a chat message (or window-only event) is in.
/// Empty if it isn't activity.
QString activityCategoryOfChat(const Message &message)
{
    const auto &flags = message.flags;
    if (flags.hasAny(MessageFlag::ConnectionNotice, MessageFlag::Debug,
                     MessageFlag::ModerationAction, MessageFlag::Timeout))
    {
        // shoutouts are also mod actions
        if (message.noticeType != u"shoutout"_s)
        {
            return {};
        }
    }

    const auto &notice = message.noticeType;
    if (notice == u"shoutout"_s)
    {
        return u"shoutouts"_s;
    }
    if (notice == u"raid_go"_s || notice == u"raid"_s ||
        flags.has(MessageFlag::RaidNotice))
    {
        return u"raids"_s;
    }
    if (notice == u"poll_start"_s || notice == u"poll_end"_s)
    {
        return u"polls"_s;
    }
    if (notice == u"modiversary"_s)
    {
        return u"modiversary"_s;
    }
    if (notice == u"charitydonation"_s)
    {
        return u"charity"_s;
    }
    if (notice.startsWith(u"onetap"_s) || notice.contains(u"combo"_s))
    {
        return u"combos"_s;
    }
    if (flags.has(MessageFlag::CheerMessage) || notice == u"bitsbadgetier"_s)
    {
        return u"bits"_s;
    }
    if (flags.hasAny(MessageFlag::RedeemedHighlight,
                     MessageFlag::RedeemedChannelPointReward) ||
        isPowerUp(message))
    {
        return isPowerUp(message) ? u"powerups"_s : u"rewards"_s;
    }
    if (flags.has(MessageFlag::WatchStreak) || notice == u"viewermilestone"_s)
    {
        return u"watchstreaks"_s;
    }
    if (flags.has(MessageFlag::Subscription))
    {
        if (notice.contains(u"gift"_s) || notice.endsWith(u"payforward"_s) ||
            message.messageText.contains(u"gift"_s, Qt::CaseInsensitive))
        {
            return u"gifted"_s;
        }
        return u"subs"_s;
    }
    if (flags.has(MessageFlag::System))
    {
        const auto text = message.messageText.toLower();
        if (text.contains(u"hype train"_s))
        {
            return u"hypetrain"_s;
        }
        if (text.contains(u"prediction"_s))
        {
            return u"predictions"_s;
        }
        if (text.contains(u"raiders from"_s))
        {
            return u"raids"_s;
        }
    }
    return {};
}

/// Which activity category an event from the activity feed is in
QString activityCategoryOfFeed(const Message &message,
                               activityfeed::EventType type)
{
    using activityfeed::EventType;
    const auto &notice = message.noticeType;
    switch (type)
    {
        case EventType::Follow:
            return u"followers"_s;
        case EventType::Share:
            return u"shares"_s;
        case EventType::Sub:
            return u"subs"_s;
        case EventType::GiftSub:
            return u"gifted"_s;
        case EventType::Paid:
            if (notice == u"charitydonation"_s)
            {
                return u"charity"_s;
            }
            if (notice == u"cheer"_s ||
                message.flags.has(MessageFlag::CheerMessage))
            {
                return u"bits"_s;
            }
            return u"tips"_s;
        case EventType::Raid:
            return u"raids"_s;
        case EventType::Redemption:
            return isPowerUp(message) ? u"powerups"_s : u"rewards"_s;
        case EventType::Milestone:
            return notice == u"bitsbadgetier"_s ? u"bits"_s : u"watchstreaks"_s;
    }
    return {};
}

/// Activity the activity feed doesn't post itself, taken straight from chat
bool comesOnlyFromChat(const Message &message, const QString &category)
{
    return category == u"hypetrain"_s || category == u"predictions"_s ||
           category == u"shoutouts"_s || category == u"modiversary"_s ||
           category == u"combos"_s || category == u"polls"_s ||
           (category == u"raids"_s && message.noticeType == u"raid_go"_s);
}

/// Which mod actions category a mod action is in
QString modCategoryOf(const Message &message)
{
    switch (static_cast<ModActionKind>(message.modAction))
    {
        case ModActionKind::ChatWarning:
            return u"warnings"_s;
        case ModActionKind::MessageDeletion:
            return u"deletions"_s;
        case ModActionKind::Terms:
            return u"terms"_s;
        case ModActionKind::Shoutout:
            return u"shoutouts"_s;
        case ModActionKind::SuspiciousUser:
            return u"suspicious"_s;
        case ModActionKind::BanUnban:
            return u"bans"_s;
        case ModActionKind::Raid:
            return u"raids"_s;
        case ModActionKind::ModVip:
        case ModActionKind::Roles:
            return u"modvip"_s;
        case ModActionKind::TimeoutUntimeout:
            return u"timeouts"_s;
        case ModActionKind::ChatMode:
            return u"chatmodes"_s;
        case ModActionKind::UnbanRequest:
            return u"unbanrequests"_s;
        case ModActionKind::ClearChat:
            return u"clearchat"_s;
        case ModActionKind::AutoMod:
        case ModActionKind::AutoModLevel:
            return u"automod"_s;
        case ModActionKind::GuestStar:
        case ModActionKind::None:
            break;
    }

    // Mod actions from IRC, PubSub and YouTube don't say their kind, so go by
    // flags and wording
    const auto &flags = message.flags;
    const auto text = message.messageText.toLower();
    if (flags.has(MessageFlag::ClearChat))
    {
        return u"clearchat"_s;
    }
    if (flags.has(MessageFlag::AutoMod) || message.loginName == u"automod"_s)
    {
        return u"automod"_s;
    }
    if (flags.hasAny(MessageFlag::LowTrustUsers, MessageFlag::MonitoredMessage,
                     MessageFlag::RestrictedMessage) ||
        text.contains(u"suspicious"_s))
    {
        return u"suspicious"_s;
    }
    if (text.contains(u"banned"_s) || text.contains(u"hid "_s) ||
        text.contains(u"hidden"_s))
    {
        return u"bans"_s;
    }
    if (flags.hasAny(MessageFlag::Timeout, MessageFlag::Untimeout) ||
        text.contains(u"timed out"_s) || text.contains(u"timeout"_s))
    {
        return u"timeouts"_s;
    }
    if (text.contains(u"deleted"_s) || text.contains(u"removed a message"_s) ||
        text.contains(u"removed messages"_s))
    {
        return u"deletions"_s;
    }
    if (text.contains(u"warned"_s) || text.contains(u"warning"_s))
    {
        return u"warnings"_s;
    }
    if (text.contains(u"unban request"_s))
    {
        return u"unbanrequests"_s;
    }
    if (text.contains(u"blocked term"_s) || text.contains(u"permitted term"_s))
    {
        return u"terms"_s;
    }
    if (text.contains(u"slow mode"_s) || text.contains(u"emote-only"_s) ||
        text.contains(u"emote only"_s) || text.contains(u"followers-only"_s) ||
        text.contains(u"followers only"_s) ||
        text.contains(u"subscribers-only"_s) ||
        text.contains(u"subscribers only"_s) ||
        text.contains(u"members-only"_s) || text.contains(u"unique"_s) ||
        text.contains(u"r9k"_s))
    {
        return u"chatmodes"_s;
    }
    if (text.contains(u"vip"_s) || text.contains(u"moderator"_s) ||
        text.contains(u"modded"_s))
    {
        return u"modvip"_s;
    }
    if (text.contains(u"raid"_s))
    {
        return u"raids"_s;
    }
    if (text.contains(u"shoutout"_s))
    {
        return u"shoutouts"_s;
    }
    return u"other"_s;
}

TwitchChannel *asTwitch(const ChannelPtr &channel)
{
    return dynamic_cast<TwitchChannel *>(channel.get());
}

}  // namespace

bool ChannelEventsPopup::isModerationMessage(const MessagePtr &message)
{
    if (!message)
    {
        return false;
    }
    const auto &flags = message->flags;
    return message->modAction != 0 ||
           flags.has(MessageFlag::ModerationAction) ||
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
        (kind == Kind::Activity ? u"Activity Feed - "_s : u"Mod Actions - "_s) +
        name);
    this->enableResize(kind == Kind::Activity
                           ? getSettings()->activityPopupSize
                           : getSettings()->modActionsPopupSize,
                       DEFAULT_POPUP_SIZE);

    auto *container = this->getLayoutContainer();
    auto *layout = new QVBoxLayout(container);
    layout->setContentsMargins(1, 1, 1, 1);
    layout->setSpacing(0);

    this->setUpHeader(layout);

    this->view_ =
        new ChannelView(this, split, ChannelView::Context::None,
                        sanitizeScrollbackLimit(
                            getSettings()->scrollbackSplitLimit.getValue()));
    this->view_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    layout->addWidget(this->view_);

    this->shown_ = std::make_shared<Channel>(this->source_->getName(),
                                             Channel::Type::None);

    if (kind == Kind::Activity)
    {
        this->setUpActivity();
    }
    else
    {
        this->setUpModActions();
    }

    this->refilter();
    this->view_->setSourceChannel(this->source_);
    this->view_->setChannel(this->shown_);
}

void ChannelEventsPopup::setUpHeader(QVBoxLayout *layout)
{
    auto *header = new QWidget(this);
    header->setObjectName(u"channelEventsHeader"_s);
    auto *row = new QHBoxLayout(header);
    row->setContentsMargins(10, 6, 6, 6);
    row->setSpacing(6);

    const auto *theme = getTheme();
    header->setStyleSheet(
        u"#channelEventsHeader { background: %1; border-bottom: 1px solid %2; }"
        "QLabel { color: %3; font-weight: 600; }"
        "QToolButton { color: %3; background: transparent; border: 1px solid "
        "%2; border-radius: 4px; padding: 2px 8px; }"
        "QToolButton:hover { background: %2; }"
        "QToolButton::menu-indicator { image: none; }"_s.arg(
            theme->splits.header.background.name(),
            theme->splits.header.border.name(),
            theme->splits.header.text.name()));

    auto *title = new QLabel(
        this->kind_ == Kind::Activity ? u"Activity Feed"_s : u"Mod Actions"_s,
        header);
    row->addWidget(title);
    row->addStretch(1);

    this->filterButton_ = new QToolButton(header);
    this->filterButton_->setPopupMode(QToolButton::InstantPopup);
    this->filterButton_->setToolTip(u"Choose which events show"_s);
    auto *menu = new QMenu(this->filterButton_);

    // Check boxes keep the menu open while picking several categories
    auto addCheckBox = [this, menu](const QString &text, auto onToggle,
                                    bool checked) {
        auto *box = new QCheckBox(text, menu);
        box->setChecked(checked);
        box->setStyleSheet(u"QCheckBox { padding: 3px 10px; }"_s);
        auto *action = new QWidgetAction(menu);
        action->setDefaultWidget(box);
        menu->addAction(action);
        QObject::connect(box, &QCheckBox::toggled, this, onToggle);
        return box;
    };

    std::vector<std::pair<QString, QCheckBox *>> boxes;
    auto *showAll = menu->addAction(u"Show everything"_s);
    menu->addSeparator();
    for (const auto &category : categoriesFor(this->kind_))
    {
        auto *box = addCheckBox(
            category.icon + u"  "_s + category.name,
            [this, id = category.id](bool checked) {
                this->setHidden(id, !checked);
            },
            !this->isHidden(category.id));
        boxes.emplace_back(category.id, box);
    }
    QObject::connect(showAll, &QAction::triggered, this, [this, boxes] {
        for (const auto &[id, box] : boxes)
        {
            box->setChecked(true);
        }
    });

    this->filterButton_->setMenu(menu);
    this->updateFilterButton();
    row->addWidget(this->filterButton_);

    layout->addWidget(header);
}

void ChannelEventsPopup::setUpActivity()
{
    // Earlier activity in chat (including the recent history loaded when the
    // channel opened), so the window doesn't start empty
    for (const auto &message : this->source_->getMessageSnapshot())
    {
        const auto category = activityCategoryOfChat(*message);
        if (!category.isEmpty())
        {
            this->events_.push_back({message, category, nullptr});
        }
    }
    if (auto *twitch = asTwitch(this->source_))
    {
        for (const auto &message : twitch->sideEvents())
        {
            const auto category = activityCategoryOfChat(*message);
            if (!category.isEmpty())
            {
                this->events_.push_back({message, category, nullptr});
            }
        }
    }

    // New subs, bits, raids, follows, redemptions and more come through the
    // activity feed (follows aren't in chat). The window's filter decides
    // what shows, so the feed lets everything through.
    if (const auto spec = activityfeed::Feed::sourceSpec(this->source_))
    {
        auto feed = activityfeed::Feed::restore({});
        auto config = feed->config();
        config.allOpen = false;
        config.openChatFilter = {};
        config.channels = {*spec};
        config.disabled.clear();
        feed->setConfig(std::move(config));
        this->feed_ = feed;

        const std::weak_ptr<activityfeed::Feed> weakFeed = feed;
        this->signalHolder_.managedConnect(
            feed->messageAppended,
            [this, weakFeed](MessagePtr &message, std::optional<MessageFlags>) {
                auto locked = weakFeed.lock();
                if (!locked || !message)
                {
                    return;
                }
                const auto type = locked->eventType(message);
                if (!type)
                {
                    return;
                }
                const auto category = activityCategoryOfFeed(*message, *type);
                if (!category.isEmpty())
                {
                    this->addEvent(message, category);
                }
            });
    }

    // Activity the feed doesn't post: hype trains, predictions, shoutouts,
    // outgoing raids, mod anniversaries, combos
    this->signalHolder_.managedConnect(
        this->source_->messageAppended,
        [this](MessagePtr &message, std::optional<MessageFlags>) {
            if (!message)
            {
                return;
            }
            const auto category = activityCategoryOfChat(*message);
            if (!category.isEmpty() &&
                (comesOnlyFromChat(*message, category) || !this->feed_))
            {
                this->addEvent(message, category);
            }
        });
    if (auto *twitch = asTwitch(this->source_))
    {
        this->signalHolder_.managedConnect(
            twitch->sideEventAdded, [this](const MessagePtr &message) {
                const auto category = activityCategoryOfChat(*message);
                if (!category.isEmpty())
                {
                    this->addEvent(message, category);
                }
            });
    }
}

void ChannelEventsPopup::setUpModActions()
{
    for (const auto &message : this->source_->getMessageSnapshot())
    {
        if (isModerationMessage(message))
        {
            this->events_.push_back(
                {message, modCategoryOf(*message), nullptr});
        }
    }
    if (auto *twitch = asTwitch(this->source_))
    {
        for (const auto &message : twitch->sideEvents())
        {
            if (isModerationMessage(message))
            {
                this->events_.push_back(
                    {message, modCategoryOf(*message), nullptr});
            }
        }
        this->signalHolder_.managedConnect(
            twitch->sideEventAdded, [this](const MessagePtr &message) {
                if (isModerationMessage(message))
                {
                    this->addEvent(message, modCategoryOf(*message));
                }
            });
    }

    this->signalHolder_.managedConnect(
        this->source_->messageAppended,
        [this](MessagePtr &message, std::optional<MessageFlags>) {
            if (isModerationMessage(message))
            {
                this->addEvent(message, modCategoryOf(*message));
            }
        });
    this->signalHolder_.managedConnect(
        this->source_->messageReplaced,
        [this](size_t, const MessagePtr &previous,
               const MessagePtr &replacement) {
            this->replaceEvent(previous, replacement);
        });
}

void ChannelEventsPopup::addEvent(const MessagePtr &message,
                                  const QString &category)
{
    for (const auto &event : this->events_)
    {
        if (event.message == message)
        {
            return;
        }
    }

    Event event{message, category, nullptr};
    if (!this->isHidden(category))
    {
        if (const auto *info = findCategory(this->kind_, category))
        {
            auto card = message->clone();
            card->cardLabel = info->icon + u"  "_s + info->name;
            card->cardColor = info->color;
            event.card = card;
            if (this->emptyNoticeShown_)
            {
                this->shown_->clearMessages();
                this->emptyNoticeShown_ = false;
            }
            this->shown_->addMessage(event.card, MessageContext::Repost);
        }
    }
    this->events_.push_back(std::move(event));

    if (this->events_.size() > MAX_EVENTS)
    {
        this->events_.erase(
            this->events_.begin(),
            this->events_.begin() +
                static_cast<std::ptrdiff_t>(this->events_.size() - MAX_EVENTS));
    }
}

void ChannelEventsPopup::replaceEvent(const MessagePtr &previous,
                                      const MessagePtr &replacement)
{
    for (auto &event : this->events_)
    {
        if (event.message != previous)
        {
            continue;
        }
        event.message = replacement;
        event.category = modCategoryOf(*replacement);
        if (event.card)
        {
            const auto *info = findCategory(this->kind_, event.category);
            auto card = replacement->clone();
            if (info)
            {
                card->cardLabel = info->icon + u"  "_s + info->name;
                card->cardColor = info->color;
            }
            this->shown_->replaceMessage(event.card, card);
            event.card = card;
        }
        return;
    }

    if (isModerationMessage(replacement))
    {
        this->addEvent(replacement, modCategoryOf(*replacement));
    }
}

void ChannelEventsPopup::refilter()
{
    this->shown_->clearMessages();
    this->emptyNoticeShown_ = false;
    bool any = false;
    for (auto &event : this->events_)
    {
        event.card = nullptr;
        if (this->isHidden(event.category))
        {
            continue;
        }
        const auto *info = findCategory(this->kind_, event.category);
        if (!info)
        {
            continue;
        }
        auto card = event.message->clone();
        card->cardLabel = info->icon + u"  "_s + info->name;
        card->cardColor = info->color;
        event.card = card;
        this->shown_->addMessage(card, MessageContext::Repost);
        any = true;
    }
    if (!any)
    {
        this->addEmptyNotice();
    }
}

void ChannelEventsPopup::addEmptyNotice()
{
    this->shown_->addSystemMessage(
        this->kind_ == Kind::Activity
            ? u"Subs, gifted subs, bits, raids, follows, redemptions, "
              "Power-ups, hype trains, polls, predictions, shoutouts and "
              "watch streaks in this channel will show up here. Use Filter to "
              "choose which."_s
            : u"Bans, timeouts, warnings, deleted messages, chat mode changes, "
              "VIP and mod changes, raids, shoutouts, unban requests and other "
              "mod actions in this channel will show up here. Use Filter to "
              "choose which."_s);
    this->emptyNoticeShown_ = true;
}

bool ChannelEventsPopup::isHidden(const QString &category) const
{
    const auto hidden =
        hiddenSetting(this->kind_).getValue().split(',', Qt::SkipEmptyParts);
    return hidden.contains(category);
}

void ChannelEventsPopup::setHidden(const QString &category, bool hidden)
{
    auto &setting = hiddenSetting(this->kind_);
    auto list = setting.getValue().split(',', Qt::SkipEmptyParts);
    if (hidden == list.contains(category))
    {
        return;
    }
    if (hidden)
    {
        list.append(category);
    }
    else
    {
        list.removeAll(category);
    }
    setting.setValue(list.join(','));
    this->updateFilterButton();
    this->refilter();
}

void ChannelEventsPopup::updateFilterButton()
{
    if (this->filterButton_ == nullptr)
    {
        return;
    }
    int hidden = 0;
    for (const auto &category : categoriesFor(this->kind_))
    {
        if (this->isHidden(category.id))
        {
            ++hidden;
        }
    }
    this->filterButton_->setText(
        hidden == 0 ? u"Filter ▾"_s : u"Filter (%1 hidden) ▾"_s.arg(hidden));
}

}  // namespace chatterino
