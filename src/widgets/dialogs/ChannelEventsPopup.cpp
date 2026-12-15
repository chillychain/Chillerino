#include "widgets/dialogs/ChannelEventsPopup.hpp"

#include "common/Channel.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageFlag.hpp"
#include "providers/twitch/ActivityChannel.hpp"
#include "providers/twitch/ActivityFeed.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/Settings.hpp"
#include "singletons/Theme.hpp"
#include "util/Helpers.hpp"
#include "util/ModActionHistory.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/splits/Split.hpp"

#include <QCheckBox>
#include <QCursor>
#include <QHBoxLayout>
#include <QLabel>
#include <QMenu>
#include <QPointer>
#include <QSignalBlocker>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>
#include <map>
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
        {u"shoutouts"_s, u"Shoutouts Received"_s, u"✪"_s,
         QColor(0x91, 0x47, 0xff)},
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
        {u"shoutouts"_s, u"Shoutouts Given"_s, u"✪"_s,
         QColor(0x91, 0x47, 0xff)},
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

/// What each platform has, in its own words (YouTube memberships, Kick's
/// Kicks, TikTok gifts)
std::vector<EventCategory> buildActivityCategories(Channel::Type platform)
{
    auto rename = [](std::vector<EventCategory> list,
                     std::initializer_list<std::pair<QString, QString>> keep) {
        std::vector<EventCategory> result;
        for (const auto &[id, name] : keep)
        {
            for (const auto &category : list)
            {
                if (category.id == id)
                {
                    auto copy = category;
                    if (!name.isEmpty())
                    {
                        copy.name = name;
                    }
                    result.push_back(copy);
                }
            }
        }
        return result;
    };
    const auto &all = activityCategories();
    switch (platform)
    {
        case Channel::Type::YouTube:
            return rename(all, {{u"subs"_s, u"Memberships"_s},
                                {u"gifted"_s, u"Gifted Memberships"_s},
                                {u"tips"_s, u"Super Chats & Gifts"_s},
                                {u"raids"_s, {}}});
        case Channel::Type::Kick:
            return rename(all, {{u"followers"_s, {}},
                                {u"subs"_s, {}},
                                {u"gifted"_s, {}},
                                {u"tips"_s, u"Kicks"_s},
                                {u"rewards"_s, {}},
                                {u"raids"_s, u"Hosts & Raids"_s}});
        case Channel::Type::TikTok:
            return rename(all, {{u"followers"_s, {}},
                                {u"shares"_s, {}},
                                {u"tips"_s, u"Gifts"_s},
                                {u"subs"_s, u"Subscriptions"_s}});
        case Channel::Type::Bilibili:
            return rename(all, {{u"followers"_s, {}},
                                {u"shares"_s, {}},
                                {u"tips"_s, u"Super Chats & Gifts"_s},
                                {u"subs"_s, u"Guards"_s}});
        default: {
            std::vector<EventCategory> twitch;
            for (const auto &category : all)
            {
                if (category.id != u"tips"_s && category.id != u"shares"_s)
                {
                    twitch.push_back(category);
                }
            }
            return twitch;
        }
    }
}

const std::vector<EventCategory> &categoriesFor(ChannelEventsPopup::Kind kind,
                                                Channel::Type platform)
{
    if (kind == ChannelEventsPopup::Kind::ModActions)
    {
        return modCategories();
    }
    static std::map<Channel::Type, std::vector<EventCategory>> cache;
    auto it = cache.find(platform);
    if (it == cache.end())
    {
        it = cache.emplace(platform, buildActivityCategories(platform)).first;
    }
    return it->second;
}

