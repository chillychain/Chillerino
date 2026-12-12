#include "providers/kick/KickChatServer.hpp"

#include "Application.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/recording/ChatRecordingMessage.hpp"
#include "messages/MessageBuilder.hpp"
#include "providers/kick/KickAccount.hpp"
#include "providers/kick/KickApi.hpp"
#include "providers/kick/KickEmotes.hpp"
#include "providers/kick/KickMessageBuilder.hpp"
#include "providers/seventv/eventapi/Dispatch.hpp"
#include "providers/seventv/SeventvEventAPI.hpp"
#include "providers/twitch/ActivityFeed.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "singletons/Settings.hpp"
#include "util/BoostJsonWrap.hpp"
#include "util/PostToThread.hpp"

#include <QPointer>
#include <QRegularExpression>

#include <utility>

namespace {

using namespace Qt::Literals::StringLiterals;

template <typename T>
T stringSwitch(std::string_view )
{
    return {};
}

template <typename T>
T stringSwitch(std::string_view provided, std::string_view match, T &&value,
               auto &&...rest)
{
    if (provided == match)
    {
        return std::forward<T>(value);
    }
    return stringSwitch<T>(provided, std::forward<decltype(rest)>(rest)...);
}

}

namespace chatterino {

namespace {
QString recordingKickText(QString text)
{
    static const QRegularExpression emote(R"(\[emote:\d+:([^\]]+)\])");
    return text.replace(emote, "\\1");
}

void appendRecordedKickEvent(KickChannel *channel, const MessagePtr &message,
                             QJsonObject metadata = {}, QString text = {})
{
    if (!message)
    {
        return;
    }
    recording::deliverLive(
        message,
        [&] {
            return recording::normalizeMessage(*channel, *message, text,
                                               metadata);
        },
        [&] {
            channel->addMessage(message, MessageContext::Original);
        });
}

}

KickChatServer::KickChatServer()
    : liveController_(*this)
{
}

KickChatServer::~KickChatServer() = default;

void KickChatServer::initialize()
{
    this->initializeSeventvEventApi(getApp()->getSeventvEventAPI());
}

std::shared_ptr<KickChannel> KickChatServer::findByRoomID(uint64_t roomID) const
{
    auto it = this->channelsByRoomID.find(roomID);
    if (it != this->channelsByRoomID.end())
    {
        return it->second.lock();
    }
    return nullptr;
}

std::shared_ptr<KickChannel> KickChatServer::findByChannelID(
    uint64_t channelID) const
{
    auto it = this->channelsByChannelID.find(channelID);
    if (it != this->channelsByChannelID.end())
    {
        return it->second.lock();
    }
    return nullptr;
}

std::shared_ptr<KickChannel> KickChatServer::findByUserID(uint64_t userID) const
{
    auto it = this->channelsByUserID.find(userID);
    if (it != this->channelsByUserID.end())
    {
        return it->second.lock();
    }
    return nullptr;
}

std::shared_ptr<KickChannel> KickChatServer::findBySlug(
    const QString &slug) const
{
    QString searchString = slug.toLower();
    if (searchString.startsWith('#'))
    {
        searchString.removeFirst();
    }
    auto it = this->channelsBySlug.find(searchString);
    if (it != this->channelsBySlug.end())
    {
        return it->second.lock();
    }
    return nullptr;
}

void KickChatServer::forEachChannel(FunctionRef<void(KickChannel &channel)> cb)
{
    for (const auto &[id, weak] : this->channelsByRoomID)
    {
        auto chan = weak.lock();
        if (chan)
        {
            cb(*chan);
        }
    }
}

void KickChatServer::forEachSeventvEmoteSet(
    const QString &emoteSetID, FunctionRef<void(KickChannel &channel)> cb)
{
    for (const auto &[id, weak] : this->channelsByRoomID)
    {
        auto chan = weak.lock();
        if (chan && chan->seventvEmoteSetID() == emoteSetID)
        {
            cb(*chan);
        }
    }
}

void KickChatServer::forEachSeventvUser(
    const QString &seventvUserID, FunctionRef<void(KickChannel &channel)> cb)
{
    for (const auto &[id, weak] : this->channelsByRoomID)
    {
        auto chan = weak.lock();
        if (chan && chan->seventvUserID() == seventvUserID)
        {
            cb(*chan);
        }
    }
}

std::shared_ptr<Channel> KickChatServer::getOrCreate(
    const QString &slug, const KickChannel::UserInit &init)
{
    auto lower = slug.toLower();
    if (lower.startsWith(u":kick:"))
    {
        lower = std::move(lower).mid(6);
    }

    auto existing = this->findBySlug(lower);
    if (existing)
    {
        return existing;
    }
    auto chan = std::make_shared<KickChannel>(lower);
    this->channelsBySlug[lower] = chan;
    if (init.roomID != 0)
    {
        this->channelsByRoomID[init.roomID] = chan;
    }
    if (init.channelID != 0)
    {
        this->channelsByChannelID[init.channelID] = chan;
    }
    this->signalHolder_.managedConnect(
        chan->userIDChanged, [this, weak{chan->weakFromThis()}] {
            auto chan = weak.lock();
            if (chan && chan->userID() != 0)
            {
                this->channelsByUserID[chan->userID()] = weak;
                this->liveController_.queueNewChannel(chan->userID());
                getApp()->getSeventvEventAPI()->subscribeKickChannel(
                    QString::number(chan->userID()));
            }
        });
    chan->initialize(init);
    this->loadGlobalEmotesIfNeeded();
    return chan;
}

bool KickChatServer::onAppEvent(uint64_t roomID, uint64_t channelID,
                                std::string_view event, BoostJsonObject data)
{
    using Fn = void (KickChatServer::*)(KickChannel *, BoostJsonObject);
    auto fn = stringSwitch<Fn>(
        event, "ChatMessageEvent", &KickChatServer::onChatMessage,
        "MessageDeletedEvent", &KickChatServer::onMessageDeleted,
        "ChatroomClearEvent", &KickChatServer::onChatroomClear,
        "UserBannedEvent", &KickChatServer::onUserBanned, "UserUnbannedEvent",
        &KickChatServer::onUserUnbanned, "SubscriptionEvent",
        &KickChatServer::onSubscriptionEvent, "GiftedSubscriptionsEvent",
        &KickChatServer::onGiftedSubscriptionEvent, "PinnedMessageCreatedEvent",
        &KickChatServer::onPinnedMessageCreatedEvent,
        "PinnedMessageDeletedEvent",
        &KickChatServer::onPinnedMessageDeletedEvent, "RewardRedeemedEvent",
        &KickChatServer::onRewardRedeemedEvent, "KicksGifted",
        &KickChatServer::onKicksGiftedEvent, "StreamHostEvent",
        &KickChatServer::onStreamHostEvent, "ChatroomUpdatedEvent",
        &KickChatServer::onChatroomUpdatedEvent, "PredictionCreated",
        &KickChatServer::onPredictionEvent, "PredictionUpdated",
        &KickChatServer::onPredictionEvent, "PollUpdateEvent",
        &KickChatServer::onPollUpdateEvent, "PollDeleteEvent",
        &KickChatServer::onPollDeleteEvent,

        "KicksLeaderboardUpdated", &KickChatServer::onKnownIgnoredMessage,
        "GiftsLeaderboardUpdated", &KickChatServer::onKnownIgnoredMessage,

        "ChannelSubscriptionEvent", &KickChatServer::onKnownIgnoredMessage,
        "LuckyUsersWhoGotGiftSubscriptionsEvent",
        &KickChatServer::onKnownIgnoredMessage,

        "StreamHostedEvent", &KickChatServer::onKnownIgnoredMessage,

        "ChatMessageSentEvent", &KickChatServer::onKnownIgnoredMessage);

    if (!fn)
    {
        return false;
    }

    std::shared_ptr<KickChannel> channel;
    if (roomID != 0)
    {
        channel = this->findByRoomID(roomID);
    }
    else
    {
        channel = this->findByChannelID(channelID);
    }

    if (!channel)
    {
        qCWarning(chatterinoKick)
            << "No channel found for room" << roomID << "channel" << channelID;
        return true;
    }

    (this->*fn)(channel.get(), data);
    return true;
}

void KickChatServer::onChatMessage(KickChannel *channel, BoostJsonObject data)
{
    auto [msg, highlight] = KickMessageBuilder::makeChatMessage(channel, data);
    if (msg)
    {
        channel->applySimilarityFilters(msg);

        if (!msg->flags.has(MessageFlag::Similar) ||
            (!getSettings()->hideSimilar &&
             getSettings()->shownSimilarTriggerHighlights))
        {
            MessageBuilder::triggerHighlights(channel, msg, highlight);
        }

        const auto highlighted = msg->flags.has(MessageFlag::Highlighted);
        const auto showInMentions = msg->flags.has(MessageFlag::ShowInMentions);

        if (highlighted && showInMentions)
        {

            getApp()->getTwitch()->getMentionsChannel()->addMessage(
                msg, MessageContext::Original);
        }
        recording::deliverLive(
            msg,
            [&] {
                const auto original = data["content"].toQString();
                auto record = recording::normalizeMessage(
                    *channel, *msg, recordingKickText(original),
                    {{"originalContent", original}});
                auto author = record.value("author").toObject();
                author.insert("displayName",
                              data["sender"]["username"].toQString());
                author.insert("id",
                              QString::number(data["sender"]["id"].toUint64()));
                record.insert("author", author);
                return record;
            },
            [&] {
                channel->addMessage(msg, MessageContext::Original);
            });
    }
}

void KickChatServer::onUserBanned(KickChannel *channel, BoostJsonObject data)
{
    recording::publicEvent(
        *channel,
        {{"kind", "userTimedOut"},
         {"targetUserId", QString::number(data["user"]["id"].toUint64())},
         {"targetUser", data["user"]["username"].toQString()},
         {"durationMinutes", static_cast<qint64>(data["duration"].toInt64())},
         {"text", "User banned or timed out"}});
    auto now = QDateTime::currentDateTime();
    auto msg = KickMessageBuilder::makeTimeoutMessage(channel, now, data);
    if (msg)
    {
        channel->addOrReplaceTimeout(msg, now);
    }
    auto duration = data["duration"].toInt64();
    auto cur = getApp()->getAccounts()->kick.current();
    if (!cur->isAnonymous() && duration > 0)
    {
        auto userID = data["user"]["id"].toUint64();
        if (cur->userID() == userID)
        {
            channel->setSendWait(std::chrono::minutes{duration});
        }
    }
}

void KickChatServer::onUserUnbanned(KickChannel *channel, BoostJsonObject data)
{
    recording::publicEvent(
        *channel,
        {{"kind", "userUnbanned"},
         {"targetUserId", QString::number(data["user"]["id"].toUint64())},
         {"targetUser", data["user"]["username"].toQString()},
         {"text", "User unbanned"}});
    auto msg = KickMessageBuilder::makeUntimeoutMessage(channel, data);
    if (msg)
    {
        channel->addMessage(msg, MessageContext::Original);
    }

    auto cur = getApp()->getAccounts()->kick.current();
    if (!cur->isAnonymous())
    {
        auto userID = data["user"]["id"].toUint64();
        if (cur->userID() == userID)
        {
            channel->setSendWait(std::chrono::seconds{0});
        }
    }
}

void KickChatServer::onMessageDeleted(KickChannel *channel,
                                      BoostJsonObject data)
{
    auto messageID = data["message"]["id"].toQString();
    recording::publicEvent(*channel, {{"kind", "messageDeleted"},
                                     {"id", "delete:" + messageID},
                                     {"targetMessageId", messageID},
                                     {"text", "Message deleted"}});
    auto msg = channel->findMessageByID(messageID);
    if (!msg)
    {
        return;
    }

    msg->flags.set(MessageFlag::Disabled, MessageFlag::InvalidReplyTarget);
    if (!getSettings()->hideDeletionActions)
    {
        channel->addMessage(MessageBuilder::makeDeletionMessageFromIRC(msg),
                            MessageContext::Original);
    }
}

void KickChatServer::onChatroomClear(KickChannel *channel,
                                     BoostJsonObject )
{
    recording::publicEvent(*channel,
                           {{"kind", "chatCleared"}, {"text", "Chat cleared"}});
    auto now = QDateTime::currentDateTime();
    auto clear =
        KickMessageBuilder::makeClearChatMessage(now, {}, channel->getName());
    clear->platform = MessagePlatform::Kick;
    channel->disableAllMessages();
    channel->addOrReplaceClearChat(clear, now);
}

void KickChatServer::onPinnedMessageCreatedEvent(KickChannel *channel,
                                                 BoostJsonObject data)
{
    appendRecordedKickEvent(
        channel, KickMessageBuilder::makePinnedMessage(channel, data),
        {{"kind", "messagePinned"}});

    // Chillerino: also show it in the pinned message banner
    auto json = data["message"].toObject();
    TwitchChannel::PinnedMessage pin;
    pin.messageId = json["id"].toQString();
    pin.pinId = u"kick:"_s + pin.messageId;
    pin.text = json["content"].toQString();
    pin.authorId = QString::number(json["sender"]["id"].toUint64());
    pin.authorLogin = json["sender"]["slug"].toQString();
    pin.authorName = json["sender"]["username"].toQString();
    if (pin.authorLogin.isEmpty())
    {
        pin.authorLogin = pin.authorName.toLower();
    }
    pin.authorColor = json["sender"]["identity"]["color"].toQString();
    pin.pinnerName = data["pinnedBy"]["username"].toQString();
    pin.pinnerLogin = data["pinnedBy"]["slug"].toQString();
    pin.pinnedAt = QDateTime::currentDateTimeUtc();
    // Kick sends the duration in seconds, sometimes as a string
    auto durationValue = data["duration"];
    auto duration = durationValue.toInt64();
    if (duration <= 0)
    {
        duration = durationValue.toQString().toLongLong();
    }
    if (duration > 0)
    {
        pin.endsAt = pin.pinnedAt->addSecs(duration);
    }

    MessagePtr message = channel->findMessageByID(pin.messageId);
    if (!message)
    {
        message = KickMessageBuilder::makeChatMessage(channel, json).first;
    }
    channel->setBannerPin(std::move(pin), std::move(message));
}

void KickChatServer::onPinnedMessageDeletedEvent(KickChannel *channel,
                                                 BoostJsonObject )
{
    channel->clearBannerPin();
    channel->addSystemMessage(u"The pinned message was unpinned."_s);
    recording::publicEvent(
        *channel, {{"kind", "messageUnpinned"}, {"text", "Message unpinned"}});
}

void KickChatServer::onStreamHostEvent(KickChannel *channel,
                                       BoostJsonObject data)
{
    auto msg = KickMessageBuilder::makeHostMessage(channel, data);
    appendRecordedKickEvent(channel, msg, {{"kind", "streamHosted"}});
    activityfeed::addPlatformEvent(*channel, msg,
                                   activityfeed::EventType::Raid);
}

void KickChatServer::onSubscriptionEvent(KickChannel *channel,
                                         BoostJsonObject data)
{
    auto [first, second, alert] =
        KickMessageBuilder::makeSubscriptionMessage(channel, data);
    if (first)
    {
        MessageBuilder::triggerHighlights(channel, first, alert);
        appendRecordedKickEvent(
            channel, first,
            {{"kind", "subscriptionMessage"},
             {"months", static_cast<qint64>(data["months"].toInt64())}},
            recordingKickText(data["custom_message"].toQString()));
    }
    appendRecordedKickEvent(
        channel, second,
        {{"kind", "subscription"},
         {"months", static_cast<qint64>(data["months"].toInt64())}});
    activityfeed::addPlatformEvent(*channel, second,
                                   activityfeed::EventType::Sub);
}

void KickChatServer::onGiftedSubscriptionEvent(KickChannel *channel,
                                               BoostJsonObject data)
{
    auto msg = KickMessageBuilder::makeGiftedSubscriptionMessage(channel, data);
    if (msg)
    {
        appendRecordedKickEvent(
            channel, msg,
            {{"kind", "giftedSubscriptions"},
             {"giftCount",
              static_cast<double>(data["gifted_usernames"].toArray().size())},
             {"totalGifts",
              static_cast<double>(data["gifter_total"].toUint64())}});
        activityfeed::addPlatformEvent(*channel, msg,
                                       activityfeed::EventType::GiftSub);
    }
}

void KickChatServer::onRewardRedeemedEvent(KickChannel *channel,
                                           BoostJsonObject data)
{
    auto msg = KickMessageBuilder::makeRewardRedeemedMessage(channel, data);
    if (msg)
    {
        const auto input = recordingKickText(data["user_input"].toQString());
        appendRecordedKickEvent(
            channel, msg,
            {{"kind", "rewardRedeemed"},
             {"reward", data["reward_title"].toQString()},
             {"userInput", input}},
            msg->messageText + (input.isEmpty() ? QString{} : ": " + input));
        activityfeed::addPlatformEvent(*channel, msg,
                                       activityfeed::EventType::Redemption);
    }
}

void KickChatServer::onKicksGiftedEvent(KickChannel *channel,
                                        BoostJsonObject data)
{
    auto msg = KickMessageBuilder::makeKicksGiftedMessage(channel, data);
    if (msg)
    {
        const auto input = recordingKickText(data["message"].toQString());
        appendRecordedKickEvent(
            channel, msg,
            {{"kind", "kicksGifted"},
             {"gift", data["gift"]["name"].toQString()},
             {"kicks", static_cast<double>(data["gift"]["amount"].toUint64())},
             {"userInput", input}},
            msg->messageText + (input.isEmpty() ? QString{} : ": " + input));
        activityfeed::addPlatformEvent(
            *channel, msg, activityfeed::EventType::Paid,
            static_cast<double>(data["gift"]["amount"].toUint64()));
    }
}

void KickChatServer::onChatroomUpdatedEvent(KickChannel *channel,
                                            BoostJsonObject data)
{
    KickChannel::RoomModes newMode{
        .subscribersMode = data["subscribers_mode"]["enabled"].toBool(),
        .emotesMode = data["emotes_mode"]["enabled"].toBool(),
    };
    auto slowMode = data["slow_mode"].toObject();
    if (slowMode["enabled"].toBool())
    {
        newMode.slowModeDuration =
            std::chrono::seconds{slowMode["message_interval"].toInt64()};
    }
    auto followersMode = data["followers_mode"].toObject();
    if (followersMode["enabled"].toBool())
    {
        newMode.followersModeDuration =
            std::chrono::minutes{followersMode["min_duration"].toInt64()};
    }

    const auto &oldMode = channel->roomModes();

    if (newMode.subscribersMode != oldMode.subscribersMode)
    {
        channel->addMessage(KickMessageBuilder::makeRoomModeMessage(
                                channel, u"Subscribers"_s,
                                newMode.subscribersMode, std::nullopt),
                            MessageContext::Original);
    }
    if (newMode.emotesMode != oldMode.emotesMode)
    {
        channel->addMessage(
            KickMessageBuilder::makeRoomModeMessage(
                channel, u"Emote-only"_s, newMode.emotesMode, std::nullopt),
            MessageContext::Original);
    }
    if (newMode.slowModeDuration != oldMode.slowModeDuration)
    {
        channel->addMessage(
            KickMessageBuilder::makeRoomModeMessage(
                channel, u"Slow"_s, newMode.slowModeDuration.has_value(),
                newMode.slowModeDuration),
            MessageContext::Original);
    }
    if (newMode.followersModeDuration != oldMode.followersModeDuration)
    {
        channel->addMessage(KickMessageBuilder::makeRoomModeMessage(
                                channel, u"Followers-only"_s,
                                newMode.followersModeDuration.has_value(),
                                newMode.followersModeDuration),
                            MessageContext::Original);
    }

    channel->updateRoomModes(newMode);
}

void KickChatServer::onKnownIgnoredMessage(KickChannel * ,
                                           BoostJsonObject )
{

}

void KickChatServer::onPredictionEvent(KickChannel *channel,
                                       BoostJsonObject data)
{
    auto json = data["prediction"].toObject();
    TwitchChannel::PredictionEvent prediction;
    prediction.id = json["id"].toQString();
    if (prediction.id.isEmpty())
    {
        qCWarning(chatterinoKick) << "Failed to parse prediction event";
        return;
    }
    prediction.title = json["title"].toQString();
    auto state = json["state"].toQString().toUpper();
    // Kick spells it with two Ls, Twitch with one
    prediction.status = state == u"CANCELLED" ? u"CANCELED"_s : state;
    prediction.predictionWindowSeconds =
        static_cast<int>(json["duration"].toInt64());
    prediction.createdAt = QDateTime::fromString(json["created_at"].toQString(),
                                                 Qt::ISODateWithMs);
    auto updatedAt = QDateTime::fromString(json["updated_at"].toQString(),
                                           Qt::ISODateWithMs);
    auto lockedAt =
        QDateTime::fromString(json["locked_at"].toQString(), Qt::ISODateWithMs);
    if (lockedAt.isValid())
    {
        prediction.lockedAt = lockedAt;
    }
    prediction.winningOutcomeId = json["winning_outcome_id"].toQString();

    for (auto value : json["outcomes"].toArray())
    {
        auto outcome = value.toObject();
        TwitchChannel::PredictionOutcome parsed;
        parsed.id = outcome["id"].toQString();
        parsed.title = outcome["title"].toQString();
        parsed.totalPoints =
            static_cast<qlonglong>(outcome["total_vote_amount"].toUint64());
        parsed.totalUsers = static_cast<int>(outcome["vote_count"].toUint64());
        prediction.outcomes.push_back(std::move(parsed));
    }
    if (prediction.outcomes.empty())
    {
        qCWarning(chatterinoKick) << "Prediction event without outcomes";
        return;
    }
    // Like Twitch: blue and pink for two outcomes, otherwise all blue
    for (size_t i = 0; i < prediction.outcomes.size(); ++i)
    {
        prediction.outcomes[i].color =
            prediction.outcomes.size() == 2 && i == 1 ? u"PINK"_s : u"BLUE"_s;
    }

    // How long the banner stays: a while after voting closes, and briefly
    // once it's resolved or cancelled
    QDateTime hideAt;
    const auto now = QDateTime::currentDateTimeUtc();
    if (prediction.status == u"ACTIVE")
    {
        if (prediction.createdAt.isValid() &&
            prediction.predictionWindowSeconds > 0)
        {
            hideAt = prediction.createdAt.addSecs(
                prediction.predictionWindowSeconds + 15 * 60);
        }
    }
    else if (prediction.status == u"LOCKED")
    {
        hideAt = (lockedAt.isValid()    ? lockedAt
                  : updatedAt.isValid() ? updatedAt
                                        : now)
                     .addSecs(15 * 60);
    }
    else
    {
        hideAt = (updatedAt.isValid() ? updatedAt : now).addSecs(30);
        if (hideAt < now)
        {
            hideAt = now.addSecs(30);
        }
    }

    channel->setBannerPrediction(std::move(prediction), hideAt);
}

void KickChatServer::onPollUpdateEvent(KickChannel *channel,
                                       BoostJsonObject data)
{
    auto json = data["poll"].toObject();
    TwitchChannel::PollEvent poll;
    poll.title = json["title"].toQString();
    poll.durationSeconds = static_cast<int>(json["duration"].toInt64());
    // Seconds left. Older events leave it out: then work it out from the
    // poll we already show, or count the whole duration
    int64_t remaining = json["remaining"].toInt64(-1);
    const auto resultSeconds =
        std::max<int64_t>(json["result_display_duration"].toInt64(), 15);
    const auto now = QDateTime::currentDateTimeUtc();

    QStringList labels;
    for (auto value : json["options"].toArray())
    {
        auto option = value.toObject();
        TwitchChannel::PollChoice choice;
        choice.id = QString::number(option["id"].toInt64());
        choice.title = option["label"].toQString();
        choice.totalVotes = static_cast<int>(option["votes"].toInt64());
        choice.freeVotes = choice.totalVotes;
        poll.totalVotes += choice.totalVotes;
        labels.append(choice.title);
        poll.choices.push_back(std::move(choice));
    }
    if (poll.choices.empty())
    {
        qCWarning(chatterinoKick) << "Poll event without options";
        return;
    }

    // Kick doesn't give polls an ID, so the question and options stand in
    poll.id = u"kick:"_s + poll.title + u'|' + labels.join(u'|');

    // Keep the start time of a poll we already know, so the age and timer
    // don't jump on every vote
    const auto &current = channel->bannerState().poll;
    if (current && current->id == poll.id && current->createdAt.isValid())
    {
        poll.createdAt = current->createdAt;
    }
    else if (poll.durationSeconds > 0 && remaining >= 0)
    {
        poll.createdAt = now.addSecs(
            -(poll.durationSeconds - std::max<int64_t>(remaining, 0)));
    }
    else
    {
        poll.createdAt = now;
    }

    if (remaining < 0)
    {
        remaining =
            poll.durationSeconds > 0
                ? std::max<int64_t>(
                      now.secsTo(poll.createdAt.addSecs(poll.durationSeconds)),
                      0)
                : 0;
    }

    QDateTime hideAt;
    if (remaining > 0)
    {
        poll.status = u"ACTIVE"_s;
        poll.endsAt = now.addSecs(remaining);
        poll.remainingDurationMilliseconds = static_cast<int>(remaining * 1000);
        hideAt = poll.endsAt->addSecs(resultSeconds);
    }
    else
    {
        poll.status = u"COMPLETED"_s;
        hideAt = now.addSecs(resultSeconds);
    }

    channel->setBannerPoll(std::move(poll), hideAt);
}

void KickChatServer::onPollDeleteEvent(KickChannel *channel,
                                       BoostJsonObject /*data*/)
{
    channel->clearBannerPoll();
}

void KickChatServer::onJoin(uint64_t roomID) const
{
    auto existing = this->findByRoomID(roomID);
    if (!existing)
    {
        qCWarning(chatterinoKick) << "No channel found for room" << roomID;
        return;
    }
    existing->addSystemMessage("joined", MessageFlag::ConnectionNotice);
    recording::publicEvent(*existing,
                           {{"kind", "connected"}, {"text", "Chat connected"}});
}

std::shared_ptr<const EmoteMap> KickChatServer::globalEmotes() const
{
    if (!this->globalEmotes_)
    {
        return EMPTY_EMOTE_MAP;
    }
    return this->globalEmotes_;
}

void KickChatServer::loadGlobalEmotesIfNeeded()
{
    if (this->globalEmotes_ || this->loadingGlobalEmotes_)
    {
        return;
    }
    this->loadingGlobalEmotes_ = true;
    KickApi::privateEmotesInChannel(
        u"kick"_s,
        [self = QPointer(this)](
            const ExpectedStr<std::vector<KickPrivateEmoteSetInfo>> &res) {
            if (!self)
            {
                return;
            }
            self->loadingGlobalEmotes_ = false;
            if (!res)
            {
                qCWarning(chatterinoKick)
                    << "Failed to fetch global emotes:" << res.error();
                self->globalEmotes_ = EMPTY_EMOTE_MAP;
                return;
            }
            auto emotes = std::make_shared<EmoteMap>();
            for (const auto &set : *res)
            {
                if (set.userID)
                {
                    continue;
                }
                for (const auto &emoteInfo : set.emotes)
                {
                    if (emoteInfo.subscribersOnly)
                    {
                        continue;
                    }
                    auto id = QString::number(emoteInfo.emoteID);
                    auto emote = KickEmotes::emoteForID(id, emoteInfo.name);
                    (*emotes)[emote->name] = emote;
                }
            }
            self->globalEmotes_ = std::move(emotes);
            qCDebug(chatterinoKick)
                << "Loaded" << self->globalEmotes_->size() << "global emotes";
        });
}

void KickChatServer::registerRoomID(uint64_t roomID, uint64_t channelID,
                                    std::weak_ptr<KickChannel> chan)
{
    this->channelsByRoomID[roomID] = chan;
    this->channelsByChannelID[channelID] = std::move(chan);
}

void KickChatServer::initializeSeventvEventApi(SeventvEventAPI *api)
{
    if (!api)
    {
        return;
    }

    this->signalHolder_.managedConnect(
        api->signals_.emoteAdded, [&](const auto &data) {
            postToThread(
                [this, data] {
                    this->forEachSeventvEmoteSet(data.emoteSetID,
                                                 [data](KickChannel &chan) {
                                                     chan.addSeventvEmote(data);
                                                 });
                },
                this);
        });
    this->signalHolder_.managedConnect(
        api->signals_.emoteUpdated, [&](const auto &data) {
            postToThread(
                [this, data] {
                    this->forEachSeventvEmoteSet(
                        data.emoteSetID, [data](KickChannel &chan) {
                            chan.updateSeventvEmote(data);
                        });
                },
                this);
        });
    this->signalHolder_.managedConnect(
        api->signals_.emoteRemoved, [&](const auto &data) {
            postToThread(
                [this, data] {
                    this->forEachSeventvEmoteSet(
                        data.emoteSetID, [data](KickChannel &chan) {
                            chan.removeSeventvEmote(data);
                        });
                },
                this);
        });
    this->signalHolder_.managedConnect(
        api->signals_.userUpdated, [&](const auto &data) {
            this->forEachSeventvUser(data.userID, [data](KickChannel &chan) {
                chan.updateSeventvUser(data);
            });
        });
    this->signalHolder_.managedConnect(
        api->signals_.personalEmoteSetAdded,
        [&](const seventv::eventapi::PersonalEmoteSetAdded &data) {
            QVarLengthArray<QString, 1> names;
            for (const auto &user : data.connections)
            {
                if (const auto *u =
                        std::get_if<seventv::eventapi::KickUser>(&user))
                {
                    names.emplace_back(u->userName);
                }
            }
            if (names.empty())
            {
                return;
            }

            postToThread(
                [this, emoteSet = data.emoteSet, names{std::move(names)}] {
                    this->forEachChannel([&](auto &chan) {
                        for (const auto &name : names)
                        {
                            chan.upsertPersonalSeventvEmotes(name, emoteSet);
                        }
                    });
                },
                this);
        });
}

}