const EventCategory *findCategory(ChannelEventsPopup::Kind kind,
                                  Channel::Type platform, const QString &id)
{
    for (const auto &category : categoriesFor(kind, platform))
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
        return {};
    }

    const auto &notice = message.noticeType;
    // Like Twitch: shoutouts this channel received are activity, shoutouts it
    // gave are mod actions
    if (notice == u"shoutout_received"_s)
    {
        return u"shoutouts"_s;
    }
    if (notice == u"shoutout"_s || message.modAction != 0)
    {
        return {};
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
    // Gift bombs: show the one "is gifting N subs" message, not a message per
    // recipient (same as the live activity feed)
    if (notice == u"submysterygift"_s || notice == u"anonsubmysterygift"_s)
    {
        return u"gifted"_s;
    }
    if ((notice == u"subgift"_s || notice == u"anonsubgift"_s) &&
        !message.communityGiftId.isEmpty())
    {
        return {};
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

bool ChannelEventsPopup::supportsChannel(const ChannelPtr &channel)
{
    if (!channel || channel->isEmpty())
    {
        return false;
    }
    switch (channel->getType())
    {
        case Channel::Type::Twitch:
        case Channel::Type::YouTube:
        case Channel::Type::Kick:
        case Channel::Type::TikTok:
        case Channel::Type::Bilibili:
            return true;
        default:
            return false;
    }
}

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

// ChannelEventsChannel

std::shared_ptr<ChannelEventsChannel> ChannelEventsChannel::create(
    ChannelEventsKind kind, ChannelPtr source)
{
    auto channel =
        std::make_shared<ChannelEventsChannel>(kind, std::move(source));
    channel->setUp();
    return channel;
}

ChannelEventsChannel::ChannelEventsChannel(ChannelEventsKind kind,
                                           ChannelPtr source)
    : Channel(source ? source->getName() : QString{},
              Channel::Type::ChannelEvents)
    , kind_(kind)
    , source_(source ? std::move(source) : Channel::getEmpty())
{
    const auto name = this->source_->getLocalizedName().isEmpty()
                          ? this->source_->getName()
                          : this->source_->getLocalizedName();
    switch (kind)
    {
        case ChannelEventsKind::Activity:
            this->title_ = u"Activity: "_s + name;
            break;
        case ChannelEventsKind::ModActions:
            this->title_ = u"Mod actions: "_s + name;
            break;
        case ChannelEventsKind::Stream:
            this->title_ = u"Stream: "_s + name;
            break;
    }
}

ChannelEventsChannel::~ChannelEventsChannel() = default;

ChannelEventsKind ChannelEventsChannel::kind() const
{
    return this->kind_;
}

const ChannelPtr &ChannelEventsChannel::source() const
{
    return this->source_;
}

const QString &ChannelEventsChannel::getDisplayName() const
{
    return this->title_;
}

const QString &ChannelEventsChannel::getLocalizedName() const
{
    return this->title_;
}

void ChannelEventsChannel::setUp()
{
    if (this->kind_ == ChannelEventsKind::Stream)
    {
        // The split shows the player instead of messages
        return;
    }
    if (!ChannelEventsPopup::supportsChannel(this->source_))
    {
        this->addSystemMessage(
            u"This channel doesn't have an activity feed or mod actions."_s);
        return;
    }

    if (this->kind_ == ChannelEventsKind::Activity)
    {
        this->setUpActivity();
    }
    else
    {
        this->setUpModActions();
    }
    // Chat history and window-only events (polls, unban requests) in the
    // order they happened
    this->orderEvents();

    // Filters are shared by every window and split of the same kind
    std::weak_ptr<ChannelEventsChannel> weak =
        std::static_pointer_cast<ChannelEventsChannel>(
            this->shared_from_this());
    hiddenSetting(this->kind_)
        .connectSimple(
            [weak](auto) {
                if (auto self = weak.lock())
                {
                    self->refilter();
                    self->filterChanged.invoke();
                }
            },
            this->connections_, false);

    this->refilter();
}

std::vector<std::pair<QString, QString>> ChannelEventsChannel::filterOptions()
    const
{
    std::vector<std::pair<QString, QString>> options;
    for (const auto &category :
         categoriesFor(this->kind_, this->source_->getType()))
    {
        options.emplace_back(category.id,
                             category.icon + u"  "_s + category.name);
    }
    return options;
}

bool ChannelEventsChannel::isCategoryHidden(const QString &id) const
{
    return hiddenSetting(this->kind_)
        .getValue()
        .split(',', Qt::SkipEmptyParts)
        .contains(id);
}

void ChannelEventsChannel::setCategoryHidden(const QString &id, bool hidden)
{
    auto &setting = hiddenSetting(this->kind_);
    auto list = setting.getValue().split(',', Qt::SkipEmptyParts);
    if (hidden == list.contains(id))
    {
        return;
    }
    if (hidden)
    {
        list.append(id);
    }
    else
    {
        list.removeAll(id);
    }
    setting.setValue(list.join(','));
}

void ChannelEventsChannel::showAllCategories()
{
    auto &setting = hiddenSetting(this->kind_);
    auto list = setting.getValue().split(',', Qt::SkipEmptyParts);
    for (const auto &[id, label] : this->filterOptions())
    {
        list.removeAll(id);
    }
    setting.setValue(list.join(','));
}

int ChannelEventsChannel::hiddenCategoryCount() const
{
    int hidden = 0;
    for (const auto &[id, label] : this->filterOptions())
    {
        if (this->isCategoryHidden(id))
        {
            ++hidden;
        }
    }
    return hidden;
}

void ChannelEventsChannel::addFilterActions(QMenu *menu)
{
    std::weak_ptr<ChannelEventsChannel> weak =
        std::static_pointer_cast<ChannelEventsChannel>(
            this->shared_from_this());
    std::vector<QCheckBox *> boxes;
    auto *showAll = menu->addAction(u"Show everything"_s);
    menu->addSeparator();
    // Check boxes keep the menu open while picking several categories
    for (const auto &[id, label] : this->filterOptions())
    {
        auto *box = new QCheckBox(label, menu);
        box->setChecked(!this->isCategoryHidden(id));
        box->setStyleSheet(u"QCheckBox { padding: 3px 10px; }"_s);
        auto *action = new QWidgetAction(menu);
        action->setDefaultWidget(box);
        menu->addAction(action);
        QObject::connect(box, &QCheckBox::toggled, menu,
                         [weak, id](bool checked) {
                             if (auto self = weak.lock())
                             {
                                 self->setCategoryHidden(id, !checked);
                             }
                         });
        boxes.push_back(box);
    }
    QObject::connect(showAll, &QAction::triggered, menu, [weak, boxes] {
        if (auto self = weak.lock())
        {
            self->showAllCategories();
        }
        for (auto *box : boxes)
        {
            const QSignalBlocker blocker(box);
            box->setChecked(true);
        }
    });
}

MessagePtr ChannelEventsChannel::makeCard(const MessagePtr &message,
                                          const QString &category) const
{
    const auto *info =
        findCategory(this->kind_, this->source_->getType(), category);
    if (!info || !message)
    {
        return nullptr;
    }
    auto card = message->clone();
    card->cardLabel = info->icon + u"  "_s + info->name;
    card->cardColor = info->color;
    return card;
}

void ChannelEventsChannel::setUpActivity()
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

    // Follows: the most recent ones when the window opens, then a check every
    // minute, in case Twitch's live follow events don't arrive
    if (asTwitch(this->source_) != nullptr)
    {
        this->followTimer_ = std::make_unique<QTimer>();
        this->followTimer_->setInterval(60'000);
        std::weak_ptr<ChannelEventsChannel> weak =
            std::static_pointer_cast<ChannelEventsChannel>(
                this->shared_from_this());
        QObject::connect(this->followTimer_.get(), &QTimer::timeout,
                         this->followTimer_.get(), [weak] {
                             if (auto self = weak.lock())
                             {
                                 self->pollFollowers();
                             }
                         });
        this->followTimer_->start();
        QTimer::singleShot(0, this->followTimer_.get(), [weak] {
            if (auto self = weak.lock())
            {
                self->pollFollowers();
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

void ChannelEventsChannel::setUpModActions()
{
    // Chillerino: mod actions saved from before Chillerino joined (skipping
    // ones that are still in chat)
    {
        std::vector<MessagePtr> current;
        for (const auto &message : this->source_->getMessageSnapshot())
        {
            if (ChannelEventsPopup::isModerationMessage(message))
            {
                current.push_back(message);
            }
        }
        if (auto *twitch = asTwitch(this->source_))
        {
            for (const auto &message : twitch->sideEvents())
            {
                if (ChannelEventsPopup::isModerationMessage(message))
                {
                    current.push_back(message);
                }
            }
        }
        for (const auto &saved : modhistory::load(*this->source_))
        {
            const bool shown = std::ranges::any_of(
                current, [&saved](const MessagePtr &message) {
                    return message->messageText == saved->messageText &&
                           std::abs(message->serverReceivedTime.msecsTo(
                               saved->serverReceivedTime)) < 15'000;
                });
            if (!shown)
            {
                this->events_.push_back(
                    {saved, modCategoryOf(*saved), nullptr});
            }
        }
    }

    for (const auto &message : this->source_->getMessageSnapshot())
    {
        if (ChannelEventsPopup::isModerationMessage(message))
        {
            this->events_.push_back(
                {message, modCategoryOf(*message), nullptr});
        }
    }
    if (auto *twitch = asTwitch(this->source_))
    {
        for (const auto &message : twitch->sideEvents())
        {
            if (ChannelEventsPopup::isModerationMessage(message))
            {
                this->events_.push_back(
                    {message, modCategoryOf(*message), nullptr});
            }
        }
        this->signalHolder_.managedConnect(
            twitch->sideEventAdded, [this](const MessagePtr &message) {
                if (ChannelEventsPopup::isModerationMessage(message))
                {
                    this->addEvent(message, modCategoryOf(*message));
                }
            });
    }

    this->signalHolder_.managedConnect(
        this->source_->messageAppended,
        [this](MessagePtr &message, std::optional<MessageFlags>) {
            if (ChannelEventsPopup::isModerationMessage(message))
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

void ChannelEventsChannel::pollFollowers()
{
    auto *twitch = asTwitch(this->source_);
    if (twitch == nullptr)
    {
        return;
    }
    twitch->fetchRecentFollowers(
        [weak = std::weak_ptr<ChannelEventsChannel>(
             std::static_pointer_cast<ChannelEventsChannel>(
                 this->shared_from_this())),
         source = this->source_](
            std::vector<TwitchChannel::RecentFollower> followers,
            const QString &error) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            auto *channel = asTwitch(source);
            if (channel == nullptr)
            {
                return;
            }
            if (!error.isEmpty())
            {
                if (!self->followErrorShown_)
                {
                    self->followErrorShown_ = true;
                    auto notice = std::const_pointer_cast<Message>(
                        makeSystemMessage(error));
                    notice->noticeType = u"follow_error"_s;
                    self->addEvent(notice, u"followers"_s);
                }
                // Asking again won't help until the login changes
                if (self->followTimer_ != nullptr)
                {
                    self->followTimer_->setInterval(10 * 60'000);
                }
                return;
            }

            const bool firstLoad = !self->followersLoaded_;
            self->followersLoaded_ = true;
            // Twitch lists the newest first
            for (auto it = followers.rbegin(); it != followers.rend(); ++it)
            {
                const auto key = it->login.toLower();
                if (key.isEmpty() || self->seenFollowers_.contains(key))
                {
                    continue;
                }
                self->seenFollowers_.insert(key);
                auto message =
                    activityfeed::buildFollow(*channel, it->id, it->login,
                                              it->displayName, it->followedAt);
                if (!message)
                {
                    continue;
                }
                if (it->followedAt.isValid())
                {
                    std::const_pointer_cast<Message>(message)
                        ->serverReceivedTime = it->followedAt.toLocalTime();
                }
                self->addEvent(message, u"followers"_s);
            }
            if (firstLoad)
            {
                // put the earlier follows in time order with everything else
                self->orderEvents();
                self->refilter();
            }
        });
}

void ChannelEventsChannel::addEvent(const MessagePtr &message,
                                    const QString &category)
{
    // a follow can arrive both live and from the follower list
    if (category == u"followers"_s && !message->loginName.isEmpty() &&
        message->noticeType == u"follow"_s)
    {
        const auto key = message->loginName.toLower();
        if (this->seenFollowers_.contains(key) &&
            std::ranges::none_of(this->events_,
                                 [&](const Event &event) {
                                     return event.message == message;
                                 }) &&
            std::ranges::any_of(this->events_, [&](const Event &event) {
                return event.category == u"followers"_s &&
                       event.message->loginName.compare(
                           key, Qt::CaseInsensitive) == 0;
            }))
        {
            return;
        }
        this->seenFollowers_.insert(key);
    }

    for (const auto &event : this->events_)
    {
        if (event.message == message)
        {
            return;
        }
    }

    Event event{message, category, nullptr};
    if (!this->isCategoryHidden(category))
    {
        if (auto card = this->makeCard(message, category))
        {
            event.card = card;
            if (this->emptyNoticeShown_)
            {
                this->clearMessages();
                this->emptyNoticeShown_ = false;
            }
            this->addMessage(event.card, MessageContext::Repost);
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

void ChannelEventsChannel::replaceEvent(const MessagePtr &previous,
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
            auto card = this->makeCard(replacement, event.category);
            if (card)
            {
                this->replaceMessage(event.card, card);
            }
            event.card = card;
        }
        return;
    }

    if (ChannelEventsPopup::isModerationMessage(replacement))
    {
        this->addEvent(replacement, modCategoryOf(*replacement));
    }
}

// Keeps chat events in the order they arrived and slots follows (which come
// from Twitch's follower list, not chat) in by when they happened. Anything
// without a time stays where it appeared.
void ChannelEventsChannel::orderEvents()
{
    std::vector<Event> ordered;
    std::vector<Event> follows;
    for (auto &event : this->events_)
    {
        if (event.category == u"followers" &&
            event.message->serverReceivedTime.isValid())
        {
            follows.push_back(std::move(event));
        }
        else
        {
            ordered.push_back(std::move(event));
        }
    }
    std::stable_sort(follows.begin(), follows.end(),
                     [](const Event &a, const Event &b) {
                         return a.message->serverReceivedTime <
                                b.message->serverReceivedTime;
                     });
    size_t from = 0;
    for (auto &follow : follows)
    {
        const auto &time = follow.message->serverReceivedTime;
        auto pos = ordered.size();
        for (size_t i = from; i < ordered.size(); ++i)
        {
            const auto &other = ordered[i].message->serverReceivedTime;
            if (other.isValid() && other > time)
            {
                pos = i;
                break;
            }
        }
        ordered.insert(ordered.begin() + static_cast<std::ptrdiff_t>(pos),
                       std::move(follow));
        from = pos + 1;
    }
    this->events_ = std::move(ordered);
}

void ChannelEventsChannel::refilter()
{
    this->clearMessages();
    this->emptyNoticeShown_ = false;
    bool any = false;
    for (auto &event : this->events_)
    {
        event.card = nullptr;
        if (this->isCategoryHidden(event.category))
        {
            continue;
        }
        auto card = this->makeCard(event.message, event.category);
        if (!card)
        {
            continue;
        }
        event.card = card;
        this->addMessage(card, MessageContext::Repost);
        any = true;
    }
    if (!any)
    {
        this->addEmptyNotice();
    }
}

void ChannelEventsChannel::addEmptyNotice()
{
    QString text;
    const bool activity = this->kind_ == ChannelEventsKind::Activity;
    switch (this->source_->getType())
    {
        case Channel::Type::YouTube:
            text = activity ? u"Super Chats, Super Stickers, memberships, "
                              u"gifted memberships, gifts and raids in this "
                              u"channel will show up here."_s
                            : u"Hidden users, timeouts, deleted messages and "
                              u"YouTube's own moderation notices in this "
                              u"channel will show up here."_s;
            break;
        case Channel::Type::Kick:
            text = activity ? u"Follows, subs, gifted subs, Kicks, reward "
                              u"requests, hosts and raids in this channel will "
                              u"show up here."_s
                            : u"Bans, timeouts and other mod actions in this "
                              u"channel will show up here."_s;
            break;
        case Channel::Type::TikTok:
            text = activity ? u"Follows, shares, gifts and subscriptions in "
                              u"this LIVE will show up here."_s
                            : u"Mod actions in this LIVE will show up here."_s;
            break;
        case Channel::Type::Bilibili:
            text = activity ? u"Follows, shares, Super Chats, paid gifts and "
                              u"guards in this room will show up here."_s
                            : u"Mutes, silent mode and moderator changes in "
                              u"this room will show up here."_s;
            break;
        default:
            text = activity
                       ? u"Subs, gifted subs, bits, raids, follows, "
                         u"redemptions, Power-ups, hype trains, polls, "
                         u"predictions, shoutouts and watch streaks in this "
                         u"channel will show up here."_s
                       : u"Bans, timeouts, warnings, deleted messages, chat "
                         u"mode changes, VIP and mod changes, raids, "
                         u"shoutouts, unban requests and other mod actions in "
                         u"this channel will show up here."_s;
            break;
    }
    this->addSystemMessage(text + u" Use Filter to choose which."_s);
    this->emptyNoticeShown_ = true;
}

// ChannelEventsPopup

void ChannelEventsPopup::showPopup(Kind kind, const ChannelPtr &channel,
                                   Split *split)
{
    if (!supportsChannel(channel))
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
    , events_(ChannelEventsChannel::create(kind, channel))
{
    this->setAttribute(Qt::WA_DeleteOnClose);
    const auto name = channel->getLocalizedName().isEmpty()
                          ? channel->getName()
                          : channel->getLocalizedName();
    this->setWindowTitle(
        (kind == Kind::Activity ? u"Activity Feed - "_s : u"Mod Actions - "_s) +
        name);
    this->enableResize(kind == Kind::Activity
                           ? getSettings()->activityPopupSize
                           : getSettings()->modActionsPopupSize,
                       DEFAULT_POPUP_SIZE, true, ResizeMode::Always);
    // As small as a title bar and a few lines of chat
    this->setMinimumPopupSize({160, 100});

    auto *container = this->getLayoutContainer();
    auto *layout = new QVBoxLayout(container);
    layout->setContentsMargins(1, 1, 1, 1);
    layout->setSpacing(0);

    // Header: title and the Filter menu
    auto *header = new QWidget(this);
    header->setObjectName(u"channelEventsHeader"_s);
    auto *row = new QHBoxLayout(header);
    row->setContentsMargins(10, 6, 6, 6);
    row->setSpacing(6);
    const auto *theme = getTheme();
    header->setStyleSheet(
        u"#channelEventsHeader { background: %1; border-bottom: 1px solid %2; }"
        u"QLabel { color: %3; font-weight: 600; }"
        u"QToolButton { color: %3; background: transparent; border: 1px solid "
        u"%2; border-radius: 4px; padding: 2px 8px; }"
        u"QToolButton:hover { background: %2; }"
        u"QToolButton::menu-indicator { image: none; }"_s.arg(
            theme->splits.header.background.name(),
            theme->splits.header.border.name(),
            theme->splits.header.text.name()));
    auto *title = new QLabel(
        kind == Kind::Activity ? u"Activity Feed"_s : u"Mod Actions"_s, header);
    row->addWidget(title);
    row->addStretch(1);

    this->filterButton_ = new QToolButton(header);
    this->filterButton_->setPopupMode(QToolButton::InstantPopup);
    this->filterButton_->setToolTip(u"Choose which events show"_s);
    auto *menu = new QMenu(this->filterButton_);
    this->events_->addFilterActions(menu);
    this->filterButton_->setMenu(menu);
    row->addWidget(this->filterButton_);
    layout->addWidget(header);
    this->updateFilterButton();
    this->signalHolder_.managedConnect(this->events_->filterChanged, [this] {
        this->updateFilterButton();
    });

    this->view_ =
        new ChannelView(this, split, ChannelView::Context::None,
                        sanitizeScrollbackLimit(
                            getSettings()->scrollbackSplitLimit.getValue()));
    this->view_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    layout->addWidget(this->view_);
    this->view_->setSourceChannel(channel);
    this->view_->setChannel(this->events_);
}

namespace {

class ChannelEventsPanel : public QWidget
{
public:
    ChannelEventsPanel(ChannelEventsKind kind, const ChannelPtr &channel,
                       Split *split, QWidget *parent)
        : QWidget(parent)
        , events_(ChannelEventsChannel::create(kind, channel))
    {
        auto *layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);

        auto *header = new QWidget(this);
        header->setObjectName(u"channelEventsPanelHeader"_s);
        auto *row = new QHBoxLayout(header);
        row->setContentsMargins(6, 3, 6, 3);
        const auto *theme = getTheme();
        header->setStyleSheet(
            u"#channelEventsPanelHeader { background: %1; }"
            u"QToolButton { color: %3; background: transparent; border: 1px "
            u"solid %2; border-radius: 4px; padding: 1px 8px; }"
            u"QToolButton:hover { background: %2; }"
            u"QToolButton::menu-indicator { image: none; }"_s.arg(
                theme->splits.header.background.name(),
                theme->splits.header.border.name(),
                theme->splits.header.text.name()));
        row->addStretch(1);
        this->filterButton_ = new QToolButton(header);
        this->filterButton_->setPopupMode(QToolButton::InstantPopup);
        this->filterButton_->setToolTip(u"Choose which events show"_s);
        auto *menu = new QMenu(this->filterButton_);
        this->events_->addFilterActions(menu);
        this->filterButton_->setMenu(menu);
        row->addWidget(this->filterButton_);
        layout->addWidget(header);
        this->updateFilterButton();
        this->signalHolder_.managedConnect(this->events_->filterChanged,
                                           [this] {
                                               this->updateFilterButton();
                                           });

        auto *view = new ChannelView(
            this, split, ChannelView::Context::None,
            sanitizeScrollbackLimit(
                getSettings()->scrollbackSplitLimit.getValue()));
        view->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
        layout->addWidget(view, 1);
        view->setSourceChannel(channel);
        view->setChannel(this->events_);
    }

private:
    void updateFilterButton()
    {
        const int hidden = this->events_->hiddenCategoryCount();
        this->filterButton_->setText(
            hidden == 0 ? u"Filter \u25BE"_s
                        : u"Filter (%1 hidden) \u25BE"_s.arg(hidden));
    }

    std::shared_ptr<ChannelEventsChannel> events_;
    QToolButton *filterButton_ = nullptr;
    pajlada::Signals::SignalHolder signalHolder_;
};

}  // namespace

QWidget *ChannelEventsPopup::createPanel(Kind kind, const ChannelPtr &channel,
                                         Split *split, QWidget *parent)
{
    return new ChannelEventsPanel(kind, channel, split, parent);
}

void ChannelEventsPopup::updateFilterButton()
{
    if (this->filterButton_ == nullptr)
    {
        return;
    }
    const int hidden = this->events_->hiddenCategoryCount();
    this->filterButton_->setText(
        hidden == 0 ? u"Filter \u25BE"_s
                    : u"Filter (%1 hidden) \u25BE"_s.arg(hidden));
}

}  // namespace chatterino
