// SPDX-FileCopyrightText: 2017 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "providers/twitch/TwitchChannel.hpp"

#include "Application.hpp"
#include "common/Common.hpp"
#include "common/Env.hpp"
#include "common/Literals.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/emotes/EmoteController.hpp"
#include "controllers/notifications/NotificationController.hpp"
#include "controllers/twitch/LiveController.hpp"
#include "debug/AssertInGuiThread.hpp"
#include "messages/Emote.hpp"
#include "messages/Image.hpp"
#include "messages/Link.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageElement.hpp"
#include "messages/MessageThread.hpp"
#include "providers/bttv/BttvEmotes.hpp"
#include "providers/bttv/BttvLiveUpdates.hpp"
#include "providers/bttv/liveupdates/BttvLiveUpdateMessages.hpp"
#include "providers/colors/ColorProvider.hpp"
#include "providers/emoji/Emojis.hpp"
#include "providers/ffz/FfzBadges.hpp"
#include "providers/ffz/FfzEmotes.hpp"
#include "providers/moltorino/MoltorinoAuth.hpp"
#include "providers/recentmessages/Api.hpp"
#include "providers/seventv/eventapi/Dispatch.hpp"
#include "providers/seventv/SeventvAPI.hpp"
#include "providers/seventv/SeventvEmotes.hpp"
#include "providers/seventv/SeventvEventAPI.hpp"
#include "providers/twitch/ActivityFeed.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/api/TwitchGql.hpp"
#include "providers/twitch/ChannelPointReward.hpp"
#include "providers/twitch/eventsub/Controller.hpp"
#include "providers/twitch/IrcMessageHandler.hpp"
#include "providers/twitch/PubSubManager.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchCommon.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "providers/twitch/TwitchUsers.hpp"
#include "singletons/Settings.hpp"
#include "singletons/StreamerMode.hpp"
#include "singletons/Toasts.hpp"
#include "singletons/WindowManager.hpp"
#include "util/FormatTime.hpp"
#include "util/Helpers.hpp"
#include "util/ModActionHistory.hpp"
#include "util/PostToThread.hpp"
#include "util/QStringHash.hpp"
#include "util/VectorMessageSink.hpp"
#include "widgets/dialogs/SettingsDialog.hpp"
#include "widgets/Window.hpp"

#include <IrcConnection>
#include <QCoreApplication>
#include <QDataStream>
#include <QDateTime>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLocale>
#include <QStringBuilder>
#include <QThread>
#include <QTimer>
#include <QUrlQuery>
#include <rapidjson/document.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <mutex>

namespace chatterino {

using namespace literals;
using namespace std::chrono_literals;

namespace detail {

bool isUnknownCommand(const QString &text)
{
    static QRegularExpression isUnknownCommand(
        R"(^(?:\.(?!\.|$)|\/)(?!me(?:\s|$)|\s))",
        QRegularExpression::CaseInsensitiveOption);

    auto match = isUnknownCommand.match(text);

    return match.hasMatch();
}

}  // namespace detail

using detail::isUnknownCommand;

namespace {
const QString MAGIC_MESSAGE_SUFFIX = u" \u034f"_s;
constexpr int CLIP_CREATION_COOLDOWN = 5000;
// From Twitch docs - expected size for a badge (1x)
constexpr QSize BASE_BADGE_SIZE(18, 18);
constexpr qint64 CHANNEL_POINTS_MIN_REFRESH_INTERVAL_MS = 10'000;
constexpr qint64 CHANNEL_POINTS_STALE_AFTER_MS = 120'000;
constexpr qint64 PREDICTION_MIN_REFRESH_INTERVAL_MS = 10'000;
constexpr qint64 PREDICTION_STALE_AFTER_MS = 120'000;
constexpr qint64 POLL_MIN_REFRESH_INTERVAL_MS = 10'000;
constexpr qint64 POLL_STALE_AFTER_MS = 120'000;
constexpr qint64 CHAT_WARNING_MIN_REFRESH_INTERVAL_MS = 15'000;
constexpr qint64 CHAT_WARNING_STALE_AFTER_MS = 120'000;
constexpr qint64 CHAT_WARNING_AUTH_PROMPT_COOLDOWN_MS = 30'000;
constexpr qint64 LEAD_MOD_RETRY_INTERVAL_MS = 30'000;
constexpr qint64 FOLLOWING_STATUS_RETRY_INTERVAL_MS = 30'000;
constexpr qint64 FOLLOWING_STATUS_CACHE_MS = 10 * 60'000;
constexpr qsizetype FOLLOWING_STATUS_CACHE_LIMIT = 500;
constexpr qint64 PINNED_MESSAGE_REFRESH_INTERVAL_MS = 5 * 60'000;
constexpr qint64 LOCALLY_CLEARED_RAID_SUPPRESSION_MS = 120'000;
const QString CLIPS_LINK("https://clips.twitch.tv/%1");
const QString CLIPS_FAILURE_CLIPS_UNAVAILABLE_TEXT(
    "Failed to create a clip - clips are temporarily unavailable: %1");

QString nativePinErrorText(const QString &action, HelixPinMessageError error,
                           QString message)
{
    if (message.trimmed().isEmpty())
    {
        message = QStringLiteral("Twitch returned no additional details.");
    }

    switch (error)
    {
        case HelixPinMessageError::InvalidParameter:
            return QStringLiteral("Twitch rejected the %1 request: %2")
                .arg(action, message);
        case HelixPinMessageError::MissingScope:
            return QStringLiteral(
                       "Your Twitch login is missing permission to %1. "
                       "Reconnect the account in Settings -> Accounts.")
                .arg(action);
        case HelixPinMessageError::Forbidden:
            return QStringLiteral(
                       "You must be the broadcaster or a moderator to %1 in "
                       "this channel.")
                .arg(action);
        case HelixPinMessageError::NotFound:
            return QStringLiteral(
                "Twitch could not find that message or pin. It may "
                "have been removed or replaced.");
        case HelixPinMessageError::Conflict:
            return QStringLiteral("Twitch could not %1 because the pinned "
                                  "message changed. Try again.")
                .arg(action);
        case HelixPinMessageError::RateLimited:
            return QStringLiteral(
                "Twitch is rate limiting pin actions. Wait a moment and try "
                "again.");
        case HelixPinMessageError::Forwarded:
            return message;
        case HelixPinMessageError::Unknown:
        default:
            return QStringLiteral("Could not %1: %2").arg(action, message);
    }
}

std::optional<std::chrono::seconds> nativePinDuration(int durationSeconds)
{
    if (durationSeconds <= 0)
    {
        return std::nullopt;
    }
    return std::chrono::seconds(durationSeconds);
}

bool mergeMissingPredictionParticipation(
    TwitchChannel::PredictionEvent &prediction,
    const TwitchChannel::PredictionEvent &details)
{
    if (prediction.selfPoints > 0 || details.selfPoints <= 0 ||
        details.selfOutcomeId.isEmpty())
    {
        return false;
    }
    prediction.selfPoints = details.selfPoints;
    prediction.selfOutcomeId = details.selfOutcomeId;
    return true;
}

void mergeMissingPollDetails(TwitchChannel::PollEvent &poll,
                             const TwitchChannel::PollEvent &details)
{
    if (!poll.channelPointsVotingEnabled && details.channelPointsVotingEnabled)
    {
        poll.channelPointsVotingEnabled = true;
        poll.pointsPerVote = details.pointsPerVote;
    }
    else if (poll.channelPointsVotingEnabled && poll.pointsPerVote <= 0 &&
             details.pointsPerVote > 0)
    {
        poll.pointsPerVote = details.pointsPerVote;
    }

    if (poll.selfVotes.empty())
    {
        poll.selfVotes = details.selfVotes;
    }
    if (poll.currentUserId.isEmpty())
    {
        poll.currentUserId = details.currentUserId;
    }
    if (!poll.createdAt.isValid())
    {
        poll.createdAt = details.createdAt;
    }
    if (!poll.endsAt && details.endsAt)
    {
        poll.endsAt = details.endsAt;
    }
    if (poll.createdByName.isEmpty())
    {
        poll.createdByName = details.createdByName;
    }
}

std::shared_ptr<const CheerEmoteSet> cachedCheerEmoteSet(
    const HelixCheermoteSet &set)
{
    QByteArray key;
    QDataStream stream(&key, QIODevice::WriteOnly);
    stream << set.prefix << static_cast<quint64>(set.tiers.size());
    for (const auto &tier : set.tiers)
    {
        stream << tier.id << tier.color << tier.minBits
               << tier.darkAnimated.imageURL1x.string
               << tier.darkAnimated.imageURL2x.string
               << tier.darkAnimated.imageURL4x.string
               << tier.darkStatic.imageURL1x.string
               << tier.darkStatic.imageURL2x.string
               << tier.darkStatic.imageURL4x.string;
    }

    static std::mutex mutex;
    static QHash<QByteArray, std::weak_ptr<const CheerEmoteSet>> cache;
    static size_t newEntriesSinceSweep = 0;
    std::lock_guard lock(mutex);
    if (const auto it = cache.constFind(key); it != cache.cend())
    {
        if (auto existing = it.value().lock())
        {
            return existing;
        }
    }
    if (++newEntriesSinceSweep >= 64)
    {
        newEntriesSinceSweep = 0;
        for (auto it = cache.begin(); it != cache.end();)
        {
            if (it.value().expired())
            {
                it = cache.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    auto cheerEmoteSet = std::make_shared<CheerEmoteSet>();
    cheerEmoteSet->regex = QRegularExpression(
        "^" + QRegularExpression::escape(set.prefix) + "([1-9][0-9]*)$",
        QRegularExpression::CaseInsensitiveOption);

    cheerEmoteSet->cheerEmotes.reserve(set.tiers.size());
    for (const auto &tier : set.tiers)
    {
        CheerEmote cheerEmote;

        cheerEmote.color = QColor(tier.color);
        cheerEmote.minBits = tier.minBits;
        cheerEmote.regex = cheerEmoteSet->regex;

        // TODO(pajlada): We currently hardcode dark here :|
        // We will continue to do so for now since we haven't had to
        // solve that anywhere else

        // Combine the prefix (e.g. BibleThump) with the tier (1, 100 etc.)
        auto emoteTooltip = set.prefix + tier.id + "<br>Twitch Cheer Emote";
        auto makeImageSet = [](const HelixCheermoteImage &image) {
            return ImageSet{
                Image::fromUrl(image.imageURL1x, 1.0, BASE_BADGE_SIZE),
                Image::fromUrl(image.imageURL2x, 0.5, BASE_BADGE_SIZE * 2),
                Image::fromUrl(image.imageURL4x, 0.25, BASE_BADGE_SIZE * 4),
            };
        };
        cheerEmote.animatedEmote = std::make_shared<Emote>(Emote{
            .name = EmoteName{u"cheer emote"_s},
            .images = makeImageSet(tier.darkAnimated),
            .tooltip = Tooltip{emoteTooltip},
            .homePage = Url{},
        });
        cheerEmote.staticEmote = std::make_shared<Emote>(Emote{
            .name = EmoteName{u"cheer emote"_s},
            .images = makeImageSet(tier.darkStatic),
            .tooltip = Tooltip{emoteTooltip},
            .homePage = Url{},
        });

        cheerEmoteSet->cheerEmotes.emplace_back(std::move(cheerEmote));
    }

    // Sort cheermotes by cost
    std::sort(cheerEmoteSet->cheerEmotes.begin(),
              cheerEmoteSet->cheerEmotes.end(),
              [](const auto &lhs, const auto &rhs) {
                  return lhs.minBits > rhs.minBits;
              });

    cache.insert(std::move(key), cheerEmoteSet);
    return cheerEmoteSet;
}

struct FollowingStatusCacheEntry {
    bool following = false;
    QDateTime checkedAt;
};

QHash<QString, FollowingStatusCacheEntry> &followingStatusCache()
{
    static QHash<QString, FollowingStatusCacheEntry> cache;
    return cache;
}

QString followingStatusCacheKey(const QString &accountID,
                                const QString &targetID)
{
    return accountID + u':' + targetID;
}

QString duplicateBypassSuffix(int nonce)
{
    const auto tagCodePoint =
        static_cast<char32_t>(0xE0000 + std::clamp(nonce, 1, 0x7F));
    return MAGIC_MESSAGE_SUFFIX + QString::fromUcs4(&tagCodePoint, 1);
}

QString helixSendMessageErrorText(HelixSendMessageError error, QString message)
{
    if (message.isEmpty())
    {
        message = "(empty message)";
    }

    switch (error)
    {
        case HelixSendMessageError::MissingText:
            return "You can't send an empty message.";
        case HelixSendMessageError::BadRequest:
            return "Failed to send message: " + message;
        case HelixSendMessageError::Forbidden:
            return "You are not allowed to send messages in this channel.";
        case HelixSendMessageError::MessageTooLarge:
            return "Your message was too long.";
        case HelixSendMessageError::UserMissingScope:
            return "Missing required scope. Re-login with your account and "
                   "try again.";
        case HelixSendMessageError::Forwarded:
            return message;
        case HelixSendMessageError::Unknown:
        default:
            return "Unknown error: " + message;
    }
}
const QString CLIPS_FAILURE_CLIPS_DISABLED_TEXT(
    "Failed to create a clip - the streamer has clips disabled in their "
    "channel.");
const QString CLIPS_FAILURE_CLIPS_RESTRICTED_TEXT(
    "Failed to create a clip - the streamer has restricted clip creation "
    "to subscribers, or followers of an unknown duration.");
const QString CLIPS_FAILURE_CLIPS_RESTRICTED_CATEGORY_TEXT(
    "Failed to create a clip - the streamer has disabled clips while in "
    "this category.");
const QString CLIPS_FAILURE_NOT_AUTHENTICATED_TEXT(
    "Failed to create a clip - you need to re-authenticate.");
const QString CLIPS_FAILURE_UNKNOWN_ERROR_TEXT("Failed to create a clip: %1");
const QString LOGIN_PROMPT_TEXT("Click here to add your account again.");
const Link ACCOUNTS_LINK(Link::OpenAccountsPage, QString());

struct BotBadgeSendConfig {
    QString appToken;
    QString clientId;
    QString senderID;

    bool isValid() const
    {
        return !this->appToken.isEmpty() && !this->clientId.isEmpty() &&
               !this->senderID.isEmpty();
    }
};

BotBadgeSendConfig getBotBadgeSendConfig()
{
    const auto &settings = *getSettings();

    return {
        settings.botBadgeAppAccessToken.getValue().trimmed(),
        settings.botBadgeClientID.getValue().trimmed(),
        settings.botBadgeUserID.getValue().trimmed(),
    };
}

bool shouldUseBotBadgeForSelectedAccount()
{
    const auto &settings = *getSettings();
    if (!settings.botBadgeAlwaysUse)
    {
        return false;
    }

    if (settings.botBadgeOverrideAllAccounts)
    {
        return true;
    }

    const auto botUserID = settings.botBadgeUserID.getValue().trimmed();
    const auto currentAccount = getApp()->getAccounts()->twitch.getCurrent();
    return currentAccount != nullptr && !botUserID.isEmpty() &&
           currentAccount->getUserId() == botUserID;
}

bool selectedAccountIsBotBadgeSender(const QString &senderID)
{
    const auto currentAccount = getApp()->getAccounts()->twitch.getCurrent();
    return currentAccount != nullptr && !senderID.isEmpty() &&
           currentAccount->getUserId() == senderID;
}

bool authTokenBelongsToChannel(const MoltorinoAuthToken &auth,
                               const TwitchChannel &channel)
{
    const auto userId = auth.userId.trimmed();
    if (!userId.isEmpty() && userId == channel.roomId())
    {
        return true;
    }

    const auto login = auth.login.trimmed();
    return !login.isEmpty() &&
           login.compare(channel.getName(), Qt::CaseInsensitive) == 0;
}

bool authTokenHasKnownIdentity(const MoltorinoAuthToken &auth)
{
    const auto login = auth.login.trimmed();
    return !auth.userId.trimmed().isEmpty() ||
           (!login.isEmpty() &&
            login.compare("legacy token", Qt::CaseInsensitive) != 0);
}

QString normalizeMoltorinoAuthError(const QString &action, const QString &error)
{
    return MoltorinoAuth::normalizeAuthError(action, error);
}

QString getUserPointsChannelId(const QJsonObject &payload)
{
    const auto dataValue = payload.value("data");
    if (!dataValue.isObject())
    {
        return {};
    }

    const auto data = dataValue.toObject();
    const auto balanceValue = data.value("balance");
    if (!balanceValue.isObject())
    {
        return {};
    }

    const auto balanceObj = balanceValue.toObject();
    auto channelId = balanceObj.value("channel_id").toString();
    if (channelId.isEmpty())
    {
        channelId = data.value("channel_id").toString();
    }

    return channelId;
}

QDateTime parseIsoDateTime(const QJsonValue &value)
{
    if (!value.isString())
    {
        return {};
    }

    auto dt = QDateTime::fromString(value.toString(), Qt::ISODate);
    if (!dt.isValid())
    {
        dt = QDateTime::fromString(value.toString(), Qt::ISODateWithMs);
    }
    return dt;
}

qint64 parseJsonInteger(const QJsonValue &value)
{
    if (value.isDouble())
    {
        const auto number = value.toDouble();
        if (!std::isfinite(number) ||
            number >= double(std::numeric_limits<qint64>::max()) ||
            number < double(std::numeric_limits<qint64>::min()))
        {
            return 0;
        }
        return qint64(number);
    }
    if (value.isString())
    {
        bool ok = false;
        const auto parsed = value.toString().trimmed().toLongLong(&ok);
        return ok ? parsed : 0;
    }
    return 0;
}

QString userDisplayNameFromObject(const QJsonObject &obj)
{
    auto name = obj.value("displayName").toString();
    if (name.isEmpty())
    {
        name = obj.value("display_name").toString();
    }
    if (name.isEmpty())
    {
        name = obj.value("user_display_name").toString();
    }
    if (name.isEmpty())
    {
        name = obj.value("login").toString();
    }
    if (name.isEmpty())
    {
        name = obj.value("user_login").toString();
    }
    if (name.isEmpty())
    {
        name = obj.value("user_name").toString();
    }
    if (name.isEmpty())
    {
        name = obj.value("name").toString();
    }
    return name;
}

QJsonObject objectFromAnyKey(const QJsonObject &obj, const QString &snakeKey,
                             const QString &camelKey)
{
    auto value = obj.value(snakeKey).toObject();
    if (value.isEmpty())
    {
        value = obj.value(camelKey).toObject();
    }
    return value;
}

QString predictionActorOrFallback(const QString &actor)
{
    return actor.trimmed().isEmpty() ? QStringLiteral("Twitch") : actor;
}

QString pinnedChatEventPinId(const QJsonObject &data)
{
    auto id = data.value("id").toString();
    if (id.isEmpty())
    {
        id = data.value("pin_id").toString();
    }
    if (id.isEmpty())
    {
        id = data.value("pinned_chat_message_id").toString();
    }
    if (id.isEmpty())
    {
        id = data.value("pinnedChatMessageId").toString();
    }
    if (id.isEmpty())
    {
        id = data.value("pinnedChatMessageID").toString();
    }

    return id;
}

QString predictionWinnerTitle(const TwitchChannel::PredictionEvent &prediction)
{
    if (prediction.winningOutcomeId.isEmpty())
    {
        return {};
    }

    for (const auto &outcome : prediction.outcomes)
    {
        if (outcome.id == prediction.winningOutcomeId)
        {
            return outcome.title;
        }
    }

    return {};
}

QString predictionSystemMessageKind(
    const QString &type, const TwitchChannel::PredictionEvent &prediction)
{
    if (type == "event-created")
    {
        return QStringLiteral("created");
    }
    if (type == "event-locked" ||
        (type == "event-updated" &&
         prediction.status.compare("LOCKED", Qt::CaseInsensitive) == 0))
    {
        return QStringLiteral("locked");
    }
    if (type == "event-canceled" ||
        (type == "event-updated" &&
         prediction.status.compare("CANCELED", Qt::CaseInsensitive) == 0))
    {
        return QStringLiteral("canceled");
    }
    if (type == "event-resolved" ||
        (type == "event-updated" &&
         prediction.status.compare("RESOLVED", Qt::CaseInsensitive) == 0))
    {
        return QStringLiteral("resolved");
    }

    return {};
}

QString predictionSystemMessageKey(
    const QString &kind, const TwitchChannel::PredictionEvent &prediction)
{
    if (kind.isEmpty())
    {
        return {};
    }

    auto subject = prediction.id;
    if (subject.isEmpty())
    {
        subject = prediction.title;
    }

    return subject + ':' + kind + ':' + prediction.winningOutcomeId;
}

QString sanitizeChatWarningReason(QString reason)
{
    reason.replace(QChar(0x034F), QString());
    reason = reason.simplified();
    if (reason.isEmpty())
    {
        return QStringLiteral("No moderator message was provided");
    }
    return reason;
}

QString chatWarningMessageId(const TwitchChannel::ChatWarning &warning)
{
    auto id = warning.id;
    if (id.isEmpty())
    {
        id = warning.channelId % u"_" %
             QString::number(warning.createdAt.toMSecsSinceEpoch());
    }

    return u"moltorino_chat_warning_" % warning.channelId % u"_" % id;
}

bool isWarningAcknowledgeNotice(const QString &text)
{
    return text.startsWith(
               "You received a Warning from a moderator in this channel.",
               Qt::CaseInsensitive) ||
           text.contains("Acknowledge the Warning at", Qt::CaseInsensitive);
}

QString chatWarningAuthFallbackText(const QString &channelName)
{
    return QString(
               "You have an active warning in this channel. "
               "Authenticate in Settings -> Chillerino -> Authentication to "
               "view and acknowledge it in Chillerino, or open "
               "https://www.twitch.tv/%1 in your browser.")
        .arg(channelName);
}

QString chatWarningMissingDetailsText(const QString &channelName)
{
    return QString(
               "Your message was blocked because of an active warning, but "
               "Chillerino could not load the warning details yet. Try again "
               "in "
               "a moment, or open https://www.twitch.tv/%1 in your browser to "
               "acknowledge it.")
        .arg(channelName);
}

bool isChannelCurrentlyVisible(const TwitchChannel &channel)
{
    const auto visibleChannels =
        getApp()->getWindows()->getVisibleChannelNames();
    for (const auto &visible : visibleChannels)
    {
        if (visible.compare(channel.getName(), Qt::CaseInsensitive) == 0)
        {
            return true;
        }
    }
    return false;
}

MessagePtr makeChatWarningMessage(const TwitchChannel &channel,
                                  const TwitchChannel::ChatWarning &warning)
{
    const auto reason = sanitizeChatWarningReason(warning.reason);
    const auto text =
        QStringLiteral("Chillerino: You received a warning: \"%1\" Acknowledge")
            .arg(reason);
    const auto timestamp = warning.createdAt.isValid()
                               ? warning.createdAt.toLocalTime().time()
                               : QTime::currentTime();

    MessageBuilder builder;
    builder.message().id = chatWarningMessageId(warning);
    builder.message().channelName = channel.getName();
    builder.message().loginName = QStringLiteral("moltorino");
    builder.message().displayName = QStringLiteral("Chillerino");
    builder.message().localizedName = QStringLiteral("Chillerino");
    builder.message().usernameColor = QColor("#FFA500");
    builder.message().serverReceivedTime =
        warning.createdAt.isValid() ? warning.createdAt
                                    : QDateTime::currentDateTimeUtc();
    builder.message().messageText = text;
    builder.message().searchText = text;
    builder.message().flags.set(MessageFlag::System);
    builder.message().flags.set(MessageFlag::PubSub);
    builder.message().flags.set(MessageFlag::ChatWarning);
    builder.message().flags.set(MessageFlag::DoNotTriggerNotification);

    builder.emplace<TimestampElement>(timestamp);
    builder.emplace<TextElement>("Chillerino:", MessageElementFlag::Text,
                                 MessageColor(QColor("#FFA500")),
                                 FontStyle::ChatMediumBold);
    builder.emplace<TextElement>("You received a warning:",
                                 MessageElementFlag::Text, MessageColor::Text);
    builder.emplace<TextElement>(u"\"" % reason % u"\"",
                                 MessageElementFlag::Text, MessageColor::Text,
                                 FontStyle::ChatMediumBold);
    builder.emplace<TextElement>("-", MessageElementFlag::Text,
                                 MessageColor::Text);
    auto *acknowledge = builder.emplace<TextElement>(
        "Acknowledge", MessageElementFlag::Text,
        MessageColor(QColor("#00C853")), FontStyle::ChatMediumBold);
    acknowledge->setLink({Link::AcknowledgeChatWarning, warning.channelId});
    acknowledge->setTooltip("Acknowledge this warning");

    return builder.release();
}

}  // namespace

std::optional<bool> detail::cachedFollowingStatus(const QString &accountID,
                                                  const QString &targetID)
{
    if (accountID.isEmpty() || targetID.isEmpty())
    {
        return std::nullopt;
    }

    auto &cache = followingStatusCache();
    const auto key = followingStatusCacheKey(accountID, targetID);
    const auto it = cache.find(key);
    if (it == cache.end())
    {
        return std::nullopt;
    }

    const auto now = QDateTime::currentDateTimeUtc();
    if (!it->checkedAt.isValid() ||
        it->checkedAt.msecsTo(now) >= FOLLOWING_STATUS_CACHE_MS)
    {
        cache.erase(it);
        return std::nullopt;
    }

    return it->following;
}

void detail::rememberFollowingStatus(const QString &accountID,
                                     const QString &targetID, bool following)
{
    if (accountID.isEmpty() || targetID.isEmpty())
    {
        return;
    }

    auto &cache = followingStatusCache();
    const auto now = QDateTime::currentDateTimeUtc();
    for (auto it = cache.begin(); it != cache.end();)
    {
        if (!it->checkedAt.isValid() ||
            it->checkedAt.msecsTo(now) >= FOLLOWING_STATUS_CACHE_MS)
        {
            it = cache.erase(it);
        }
        else
        {
            ++it;
        }
    }

    const auto key = followingStatusCacheKey(accountID, targetID);
    if (!cache.contains(key) && cache.size() >= FOLLOWING_STATUS_CACHE_LIMIT)
    {
        cache.erase(cache.begin());
    }
    cache.insert(key, {following, now});
}

TwitchChannel::TwitchChannel(const QString &name, bool anonymous)
    : Channel(name, Channel::Type::Twitch)
    , ChannelChatters(*static_cast<Channel *>(this))
    , nameOptions{name, name, name}
    , anonymous_(anonymous)
    , channelAvatar_(std::make_shared<ChannelAvatarSource>())
    , subscriptionUrl_("https://www.twitch.tv/subs/" + name)
    , channelUrl_("https://www.twitch.tv/" + name)
    , popoutPlayerUrl_(TWITCH_PLAYER_URL.arg(name))
    , localTwitchEmotes_(std::make_shared<EmoteMap>())
    , bttvEmotes_(std::make_shared<EmoteMap>())
    , ffzEmotes_(std::make_shared<EmoteMap>())
    , seventvEmotes_(std::make_shared<EmoteMap>())
{
    qCDebug(chatterinoTwitch) << "[TwitchChannel" << name << "] Opened";

    auto clearPersonalAuthState = [this](bool clearFollowingStatus) {
        const auto token = MoltorinoAuth::resolveCurrentUserToken().token;
        if (!clearFollowingStatus && token == this->personalAuthToken_)
        {
            return;
        }
        this->personalAuthToken_ = token;
        ++this->personalAuthGeneration_;
        this->followingStatusFetchInFlight_.store(false);
        this->predictionFetchInFlight_.store(false);
        this->pollFetchInFlight_.store(false);
        this->chatWarningFetchInFlight_.store(false);
        this->chatWarningFetchNotifyOnError_.store(false);
        this->chatWarningAckInFlight_.store(false);
        this->clearChatWarning();
        this->lastChatWarningRefreshAt_ = {};
        this->lastChatWarningUpdateAt_ = {};
        this->lastChatWarningAuthPromptAt_ = {};
        bool predictionChanged = false;
        {
            auto prediction = this->activePrediction_.access();
            if (prediction->has_value())
            {
                predictionChanged = (*prediction)->selfPoints != 0 ||
                                    !(*prediction)->selfOutcomeId.isEmpty();
                (*prediction)->selfPoints = 0;
                (*prediction)->selfOutcomeId.clear();
            }
        }
        if (predictionChanged)
        {
            this->predictionChanged.invoke();
        }
        bool pollChanged = false;
        {
            auto poll = this->activePoll_.access();
            if (poll->has_value())
            {
                pollChanged = !(*poll)->selfVotes.empty() ||
                              !(*poll)->currentUserId.isEmpty();
                (*poll)->selfVotes.clear();
                (*poll)->currentUserId.clear();
            }
        }
        if (pollChanged)
        {
            this->pollChanged.invoke();
        }
        this->lastPredictionRefreshAt_ = {};
        this->lastPredictionUpdateAt_ = {};
        this->lastPollRefreshAt_ = {};
        this->lastPollUpdateAt_ = {};
        this->setLeadMod(false, false);
        this->leadModFetchInFlight_.store(false);
        this->leadModLookupAttempted_ = false;
        this->lastLeadModRefreshAt_ = QDateTime();
        if (clearFollowingStatus)
        {
            this->followingStatusFetchInFlight_.store(false);
            this->followingStatusUserId_.clear();
            this->lastFollowingStatusRefreshAt_ = QDateTime();
            const bool hadFollowingStatus =
                this->followingStatusKnown_ || this->following_;
            this->following_ = false;
            this->followingStatusKnown_ = false;
            this->followedAt_.reset();
            if (hadFollowingStatus)
            {
                this->followingStatusChanged.invoke();
            }
        }
        this->channelPointsFetchInFlight_.store(false);
        this->lastChannelPointsRefreshAt_ = QDateTime();
        this->lastChannelPointsUpdateAt_ = QDateTime();
        const bool hadPointsError = !this->lastChannelPointsError_.isEmpty();
        this->lastChannelPointsError_.clear();
        if (this->channelPoints_.exchange(-1) != -1 || hadPointsError)
        {
            this->channelPointsChanged.invoke();
        }
    };

    this->signalHolder_.managedConnect(
        getApp()->getAccounts()->twitch.currentUserAboutToChange,
        [this](const auto &oldAccount, const auto & /*newAccount*/) {
            this->invalidatePinnedMessageRefresh();
            if (oldAccount && !oldAccount->isAnon() &&
                !oldAccount->getUserId().isEmpty())
            {
                getApp()->getTwitchPubSub()->forgetUserAuthenticatedTopics(
                    oldAccount->getUserId());
            }
            this->eventSubChannelChatUserMessageHoldHandle.reset();
            this->eventSubChannelChatUserMessageUpdateHandle.reset();
            this->activityFollowHandle_.reset();
            this->activityModerator_.clear();
            this->eventSubChannelModerateHandle.reset();
            this->eventSubAutomodMessageHoldHandle.reset();
            this->eventSubAutomodMessageUpdateHandle.reset();
            this->eventSubSuspiciousUserMessageHandle.reset();
            this->eventSubSuspiciousUserUpdateHandle.reset();
        });

    this->signalHolder_.managedConnect(
        getApp()->getAccounts()->twitch.currentUserChanged,
        [this, clearPersonalAuthState] {
            this->setMod(false);
            clearPersonalAuthState(true);
            this->nextSharedChatSessionUpdateTimer_.stop();
            this->nextSharedChatSessionProbe_ = {};
            this->sharedChatSessionParticipants_.clear();
            this->sharedChatSessionParticipantIds_.clear();
            this->sharedChatStatusChanged.invoke({});
            this->probeSharedChatSession();
            this->refreshPubSub();
            this->refreshTwitchChannelEmotes(false);

            auto account = getApp()->getAccounts()->twitch.getCurrent();
            if (account && !account->isAnon() && !this->roomId().isEmpty())
            {
                this->refreshBadges();
                auto shared = std::dynamic_pointer_cast<TwitchChannel>(
                    this->weak_from_this().lock());
                if (shared)
                {
                    getApp()->getTwitchLiveController()->add(shared);
                }
            }
        });
    getSettings()->customPinAuthToken.connect(
        [this, clearPersonalAuthState](const QString &, auto) {
            this->invalidatePinnedMessageRefresh();
            clearPersonalAuthState(false);
            this->refreshPubSub();
        },
        this->signalHolder_);
    getSettings()->moltorinoAuthAccounts.connect(
        [this, clearPersonalAuthState](const QString &, auto) {
            this->invalidatePinnedMessageRefresh();
            clearPersonalAuthState(false);
            this->refreshPubSub();
        },
        this->signalHolder_);
    getSettings()->enablePinnedMessages.connect(
        [this](const bool &enabled, auto) {
            this->invalidatePinnedMessageRefresh();
            if (enabled)
            {
                this->refreshPubSub();
            }
        },
        this->signalHolder_);
    getSettings()->showRaidStatusAboveInput.connect(
        [this](const auto &, auto) {
            this->refreshPubSub();
        },
        this->signalHolder_);

    this->refreshPubSub();
    // We can safely ignore this signal connection since it's a private signal, meaning
    // it will only ever be invoked by TwitchChannel itself
    std::ignore = this->userStateChanged.connect([this] {
        this->refreshPubSub();
    });

    // We can safely ignore this signal connection this has no external dependencies - once the signal
    // is destroyed, it will no longer be able to fire
    std::ignore = this->joined.connect([this]() {
        if (this->disconnected_)
        {
            this->loadRecentMessagesReconnect();
            this->lastConnectedAt_ = std::chrono::system_clock::now();
            this->disconnected_ = false;
        }
    });

    // timers
    QObject::connect(&this->threadClearTimer_, &QTimer::timeout, [this] {
        // We periodically check for any dangling reply threads that missed
        // being cleaned up on messageRemovedFromStart. This could occur if
        // some other part of the program, like a user card, held a reference
        // to the message.
        //
        // It seems difficult to actually replicate a situation where things
        // are actually cleaned up, but I've verified that cleanups DO happen.
        this->cleanUpReplyThreads();
    });
    this->threadClearTimer_.start(5 * 60 * 1000);

    this->nextSharedChatSessionUpdateTimer_.setSingleShot(true);
    QObject::connect(&this->nextSharedChatSessionUpdateTimer_, &QTimer::timeout,
                     &this->lifetimeGuard_, [this] {
                         this->refreshSharedChatSessionState();
                     });

    this->signalHolder_.managedConnect(
        getApp()->getAccounts()->twitch.emotesReloaded,
        [this](auto *caller, const auto &result) {
            if (result)
            {
                // emotes were reloaded - clear follower emotes if the user is
                // now subscribed to the streamer
                if (!this->localTwitchEmotes_.get()->empty() &&
                    getApp()->getAccounts()->twitch.getCurrent()->hasEmoteSet(
                        EmoteSetId{this->localTwitchEmoteSetID_.get()}))
                {
                    this->localTwitchEmotes_.set(std::make_shared<EmoteMap>());
                }

                if (caller == this)
                {
                    this->addSystemMessage(
                        "Twitch subscriber emotes reloaded.");
                }
                return;
            }

            if (caller == this || caller == nullptr)
            {
                this->addSystemMessage(
                    u"Failed to load Twitch subscriber emotes: " %
                    result.error());
            }
        });

    this->signalHolder_.managedConnect(
        getApp()->getTwitchPubSub()->poll.updated, [this](const auto &d) {
            if (!d["topic"].toString().endsWith(this->roomId()))
            {
                return;
            }

            const auto payload = d;
            const auto weak = this->weak_from_this();
            runInGuiThread([this, weak, payload] {
                if (auto shared = weak.lock())
                {
                    this->handlePollUpdate(payload);
                }
            });
        });

    this->signalHolder_.managedConnect(
        getApp()->getTwitchPubSub()->raid.updated, [this](const auto &d) {
            const auto expectedTopic =
                QStringLiteral("raid.%1").arg(this->roomId());
            if (d["topic"].toString() != expectedTopic)
            {
                return;
            }

            const auto payload = d;
            const auto weak = this->weak_from_this();
            runInGuiThread([weak, payload] {
                if (auto shared =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock()))
                {
                    shared->handleRaidUpdate(payload);
                }
            });
        });

    this->signalHolder_.managedConnect(
        getApp()->getTwitchPubSub()->hypeTrain.updated, [this](const auto &d) {
            const auto topic = d["topic"].toString();
            const bool v2 =
                topic ==
                QStringLiteral("hype-train-events-v2.%1").arg(this->roomId());
            if (!v2 && topic != QStringLiteral("hype-train-events-v1.%1")
                                    .arg(this->roomId()))
            {
                return;
            }
            // Chillerino: the newer topic only adds what kind of train it
            // is (handled in handleHypeTrainUpdate)
            (void)v2;

            const auto payload = d;
            const auto weak = this->weak_from_this();
            runInGuiThread([weak, payload] {
                if (auto shared =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock()))
                {
                    shared->handleHypeTrainUpdate(payload);
                }
            });
        });

    this->signalHolder_.managedConnect(
        getApp()->getTwitchPubSub()->userPoints.updated, [this](const auto &d) {
            auto account = getApp()->getAccounts()->twitch.getCurrent();
            if (account)
            {
                const auto auth = MoltorinoAuth::resolveCurrentUserToken();
                const auto expectedUserId =
                    auth.userId.isEmpty() ? account->getUserId() : auth.userId;
                if (expectedUserId.isEmpty() ||
                    !d["topic"].toString().endsWith(expectedUserId))
                {
                    return;
                }

                const auto channelId = getUserPointsChannelId(d);
                if (channelId.isEmpty() || channelId != this->roomId())
                {
                    return;
                }

                const auto payload = d;
                const auto weak = this->weak_from_this();
                runInGuiThread([this, weak, payload] {
                    if (auto shared = weak.lock())
                    {
                        this->handleUserPointsUpdate(payload);
                    }
                });
            }
        });

    QObject::connect(&this->sendWaitTimer_, &QTimer::timeout,
                     &this->lifetimeGuard_, [this] {
                         this->syncSendWaitTimer();
                     });
    this->pinnedMessageRefreshTimer_.setSingleShot(true);
    QObject::connect(&this->pinnedMessageRefreshTimer_, &QTimer::timeout,
                     &this->lifetimeGuard_, [this] {
                         this->refreshPinnedMessage();
                     });
    this->pinnedMessageExpiryTimer_.setSingleShot(true);
    this->pinnedMessageExpiryTimer_.setTimerType(Qt::PreciseTimer);
    QObject::connect(&this->pinnedMessageExpiryTimer_, &QTimer::timeout,
                     &this->lifetimeGuard_, [this] {
                         this->handlePinnedMessageExpiry();
                     });

    // debugging
#if 0
    for (int i = 0; i < 1000; i++) {
        // this->addSystemMessage("asef");
    }
#endif
}

TwitchChannel::~TwitchChannel()
{
    if (isAppAboutToQuit())
    {
        return;
    }

    getApp()->getTwitch()->dropSeventvChannel(
        this->seventvUserID_, this->seventvEmoteSetID_, this->roomId());

    if (getApp()->getBttvLiveUpdates())
    {
        getApp()->getBttvLiveUpdates()->partChannel(this->roomId());
    }

    this->destroyed.invoke();
}

void TwitchChannel::initialize()
{
    this->refreshBadges();
}

bool TwitchChannel::isEmpty() const
{
    return this->getName().isEmpty();
}

bool TwitchChannel::canSendMessage() const
{
    return !this->isEmpty() && !this->isReadingAnonymously();
}

bool TwitchChannel::isAnonymous() const
{
    return this->anonymous_;
}

const QString &TwitchChannel::getDisplayName() const
{
    return this->nameOptions.displayName;
}

void TwitchChannel::setDisplayName(const QString &name)
{
    this->nameOptions.displayName = name;
}

const QString &TwitchChannel::getLocalizedName() const
{
    return this->nameOptions.localizedName;
}

void TwitchChannel::setLocalizedName(const QString &name)
{
    this->nameOptions.localizedName = name;
}

void TwitchChannel::refreshTwitchChannelEmotes(bool manualRefresh)
{
    if (getApp()->isTest())
    {
        return;
    }

    if (manualRefresh)
    {
        getApp()->getAccounts()->twitch.getCurrent()->reloadEmotes(this);
    }

    // Twitch's 'Get User Emotes' doesn't assigns a different set-ID to follower
    // emotes compared to subscriber emotes.
    QString setID = TWITCH_SUB_EMOTE_SET_PREFIX % this->roomId();
    this->localTwitchEmoteSetID_.set(setID);
    if (getApp()->getAccounts()->twitch.getCurrent()->hasEmoteSet(
            EmoteSetId{setID}))
    {
        this->localTwitchEmotes_.set(std::make_shared<EmoteMap>());
        if (getSettings()->showFollowButtonInSplitHeader)
        {
            this->refreshFollowingStatus(false);
        }
        return;
    }

    auto makeEmotes = [](const auto &emotes) {
        EmoteMap map;
        for (const auto &emote : emotes)
        {
            if (emote.type != u"follower")
            {
                continue;
            }
            map.emplace(
                EmoteName{emote.name},
                getApp()->getEmotes()->getTwitchEmotes()->getOrCreateEmote(
                    EmoteId{emote.id}, EmoteName{emote.name}));
        }
        return map;
    };

    const auto requestUserId =
        getApp()->getAccounts()->twitch.getCurrent()->getUserId();
    const auto requestRoomId = this->roomId();

    getHelix()->getFollowedChannel(
        requestUserId, requestRoomId, nullptr,
        [weak{this->weakFromThis()}, makeEmotes, requestUserId,
         requestRoomId](const auto &chan) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }

            auto current = getApp()->getAccounts()->twitch.getCurrent();
            const auto currentUserId = current && !current->isAnon()
                                           ? current->getUserId()
                                           : QString();
            if (currentUserId != requestUserId ||
                self->roomId() != requestRoomId)
            {
                return;
            }

            self->setFollowingStatus(
                chan.has_value(),
                chan ? std::optional<QDateTime>(chan->followedAt)
                     : std::nullopt);
            if (!chan)
            {
                return;
            }
            getHelix()->getChannelEmotes(
                self->roomId(),
                [weak, makeEmotes](const auto &emotes) {
                    auto self = weak.lock();
                    if (!self)
                    {
                        return;
                    }

                    self->localTwitchEmotes_.set(
                        std::make_shared<EmoteMap>(makeEmotes(emotes)));
                },
                [weak] {
                    auto self = weak.lock();
                    if (!self)
                    {
                        return;
                    }
                    self->addSystemMessage("Failed to load follower emotes.");
                });
        },
        [](const auto &error) {
            qCWarning(chatterinoTwitch)
                << "Failed to get following status:" << error;
        });
}

void TwitchChannel::refreshBTTVChannelEmotes(bool manualRefresh)
{
    if (!Settings::instance().enableBTTVChannelEmotes)
    {
        this->bttvEmotes_.set(EMPTY_EMOTE_MAP);
        return;
    }

    bool cacheHit = readProviderEmotesCache(
        this->roomId(), "betterttv",
        [weak = this->weakFromThis()](const auto &jsonDoc) {
            if (auto shared = weak.lock())
            {
                auto emoteMap = bttv::detail::parseChannelEmotes(
                    jsonDoc.object(), shared->getLocalizedName());
                shared->setBttvEmotes(
                    std::make_shared<const EmoteMap>(emoteMap));
            }
        });

    BttvEmotes::loadChannel(
        this->weak_from_this(), this->roomId(), this->getLocalizedName(),
        [weak = this->weakFromThis()](auto &&emoteMap) {
            if (auto shared = weak.lock())
            {
                shared->setBttvEmotes(
                    std::make_shared<const EmoteMap>(emoteMap));
            }
        },
        manualRefresh, cacheHit);
}

void TwitchChannel::refreshFFZChannelEmotes(bool manualRefresh)
{
    if (!Settings::instance().enableFFZChannelEmotes)
    {
        this->ffzEmotes_.set(EMPTY_EMOTE_MAP);
        return;
    }

    bool cacheHit = readProviderEmotesCache(
        this->roomId(), "frankerfacez", [this](const auto &jsonDoc) {
            auto emoteMap = ffz::detail::parseChannelEmotes(jsonDoc.object());
            this->setFfzEmotes(std::make_shared<const EmoteMap>(emoteMap));
        });

    FfzEmotes::loadChannel(
        this->weak_from_this(), this->roomId(),
        [weak = this->weakFromThis()](auto &&emoteMap) {
            if (auto shared = weak.lock())
            {
                shared->setFfzEmotes(
                    std::make_shared<const EmoteMap>(emoteMap));
            }
        },
        [weak = this->weakFromThis()](auto &&modBadge) {
            if (auto shared = weak.lock())
            {
                shared->ffzCustomModBadge_.set(
                    std::forward<decltype(modBadge)>(modBadge));
            }
        },
        [weak = this->weakFromThis()](auto &&vipBadge) {
            if (auto shared = weak.lock())
            {
                shared->ffzCustomVipBadge_.set(
                    std::forward<decltype(vipBadge)>(vipBadge));
            }
        },
        [weak = this->weakFromThis()](auto &&channelBadges) {
            if (auto shared = weak.lock())
            {
                shared->tgFfzChannelBadges_.guard();
                shared->ffzChannelBadges_ =
                    std::forward<decltype(channelBadges)>(channelBadges);
            }
        },
        manualRefresh, cacheHit);
}

void TwitchChannel::refreshSevenTVChannelEmotes(bool manualRefresh)
{
    if (!Settings::instance().enableSevenTVChannelEmotes)
    {
        this->seventvEmotes_.set(EMPTY_EMOTE_MAP);
        return;
    }

    bool cacheHit = readProviderEmotesCache(
        this->roomId(), "seventv", [this](auto jsonDoc) {
            const auto json = jsonDoc.object();
            const auto emoteSet = json["emote_set"].toObject();
            const auto parsedEmotes = emoteSet["emotes"].toArray();
            auto emoteMap = seventv::detail::parseEmotes(
                parsedEmotes, SeventvEmoteSetKind::Channel);
            this->setSeventvEmotes(std::make_shared<const EmoteMap>(emoteMap));
        });

    SeventvEmotes::loadChannelEmotes(
        this->weak_from_this(), this->roomId(),
        [weak = this->weakFromThis()](auto &&emoteMap,
                                      const auto &channelInfo) {
            if (auto shared = weak.lock())
            {
                shared->setSeventvEmotes(
                    std::make_shared<const EmoteMap>(emoteMap));
                shared->updateSeventvData(channelInfo.userID,
                                          channelInfo.emoteSetID);
                shared->seventvUserTwitchConnectionIndex_ =
                    channelInfo.twitchConnectionIndex;
            }
        },
        manualRefresh, cacheHit);
}

void TwitchChannel::setBttvEmotes(std::shared_ptr<const EmoteMap> &&map)
{
    this->bttvEmotes_.set(std::move(map));
}

void TwitchChannel::setFfzEmotes(std::shared_ptr<const EmoteMap> &&map)
{
    this->ffzEmotes_.set(std::move(map));
}

void TwitchChannel::setSeventvEmotes(std::shared_ptr<const EmoteMap> &&map)
{
    this->seventvEmotes_.set(std::move(map));
}

void TwitchChannel::addQueuedRedemption(const QString &rewardId,
                                        const QString &originalContent,
                                        Communi::IrcMessage *message)
{
    this->waitingRedemptions_.push_back({
        rewardId,
        originalContent,
        {message->clone(), {}},
    });
}

void TwitchChannel::addChannelPointReward(const ChannelPointReward &reward)
{
    assertInGuiThread();

    if (!reward.redemptionKey.isEmpty() &&
        !this->markChannelPointRedemptionSeen(u"pubsub:" %
                                              reward.redemptionKey))
    {
        return;
    }

    activityfeed::addRedemption(reward, *this);

    if (!reward.isUserInputRequired)
    {
        this->addMessage(MessageBuilder::makeChannelPointRewardMessage(
                             reward, this->isMod(), this->isBroadcaster()),
                         MessageContext::Original);
        return;
    }

    bool result = false;
    {
        auto channelPointRewards = this->channelPointRewards_.access();
        result = channelPointRewards->try_emplace(reward.id, reward).second;
    }
    if (result)
    {
        const auto &channelName = this->getName();
        qCDebug(chatterinoTwitch)
            << "[TwitchChannel" << channelName
            << "] Channel point reward added:" << reward.id << ","
            << reward.title << "," << reward.isUserInputRequired;

        auto *server = getApp()->getTwitch();
        auto it = std::remove_if(
            this->waitingRedemptions_.begin(), this->waitingRedemptions_.end(),
            [&](const QueuedRedemption &msg) {
                if (reward.id == msg.rewardID)
                {
                    VectorMessageSink sink(
                        MessageSinkTrait::AddMentionsToGlobalChannel);
                    IrcMessageHandler::addMessage(msg.message.get(), sink, this,
                                                  msg.originalContent, *server,
                                                  AddMessageArgs{});
                    if (sink.messages().empty())
                    {
                        return true;
                    }
                    MessagePtr next = sink.messages().back();
                    auto prev = this->findMessageByID(next->id);
                    if (!prev)
                    {
                        // message gone
                        this->addMessage(next, MessageContext::Repost);
                        return true;
                    }
                    this->replaceMessage(prev, next);
                    return true;
                }
                return false;
            });
        this->waitingRedemptions_.erase(it, this->waitingRedemptions_.end());
    }
}

bool TwitchChannel::markChannelPointRedemptionSeen(const QString &key)
{
    assertInGuiThread();

    if (key.isEmpty())
    {
        return true;
    }

    auto &recent = this->recentChannelPointRedemptions_;
    if (std::find(recent.begin(), recent.end(), key) != recent.end())
    {
        return false;
    }

    recent.push_back(key);
    return true;
}

void TwitchChannel::addKnownChannelPointReward(const ChannelPointReward &reward)
{
    assert(getApp()->isTest());

    auto channelPointRewards = this->channelPointRewards_.access();
    channelPointRewards->try_emplace(reward.id, reward);
}

bool TwitchChannel::isChannelPointRewardKnown(const QString &rewardId)
{
    const auto &pointRewards = this->channelPointRewards_.accessConst();
    const auto &it = pointRewards->find(rewardId);
    return it != pointRewards->end();
}

std::optional<ChannelPointReward> TwitchChannel::channelPointReward(
    const QString &rewardId) const
{
    auto rewards = this->channelPointRewards_.accessConst();
    auto it = rewards->find(rewardId);

    if (it == rewards->end())
    {
        return std::nullopt;
    }
    return it->second;
}

void TwitchChannel::updateStreamStatus(
    const std::optional<HelixStream> &helixStream, bool isInitialUpdate)
{
    if (helixStream)
    {
        auto stream = *helixStream;
        if (!stream.userName.isEmpty())
        {
            this->updateDisplayName(stream.userName);
        }
        {
            auto status = this->streamStatus_.access();
            status->streamId = stream.id;
            status->viewerCount = stream.viewerCount;
            status->gameId = stream.gameId;
            status->game = stream.gameName;
            status->title = stream.title;
            QDateTime since =
                QDateTime::fromString(stream.startedAt, Qt::ISODate);
            auto diff = since.secsTo(QDateTime::currentDateTime());
            status->uptime = QString::number(diff / 3600) + "h " +
                             QString::number(diff % 3600 / 60) + "m";
            status->uptimeSeconds = diff;

            status->rerun = false;
            status->streamType = stream.type;
            for (const auto &tag : stream.tags)
            {
                if (QString::compare(tag, "Rerun", Qt::CaseInsensitive) == 0)
                {
                    status->rerun = true;
                    status->streamType = "rerun";
                    break;
                }
            }
        }
        if (this->setLive(true))
        {
            this->onLiveStatusChanged(true, isInitialUpdate);
        }
        this->streamStatusChanged.invoke();
    }
    else
    {
        if (this->setLive(false))
        {
            this->onLiveStatusChanged(false, isInitialUpdate);
            this->streamStatusChanged.invoke();
        }
    }
}

void TwitchChannel::onLiveStatusChanged(bool isLive, bool isInitialUpdate)
{
    // Similar code exists in NotificationController::updateFakeChannel.
    // Since we're a TwitchChannel, we also send a message here.
    const HelixMinimalUser channel{
        .id = this->roomId(),
        .login = this->getName(),
        .displayName = this->nameOptions.actualDisplayName,
    };
    if (isLive)
    {
        qCDebug(chatterinoTwitch).nospace().noquote()
            << "[TwitchChannel " << this->getName() << "] Online";

        QString streamId;
        QString title;
        {
            const auto streamStatus = this->accessStreamStatus();
            streamId = streamStatus->streamId;
            title = streamStatus->title;
        }
        getApp()->getNotifications()->notifyChannelLive({
            .channelId = this->roomId(),
            .streamId = streamId,
            .channelName = this->getName(),
            .displayName = channel.displayName,
            .title = title,
            .isInitialUpdate = isInitialUpdate,
        });

        // Channel live message
        this->addMessage(
            MessageBuilder::makeLiveMessage(
                channel, title,
                {MessageFlag::System, MessageFlag::DoNotTriggerNotification}),
            MessageContext::Original);
    }
    else
    {
        qCDebug(chatterinoTwitch).nospace().noquote()
            << "[TwitchChannel " << this->getName() << "] Offline";

        // Channel offline message
        this->addMessage(MessageBuilder::makeOfflineSystemMessage(channel),
                         MessageContext::Original);

        getApp()->getNotifications()->notifyTwitchChannelOffline(
            this->roomId());
    }
};

void TwitchChannel::updateStreamTitle(const QString &title)
{
    {
        auto status = this->streamStatus_.access();
        if (status->title == title)
        {
            // Title has not changed
            return;
        }
        status->title = title;
    }
    this->streamStatusChanged.invoke();
}

void TwitchChannel::updateDisplayName(const QString &displayName)
{
    if (displayName == this->nameOptions.actualDisplayName)
    {
        // Display name has not changed
        return;
    }

    // Display name has changed

    this->nameOptions.actualDisplayName = displayName;

    if (QString::compare(displayName, this->getName(), Qt::CaseInsensitive) ==
        0)
    {
        // Display name is only a case variation of the login name
        this->setDisplayName(displayName);

        this->setLocalizedName(displayName);
    }
    else
    {
        // Display name contains Chinese, Japanese, or Korean characters
        this->setDisplayName(this->getName());

        this->setLocalizedName(
            QString("%1(%2)").arg(this->getName()).arg(displayName));
    }

    this->addRecentChatter(this->getDisplayName());

    this->displayNameChanged.invoke();
}

void TwitchChannel::showLoginMessage()
{
    const auto linkColor = MessageColor(MessageColor::Link);
    const auto accountsLink = Link(Link::OpenAccountsPage, QString());
    const auto currentUser = getApp()->getAccounts()->twitch.getCurrent();
    const auto expirationText =
        QStringLiteral("You need to log in to send messages. You can link your "
                       "Twitch account");
    const auto loginPromptText = QStringLiteral("in the settings.");

    auto builder = MessageBuilder();
    builder.message().flags.set(MessageFlag::System);
    builder.message().flags.set(MessageFlag::DoNotTriggerNotification);

    builder.emplace<TimestampElement>();
    builder.emplace<TextElement>(expirationText, MessageElementFlag::Text,
                                 MessageColor::System);
    builder
        .emplace<TextElement>(loginPromptText, MessageElementFlag::Text,
                              linkColor)
        ->setLink(accountsLink);

    this->addMessage(builder.release(), MessageContext::Original);
}

void TwitchChannel::showAnonymousReadOnlyMessage()
{
    if (!this->anonymousFallback_)
    {
        this->addSystemMessage("Anonymous channels are read only.");
        return;
    }

    const QString text =
        "You are banned from this channel. Connecting anonymously to keep "
        "reading. Reconnect after an unban to chat again.";
    const QString reconnect = "Reconnect with your account";
    MessageBuilder builder(systemMessage, text);
    builder
        .emplace<TextElement>(reconnect, MessageElementFlag::Text,
                              MessageColor::Link)
        ->setLink({Link::Reconnect, "account:" + this->getName()})
        ->setTooltip("Try this after you have been unbanned.");
    builder.message().messageText = text + ' ' + reconnect;
    builder.message().searchText = builder.message().messageText;
    this->addMessage(builder.release(), MessageContext::Original);
}

QString TwitchChannel::prepareMessage(const QString &message,
                                      int duplicateNonce) const
{
    auto *app = getApp();
    QString parsedMessage =
        app->getEmotes()->getEmojis()->replaceShortCodes(message);

    parsedMessage = parsedMessage.simplified();

    if (parsedMessage.isEmpty())
    {
        return "";
    }

    if (duplicateNonce > 0)
    {
        parsedMessage.append(duplicateBypassSuffix(duplicateNonce));
    }
    else if (!this->hasHighRateLimit())
    {
        if (getSettings()->allowDuplicateMessages)
        {
            if (parsedMessage == this->lastSentMessage_)
            {
                auto spaceIndex = parsedMessage.indexOf(' ');
                // If the message starts with either '/' or '.' Twitch will treat it as a command, omitting
                // first space and only rest of the arguments treated as actual message content
                // In cases when user sends a message like ". .a b" first character and first space are omitted as well
                bool ignoreFirstSpace =
                    parsedMessage.at(0) == '/' || parsedMessage.at(0) == '.';
                if (ignoreFirstSpace)
                {
                    spaceIndex = parsedMessage.indexOf(' ', spaceIndex + 1);
                }

                if (spaceIndex == -1)
                {
                    // no spaces found, fall back to old magic character
                    parsedMessage.append(MAGIC_MESSAGE_SUFFIX);
                }
                else
                {
                    // replace the space we found in spaceIndex with two spaces
                    parsedMessage.replace(spaceIndex, 1, "  ");
                }
            }
        }
    }

    return parsedMessage;
}

bool TwitchChannel::sendMessageViaIrc(const QString &message,
                                      int duplicateNonce)
{
    if (this->isReadingAnonymously())
    {
        if (!message.isEmpty())
        {
            this->showAnonymousReadOnlyMessage();
        }

        return false;
    }

    auto *app = getApp();
    if (!app->getAccounts()->twitch.isLoggedIn())
    {
        if (!message.isEmpty())
        {
            this->showLoginMessage();
        }

        return false;
    }

    QString parsedMessage = this->prepareMessage(message, duplicateNonce);
    if (parsedMessage.isEmpty())
    {
        return false;
    }

    // /spam intentionally runs faster than Chatterino's normal client-side
    // send limiter. Twitch can still reject or rate-limit these server-side.
    app->getTwitch()->sendMessage(this->getName(), parsedMessage);
    this->updateBttvActivity();
    this->updateSevenTVActivity();
    this->lastSentMessage_ = parsedMessage;
    return true;
}

bool TwitchChannel::sendSpamMessageViaHelix(
    const QString &message, int duplicateNonce,
    std::function<void(bool sent, QString error)> callback)
{
    if (this->isReadingAnonymously())
    {
        if (!message.isEmpty())
        {
            this->showAnonymousReadOnlyMessage();
        }

        return false;
    }

    auto *app = getApp();
    if (!app->getAccounts()->twitch.isLoggedIn())
    {
        if (!message.isEmpty())
        {
            this->showLoginMessage();
        }

        return false;
    }

    const auto broadcasterID = this->roomId();
    if (broadcasterID.isEmpty())
    {
        this->addSystemMessage(
            "Sending messages in this channel isn't possible.");
        return false;
    }

    QString parsedMessage = this->prepareMessage(message, duplicateNonce);
    if (parsedMessage.isEmpty())
    {
        return false;
    }

    auto sharedCallback =
        std::make_shared<std::function<void(bool sent, QString error)>>(
            std::move(callback));

    getHelix()->sendChatMessage(
        {
            .broadcasterID = broadcasterID,
            .senderID = app->getAccounts()->twitch.getCurrent()->getUserId(),
            .message = parsedMessage,
        },
        [weak = weakOf<Channel>(this), parsedMessage,
         sharedCallback](const auto &res) {
            auto channel =
                std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!channel)
            {
                return;
            }

            if (!res.isSent)
            {
                const auto error =
                    res.dropReason
                        ? res.dropReason->message
                        : QStringLiteral("Your message was not sent.");
                if (isWarningAcknowledgeNotice(error))
                {
                    channel->handleChatWarningNotice();
                }
                if (*sharedCallback)
                {
                    (*sharedCallback)(false, error);
                }
                return;
            }

            channel->updateBttvActivity();
            channel->updateSevenTVActivity();
            channel->lastSentMessage_ = parsedMessage;

            if (*sharedCallback)
            {
                (*sharedCallback)(true, {});
            }
        },
        [weak = weakOf<Channel>(this), sharedCallback](auto error,
                                                       auto message) {
            auto channel =
                std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!channel)
            {
                return;
            }

            if (*sharedCallback)
            {
                auto errorText = helixSendMessageErrorText(error, message);
                if (isWarningAcknowledgeNotice(errorText))
                {
                    channel->handleChatWarningNotice();
                }
                (*sharedCallback)(false, errorText);
            }
        });

    return true;
}

void TwitchChannel::sendBotMessage(const QString &message)
{
    if (this->isReadingAnonymously())
    {
        if (!message.isEmpty())
        {
            this->showAnonymousReadOnlyMessage();
        }

        return;
    }

    const auto botConfig = getBotBadgeSendConfig();
    if (!botConfig.isValid())
    {
        this->showBotBadgeSetup();
        return;
    }

    const auto broadcasterID = this->roomId();
    if (broadcasterID.isEmpty())
    {
        this->addSystemMessage(
            "Cannot send message: channel ID not available.");
        return;
    }

    QJsonObject json{{
        {"broadcaster_id", broadcasterID},
        {"sender_id", botConfig.senderID},
        {"message", message},
    }};

    NetworkRequest("https://api.twitch.tv/helix/chat/messages",
                   NetworkRequestType::Post)
        .timeout(10000)
        .maximumResponseSize(64 * 1024)
        .followRedirects(false)
        .header("Accept", "application/json")
        .header("Authorization", "Bearer " + botConfig.appToken)
        .header("Client-ID", botConfig.clientId)
        .header("Content-Type", "application/json")
        .json(json)
        .onSuccess([weak = weakOf<Channel>(this)](const NetworkResult &result) {
            auto channel =
                std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!channel)
            {
                return;
            }

            auto responseJson = result.parseJson();
            auto data = responseJson.value("data").toArray();
            if (data.isEmpty())
            {
                return;
            }

            auto first = data.first().toObject();
            if (first.value("is_sent").toBool())
            {
                return;
            }

            auto dropReason = first.value("drop_reason").toObject();
            if (!dropReason.isEmpty())
            {
                channel->addSystemMessage(
                    "Bot message dropped: " +
                    dropReason.value("message").toString());
            }
            else
            {
                channel->addSystemMessage("Bot message was not sent.");
            }
        })
        .onError([weak = weakOf<Channel>(this)](const NetworkResult &result) {
            auto channel =
                std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!channel)
            {
                return;
            }

            auto json = result.parseJson();
            auto msg = json.value("message").toString();
            if (msg.isEmpty())
            {
                msg = result.formatError();
            }

            if (result.status() && *result.status() == 401)
            {
                channel->addSystemMessage(
                    "Bot badge token expired or invalid.");
            }
            else
            {
                channel->addSystemMessage("Bot message failed: " + msg);
            }
        })
        .execute();
}

void TwitchChannel::sendMessage(const QString &message)
{
    if (this->isReadingAnonymously())
    {
        if (!message.isEmpty())
        {
            this->showAnonymousReadOnlyMessage();
        }

        return;
    }

    auto *app = getApp();
    if (!app->getAccounts()->twitch.isLoggedIn())
    {
        if (!message.isEmpty())
        {
            this->showLoginMessage();
        }

        return;
    }

    qCDebug(chatterinoTwitch)
        << "[TwitchChannel" << this->getName() << "] Send message:" << message;

    // Do last message processing
    QString parsedMessage = this->prepareMessage(message);
    if (parsedMessage.isEmpty())
    {
        return;
    }

    if (getSettings()->shouldSendHelixChat() && isUnknownCommand(parsedMessage))
    {
        this->addSystemMessage(QString("%1 is not a known command.")
                                   .arg(parsedMessage.split(' ').first()));
        return;
    }

    auto sendNormally = [this, &parsedMessage] {
        bool messageSent = false;
        this->sendMessageSignal.invoke(parsedMessage, messageSent);
        this->updateBttvActivity();
        this->updateSevenTVActivity();

        if (messageSent)
        {
            qCDebug(chatterinoTwitch) << "sent";
            this->lastSentMessage_ = parsedMessage;
        }
    };

    // Intercept for Bot Badge mode
    if (shouldUseBotBadgeForSelectedAccount())
    {
        const auto botConfig = getBotBadgeSendConfig();
        const auto broadcasterID = this->roomId();
        const auto botSenderID = botConfig.senderID;
        const bool allowSelectedAccountFallback =
            selectedAccountIsBotBadgeSender(botSenderID);

        if (botConfig.isValid() && !broadcasterID.isEmpty())
        {
            QJsonObject json{{
                {"broadcaster_id", broadcasterID},
                {"sender_id", botConfig.senderID},
                {"message", parsedMessage},
            }};

            NetworkRequest("https://api.twitch.tv/helix/chat/messages",
                           NetworkRequestType::Post)
                .timeout(10000)
                .maximumResponseSize(64 * 1024)
                .followRedirects(false)
                .header("Authorization", "Bearer " + botConfig.appToken)
                .header("Client-Id", botConfig.clientId)
                .header("Content-Type", "application/json")
                .payload(QJsonDocument(json).toJson())
                .onSuccess([weak = weakOf<Channel>(this), parsedMessage,
                            botSenderID](const NetworkResult &result) {
                    auto channel =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                    if (!channel)
                    {
                        return;
                    }

                    auto responseJson = result.parseJson();
                    auto data = responseJson.value("data").toArray();
                    if (!data.isEmpty())
                    {
                        auto first = data.first().toObject();
                        if (!first.value("is_sent").toBool())
                        {
                            qCWarning(chatterinoTwitch)
                                << "Bot badge send was dropped:"
                                << first.value("drop_reason").toObject();
                            if (!selectedAccountIsBotBadgeSender(botSenderID))
                            {
                                auto dropReason =
                                    first.value("drop_reason").toObject();
                                auto message =
                                    dropReason.value("message").toString();
                                channel->addSystemMessage(
                                    message.isEmpty()
                                        ? QStringLiteral(
                                              "Bot message was not sent.")
                                        : QStringLiteral(
                                              "Bot message dropped: ") +
                                              message);
                                return;
                            }

                            bool messageSent = false;
                            channel->sendMessageSignal.invoke(parsedMessage,
                                                              messageSent);
                            channel->updateBttvActivity();
                            channel->updateSevenTVActivity();
                            if (messageSent)
                            {
                                channel->lastSentMessage_ = parsedMessage;
                            }
                            return;
                        }
                    }

                    qCDebug(chatterinoTwitch)
                        << "Bot message sent via bot badge";
                    channel->updateBttvActivity();
                    channel->updateSevenTVActivity();
                    channel->lastSentMessage_ = parsedMessage;
                })
                .onError([weak = weakOf<Channel>(this), parsedMessage,
                          botSenderID](auto result) {
                    auto channel =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                    if (!channel)
                    {
                        return;
                    }

                    qCWarning(chatterinoTwitch)
                        << "Bot badge send failed:" << result.formatError();
                    if (!selectedAccountIsBotBadgeSender(botSenderID))
                    {
                        auto json = result.parseJson();
                        auto msg = json.value("message").toString();
                        if (msg.isEmpty())
                        {
                            msg = result.formatError();
                        }

                        if (result.status() && *result.status() == 401)
                        {
                            channel->addSystemMessage(
                                "Bot badge token expired or invalid.");
                        }
                        else
                        {
                            channel->addSystemMessage("Bot message failed: " +
                                                      msg);
                        }
                        return;
                    }

                    bool messageSent = false;
                    channel->sendMessageSignal.invoke(parsedMessage,
                                                      messageSent);
                    channel->updateBttvActivity();
                    channel->updateSevenTVActivity();
                    if (messageSent)
                    {
                        channel->lastSentMessage_ = parsedMessage;
                    }
                })
                .execute();

            return;
        }

        if (!allowSelectedAccountFallback)
        {
            this->addSystemMessage(
                "Bot message failed: bot badge setup is unavailable.");
            return;
        }
    }

    sendNormally();
}

void TwitchChannel::sendReply(const QString &message, const QString &replyId)
{
    if (this->isReadingAnonymously())
    {
        if (!message.isEmpty())
        {
            this->showAnonymousReadOnlyMessage();
        }

        return;
    }

    auto *app = getApp();
    if (!app->getAccounts()->twitch.isLoggedIn())
    {
        if (!message.isEmpty())
        {
            this->showLoginMessage();
        }

        return;
    }

    qCDebug(chatterinoTwitch) << "[TwitchChannel" << this->getName()
                              << "] Send reply message:" << message;

    // Do last message processing
    QString parsedMessage = this->prepareMessage(message);
    if (parsedMessage.isEmpty())
    {
        return;
    }

    if (getSettings()->shouldSendHelixChat() && isUnknownCommand(parsedMessage))
    {
        this->addSystemMessage(QString("%1 is not a known command.")
                                   .arg(parsedMessage.split(' ').first()));
        return;
    }

    auto sendNormally = [this, &parsedMessage, &replyId] {
        bool messageSent = false;
        this->sendReplySignal.invoke(parsedMessage, replyId, messageSent);

        if (messageSent)
        {
            qCDebug(chatterinoTwitch) << "sent";
            this->lastSentMessage_ = parsedMessage;
        }
    };

    // Intercept for Bot Badge mode
    if (shouldUseBotBadgeForSelectedAccount())
    {
        const auto botConfig = getBotBadgeSendConfig();
        const auto broadcasterID = this->roomId();
        const auto botSenderID = botConfig.senderID;
        const bool allowSelectedAccountFallback =
            selectedAccountIsBotBadgeSender(botSenderID);

        if (botConfig.isValid() && !broadcasterID.isEmpty())
        {
            QJsonObject json{{
                {"broadcaster_id", broadcasterID},
                {"sender_id", botConfig.senderID},
                {"message", parsedMessage},
                {"reply_parent_message_id", replyId},
            }};

            NetworkRequest("https://api.twitch.tv/helix/chat/messages",
                           NetworkRequestType::Post)
                .timeout(10000)
                .maximumResponseSize(64 * 1024)
                .followRedirects(false)
                .header("Authorization", "Bearer " + botConfig.appToken)
                .header("Client-Id", botConfig.clientId)
                .header("Content-Type", "application/json")
                .payload(QJsonDocument(json).toJson())
                .onSuccess([weak = weakOf<Channel>(this), parsedMessage,
                            replyId, botSenderID](const NetworkResult &result) {
                    auto channel =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                    if (!channel)
                    {
                        return;
                    }

                    auto responseJson = result.parseJson();
                    auto data = responseJson.value("data").toArray();
                    if (!data.isEmpty())
                    {
                        auto first = data.first().toObject();
                        if (!first.value("is_sent").toBool())
                        {
                            qCWarning(chatterinoTwitch)
                                << "Bot badge reply was dropped:"
                                << first.value("drop_reason").toObject();
                            if (!selectedAccountIsBotBadgeSender(botSenderID))
                            {
                                auto dropReason =
                                    first.value("drop_reason").toObject();
                                auto message =
                                    dropReason.value("message").toString();
                                channel->addSystemMessage(
                                    message.isEmpty()
                                        ? QStringLiteral(
                                              "Bot reply was not sent.")
                                        : QStringLiteral(
                                              "Bot reply dropped: ") +
                                              message);
                                return;
                            }

                            bool messageSent = false;
                            channel->sendReplySignal.invoke(
                                parsedMessage, replyId, messageSent);
                            if (messageSent)
                            {
                                channel->lastSentMessage_ = parsedMessage;
                            }
                            return;
                        }
                    }

                    qCDebug(chatterinoTwitch) << "Bot reply sent via bot badge";
                    channel->lastSentMessage_ = parsedMessage;
                })
                .onError([weak = weakOf<Channel>(this), parsedMessage, replyId,
                          botSenderID](auto result) {
                    auto channel =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                    if (!channel)
                    {
                        return;
                    }

                    qCWarning(chatterinoTwitch)
                        << "Bot badge reply failed:" << result.formatError();
                    if (!selectedAccountIsBotBadgeSender(botSenderID))
                    {
                        auto json = result.parseJson();
                        auto msg = json.value("message").toString();
                        if (msg.isEmpty())
                        {
                            msg = result.formatError();
                        }

                        if (result.status() && *result.status() == 401)
                        {
                            channel->addSystemMessage(
                                "Bot badge token expired or invalid.");
                        }
                        else
                        {
                            channel->addSystemMessage("Bot reply failed: " +
                                                      msg);
                        }
                        return;
                    }

                    bool messageSent = false;
                    channel->sendReplySignal.invoke(parsedMessage, replyId,
                                                    messageSent);
                    if (messageSent)
                    {
                        channel->lastSentMessage_ = parsedMessage;
                    }
                })
                .execute();

            return;
        }

        if (!allowSelectedAccountFallback)
        {
            this->addSystemMessage(
                "Bot reply failed: bot badge setup is unavailable.");
            return;
        }
    }

    sendNormally();
}

bool TwitchChannel::isMod() const
{
    return this->mod_;
}

bool TwitchChannel::isLeadMod() const
{
    return this->leadMod_;
}

bool TwitchChannel::isVip() const
{
    return this->vip_;
}

bool TwitchChannel::isStaff() const
{
    return this->staff_;
}

bool TwitchChannel::isFollowing() const
{
    return this->following_;
}

bool TwitchChannel::isFollowingStatusKnown() const
{
    return this->followingStatusKnown_;
}

void TwitchChannel::setFollowingStatus(bool following,
                                       std::optional<QDateTime> followedAt)
{
    const bool changed = this->followingStatusKnown_ != true ||
                         this->following_ != following ||
                         this->followedAt_ != followedAt;

    this->following_ = following;
    this->followingStatusKnown_ = true;
    this->followedAt_ = std::move(followedAt);
    auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (account && !account->isAnon())
    {
        this->followingStatusUserId_ = account->getUserId();
        detail::rememberFollowingStatus(account->getUserId(), this->roomId(),
                                        following);
    }

    if (changed)
    {
        this->followingStatusChanged.invoke();
    }
}

void TwitchChannel::refreshFollowingStatus(bool force)
{
    if (getApp()->isTest())
    {
        return;
    }

    const auto roomId = this->roomId();
    auto account = getApp()->getAccounts()->twitch.getCurrent();
    const auto userId =
        account && !account->isAnon() ? account->getUserId() : QString();

    auto clearUnknown = [this] {
        const bool changed = this->followingStatusKnown_ || this->following_;
        this->following_ = false;
        this->followingStatusKnown_ = false;
        this->followedAt_.reset();
        this->followingStatusUserId_.clear();
        if (changed)
        {
            this->followingStatusChanged.invoke();
        }
    };

    if (roomId.isEmpty() || userId.isEmpty())
    {
        clearUnknown();
        return;
    }

    if (userId == roomId)
    {
        this->followingStatusUserId_ = userId;
        this->setFollowingStatus(false);
        return;
    }

    if (!force && this->followingStatusKnown_ &&
        this->followingStatusUserId_ == userId)
    {
        return;
    }

    const auto now = QDateTime::currentDateTimeUtc();
    if (!force && this->lastFollowingStatusRefreshAt_.isValid() &&
        this->lastFollowingStatusRefreshAt_.msecsTo(now) <
            FOLLOWING_STATUS_RETRY_INTERVAL_MS)
    {
        return;
    }

    if (this->followingStatusFetchInFlight_.exchange(true))
    {
        return;
    }

    this->lastFollowingStatusRefreshAt_ = now;
    const auto requestUserId = userId;
    const auto requestRoomId = roomId;
    const auto weak = this->weak_from_this();
    const auto authGeneration = this->personalAuthGeneration_;

    getHelix()->getFollowedChannel(
        requestUserId, requestRoomId, &this->lifetimeGuard_,
        [weak, authGeneration, requestUserId, requestRoomId](const auto &chan) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared || shared->personalAuthGeneration_ != authGeneration)
            {
                return;
            }

            shared->followingStatusFetchInFlight_.store(false);

            auto current = getApp()->getAccounts()->twitch.getCurrent();
            const auto currentUserId = current && !current->isAnon()
                                           ? current->getUserId()
                                           : QString();
            if (currentUserId != requestUserId ||
                shared->roomId() != requestRoomId)
            {
                shared->refreshFollowingStatus(true);
                return;
            }

            shared->followingStatusUserId_ = requestUserId;
            shared->setFollowingStatus(
                chan.has_value(),
                chan ? std::optional<QDateTime>(chan->followedAt)
                     : std::nullopt);
        },
        [weak, authGeneration](const auto &error) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared || shared->personalAuthGeneration_ != authGeneration)
            {
                return;
            }

            shared->followingStatusFetchInFlight_.store(false);
            qCDebug(chatterinoTwitch)
                << "Failed to refresh following status for" << shared->getName()
                << ':' << error;
        });
}

void TwitchChannel::setMod(bool value)
{
    assertInGuiThread();
    ++this->moderatorStatusRevision_;
    if (this->mod_ != value)
    {
        this->mod_ = value;

        this->userStateChanged.invoke();
    }
}

void TwitchChannel::setLeadMod(bool value, bool known)
{
    if (this->leadMod_ != value || this->leadModStatusKnown_ != known)
    {
        const bool changedValue = this->leadMod_ != value;
        const bool wasKnown = this->leadModStatusKnown_;

        this->leadMod_ = value;
        this->leadModStatusKnown_ = known;
        if (known)
        {
            this->leadModLookupAttempted_ = true;
        }
        else if (changedValue || wasKnown)
        {
            this->leadModLookupAttempted_ = false;
        }

        if (changedValue)
        {
            this->userStateChanged.invoke();
        }
    }
}

void TwitchChannel::refreshLeadModStatus(bool force)
{
    const bool needsLeadModForUsercardActions =
        getSettings()->hideModActionsOnModUsercards &&
        getSettings()->showModActionsOnModUsercardsAsLeadMod;
    if (!getSettings()->showLeadModRoleButtons &&
        !needsLeadModForUsercardActions)
    {
        return;
    }

    if (this->leadModStatusKnown_ && !force)
    {
        return;
    }

    if (this->isBroadcaster())
    {
        this->setLeadMod(false, true);
        return;
    }

    if (this->getName().isEmpty())
    {
        return;
    }

    auto auth = MoltorinoAuth::resolveCurrentUserToken();
    if (!auth.hasToken())
    {
        this->setLeadMod(false, true);
        return;
    }
    const auto requestToken = auth.token;

    if (this->leadModLookupAttempted_ && !force)
    {
        return;
    }

    const auto now = QDateTime::currentDateTimeUtc();
    if (!force && this->lastLeadModRefreshAt_.isValid() &&
        this->lastLeadModRefreshAt_.msecsTo(now) < LEAD_MOD_RETRY_INTERVAL_MS)
    {
        return;
    }

    if (this->leadModFetchInFlight_.exchange(true))
    {
        return;
    }
    this->leadModLookupAttempted_ = true;
    this->lastLeadModRefreshAt_ = now;

    const auto weak = this->weak_from_this();
    const auto authGeneration = this->personalAuthGeneration_;
    TwitchGql::getChannelSelfData(
        this->getName(), this->roomId(), requestToken,
        [weak, authGeneration, requestToken](GqlChannelSelfData data) {
            runInGuiThread([weak, authGeneration, requestToken, data] {
                auto shared = weak.lock();
                if (!shared)
                {
                    return;
                }

                auto *channel = dynamic_cast<TwitchChannel *>(shared.get());
                if (!channel ||
                    channel->personalAuthGeneration_ != authGeneration)
                {
                    return;
                }

                channel->leadModFetchInFlight_.store(false);

                const auto currentAuth =
                    MoltorinoAuth::resolveCurrentUserToken();
                if (!currentAuth.hasToken() ||
                    currentAuth.token != requestToken)
                {
                    channel->setLeadMod(false, false);
                    channel->leadModLookupAttempted_ = false;
                    channel->refreshLeadModStatus(true);
                    return;
                }

                channel->setLeadMod(data.isLeadModerator, true);
            });
        },
        [weak, authGeneration](const QString &error) {
            runInGuiThread([weak, authGeneration, error] {
                auto shared = weak.lock();
                if (!shared)
                {
                    return;
                }

                auto *channel = dynamic_cast<TwitchChannel *>(shared.get());
                if (!channel ||
                    channel->personalAuthGeneration_ != authGeneration)
                {
                    return;
                }

                channel->leadModFetchInFlight_.store(false);
                channel->leadModLookupAttempted_ = false;
                qCDebug(chatterinoTwitch)
                    << "[LeadMod] Failed to refresh lead mod status for"
                    << channel->getName() << ':' << error;
            });
        });
}

void TwitchChannel::setVIP(bool value)
{
    if (this->vip_ != value)
    {
        this->vip_ = value;

        this->userStateChanged.invoke();
    }
}

void TwitchChannel::setStaff(bool value)
{
    if (this->staff_ != value)
    {
        this->staff_ = value;

        this->userStateChanged.invoke();
    }
}

bool TwitchChannel::isBroadcaster() const
{
    auto *app = getApp();

    return this->getName() ==
           app->getAccounts()->twitch.getCurrent()->getUserName();
}

bool TwitchChannel::hasHighRateLimit() const
{
    return this->isMod() || this->isBroadcaster() || this->isVip();
}

bool TwitchChannel::canReconnect() const
{
    return true;
}

void TwitchChannel::reconnect()
{
    if (this->isAnonymous())
    {
        getApp()->getTwitch()->reconnectAnonymousChannels();
        return;
    }

    getApp()->getTwitch()->reconnectChannel(this->sharedFromThis());
}

QString TwitchChannel::getCurrentStreamID() const
{
    auto streamStatus = this->accessStreamStatus();
    if (streamStatus->live)
    {
        return streamStatus->streamId;
    }

    return {};
}

QString TwitchChannel::roomId() const
{
    return *this->roomID_.access();
}

void TwitchChannel::setRoomId(const QString &id)
{
    if (*this->roomID_.accessConst() != id)
    {
        *this->roomID_.access() = id;
        this->channelAvatar_->setTwitchUserId(id);
        this->roomIdChanged.invoke();
        // This is intended for tests and benchmarks. See comment in constructor.
        if (!getApp()->isTest())
        {
            this->handleRoomIdChanged();
            this->probeSharedChatSession();
            this->loadRecentMessages();
        }
        this->disconnected_ = false;
        this->lastConnectedAt_ = std::chrono::system_clock::now();
    }
}

SharedAccessGuard<const TwitchChannel::RoomModes>
    TwitchChannel::accessRoomModes() const
{
    return this->roomModes.accessConst();
}

void TwitchChannel::setRoomModes(const RoomModes &newRoomModes)
{
    this->roomModes = newRoomModes;

    // Clear send wait timer when slow mode is disabled
    if (newRoomModes.slowMode == 0)
    {
        this->setSendWait(newRoomModes.slowMode);
    }

    this->roomModesChanged.invoke();
}

SharedAccessGuard<const std::optional<TwitchChannel::PinnedMessage>>
    TwitchChannel::accessPinnedMessage() const
{
    return this->currentPin_.accessConst();
}

void TwitchChannel::setPinnedMessage(std::optional<PinnedMessage> pin)
{
    if (pin && pin->endsAt && pin->endsAt->isValid() &&
        pin->endsAt->toUTC() <= QDateTime::currentDateTimeUtc())
    {
        pin.reset();
    }

    {
        auto locked = this->currentPin_.access();
        if (!locked->has_value() && !pin.has_value())
        {
            this->pinnedMessageExpiryTimer_.stop();
            return;
        }
        *locked = std::move(pin);
    }
    this->schedulePinnedMessageExpiry();
    this->pinnedMessageChanged.invoke();
}

const std::vector<HelixMinimalUser> &
    TwitchChannel::getSharedChatSessionParticipants() const
{
    return this->sharedChatSessionParticipants_;
}

void TwitchChannel::probeSharedChatSession()
{
    const auto now = QDateTime::currentDateTimeUtc();
    if (!this->nextSharedChatSessionUpdateTimer_.isActive() &&
        !this->sharedChatSessionRequestPending_ &&
        (!this->nextSharedChatSessionProbe_.isValid() ||
         now >= this->nextSharedChatSessionProbe_))
    {
        this->nextSharedChatSessionProbe_ = now.addSecs(30);
        this->refreshSharedChatSessionState();
    }
}

void TwitchChannel::refreshSharedChatSessionState()
{
    const auto id = this->roomId();
    const auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (id.isEmpty() || account->isAnon() ||
        this->sharedChatSessionRequestPending_)
    {
        return;
    }
    this->sharedChatSessionRequestPending_ = true;
    auto finished = [weak = this->weakFromThis(), id, account] {
        auto self = weak.lock();
        if (!self)
        {
            return false;
        }
        self->sharedChatSessionRequestPending_ = false;
        const auto current = getApp()->getAccounts()->twitch.getCurrent();
        if (self->roomId() != id || current != account)
        {
            if (!current->isAnon())
            {
                self->nextSharedChatSessionUpdateTimer_.start(0);
            }
            return false;
        }
        const auto interval = std::clamp(
            getSettings()->sharedChatSessionRefreshInterval.getValue(), 5, 999);
        self->nextSharedChatSessionUpdateTimer_.start(interval * 1000);
        return true;
    };
    getHelix()->getSharedChatSession(
        id,
        [weak = this->weakFromThis(), id,
         finished](const HelixSharedChatSession &session) {
            auto self = weak.lock();
            if (!self || !finished())
            {
                return;
            }
            QSet<QString> ids(session.participantIds.begin(),
                              session.participantIds.end());
            ids.remove(id);
            if (ids.empty())
            {
                self->sharedChatSessionParticipantIds_.clear();
                self->sharedChatSessionParticipants_.clear();
                self->nextSharedChatSessionUpdateTimer_.stop();
                self->sharedChatStatusChanged.invoke({});
                return;
            }
            if (ids == self->sharedChatSessionParticipantIds_)
            {
                return;
            }
            self->sharedChatSessionRequestPending_ = true;
            getHelix()->fetchUsers(
                ids.values(), {},
                [weak, id, finished](const auto &users) {
                    auto self = weak.lock();
                    if (!self || !finished())
                    {
                        return;
                    }
                    self->sharedChatSessionParticipantIds_.clear();
                    self->sharedChatSessionParticipants_.clear();
                    for (const auto &user : users)
                    {
                        if (user.id != id)
                        {
                            self->sharedChatSessionParticipantIds_.insert(
                                user.id);
                            self->sharedChatSessionParticipants_.push_back(
                                {user.id, user.login, user.displayName});
                        }
                    }
                    self->sharedChatStatusChanged.invoke(
                        self->sharedChatSessionParticipants_);
                },
                [finished] {
                    finished();
                });
        },
        [finished](auto, const QString &) {
            finished();
        });
}

void TwitchChannel::refreshPinnedMessage()
{
    if (!getSettings()->enablePinnedMessages || this->roomId().isEmpty())
    {
        return;
    }
    if (this->pinnedMessageFetchInFlight_.exchange(true))
    {
        return;
    }
    this->pinnedMessageRefreshTimer_.stop();
    const auto requestGeneration =
        this->pinnedMessageRequestGeneration_.fetch_add(1) + 1;
    auto account = getApp()->getAccounts()->twitch.getCurrent();
    const auto weak = this->weak_from_this();
    TwitchGql::getCurrentPin(
        this->roomId(), account,
        [weak, requestGeneration](std::optional<PinnedMessage> pin) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared || shared->pinnedMessageRequestGeneration_.load() !=
                               requestGeneration)
            {
                return;
            }
            shared->pinnedMessageFetchInFlight_ = false;
            shared->lastPinnedMessageRefreshAt_ =
                QDateTime::currentDateTimeUtc();
            if (pin)
            {
                qCDebug(chatterinoTwitch)
                    << "Found pinned message for" << shared->getName() << ":"
                    << pin->text;
            }
            else
            {
                qCDebug(chatterinoTwitch)
                    << "No pinned message for" << shared->getName();
            }
            shared->pinnedMessageRefreshFailures_ = 0;
            shared->setPinnedMessage(std::move(pin));
        },
        [weak, requestGeneration](const QString &error) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared || shared->pinnedMessageRequestGeneration_.load() !=
                               requestGeneration)
            {
                return;
            }
            shared->pinnedMessageFetchInFlight_ = false;
            qCDebug(chatterinoTwitch) << "Failed to fetch pinned message for"
                                      << shared->getName() << ":" << error;
            const auto failureCount =
                shared->pinnedMessageRefreshFailures_.fetch_add(1);
            if (failureCount >= 2)
            {
                return;
            }

            const auto delayMs = failureCount == 0 ? 1500 : 5000;
            QTimer::singleShot(delayMs, [weak, requestGeneration] {
                if (isAppAboutToQuit())
                {
                    return;
                }

                auto retry =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                if (retry && retry->pinnedMessageRequestGeneration_.load() ==
                                 requestGeneration)
                {
                    retry->refreshPinnedMessage();
                }
            });
        });
}

void TwitchChannel::pinMessage(const QString &messageId, int durationSeconds)
{
    const auto channelID = this->roomId();
    if (channelID.isEmpty())
    {
        this->addSystemMessage(
            "Cannot pin messages before the channel finishes loading.");
        return;
    }
    if (messageId.isEmpty())
    {
        this->addSystemMessage("Cannot pin a message without its Twitch ID.");
        return;
    }

    const auto weak = this->weak_from_this();

    if (!MoltorinoAuth::hasConfiguredAuth())
    {
        auto account = getApp()->getAccounts()->twitch.getCurrent();
        if (!account || account->isAnon() || account->getUserId().isEmpty())
        {
            this->addSystemMessage(
                "You must be logged in to Twitch to pin messages.");
            return;
        }
        if (durationSeconds > 0 && durationSeconds < 30)
        {
            this->addSystemMessage(
                "Native Twitch pins must last at least 30 seconds.");
            return;
        }

        this->invalidatePinnedMessageRefresh();
        const auto mutationGeneration =
            this->pinnedMessageRequestGeneration_.load();
        getHelix()->pinChatMessage(
            channelID, account->getUserId(), messageId,
            nativePinDuration(durationSeconds),
            [weak, mutationGeneration] {
                if (auto shared =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                    shared && shared->pinnedMessageRequestGeneration_.load() ==
                                  mutationGeneration)
                {
                    shared->schedulePinnedMessageRefresh(750);
                }
            },
            [weak, mutationGeneration](HelixPinMessageError error,
                                       const QString &message) {
                if (auto shared =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock()))
                {
                    shared->addSystemMessage(
                        "Failed to pin message: " +
                        nativePinErrorText("pin the message", error, message));
                    if (shared->pinnedMessageRequestGeneration_.load() ==
                            mutationGeneration &&
                        (error == HelixPinMessageError::Unknown ||
                         error == HelixPinMessageError::Forwarded))
                    {
                        shared->schedulePinnedMessageRefresh(750);
                    }
                }
            });
        return;
    }

    QString authError;
    auto auth = MoltorinoAuth::resolveModerationToken(
        channelID, this->getName(), &authError);
    if (!auth.hasToken())
    {
        this->addSystemMessage(authError);
        return;
    }

    this->invalidatePinnedMessageRefresh();
    const auto mutationGeneration =
        this->pinnedMessageRequestGeneration_.load();
    TwitchGql::pinMessage(
        channelID, messageId, durationSeconds, auth.token,
        [weak, mutationGeneration]() {
            if (auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                shared && shared->pinnedMessageRequestGeneration_.load() ==
                              mutationGeneration)
            {
                shared->schedulePinnedMessageRefresh(750);
            }
        },
        [weak](const QString &error) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared)
            {
                return;
            }
            shared->addSystemMessage(
                "Failed to pin message: " +
                normalizeMoltorinoAuthError("pinning messages", error));
        });
}

void TwitchChannel::unpinMessage()
{
    std::optional<PinnedMessage> pin;
    {
        auto pinGuard = this->accessPinnedMessage();
        pin = *pinGuard;
    }
    if (pin)
    {
        this->unpinKnownMessage(std::move(*pin));
        return;
    }

    const auto channelID = this->roomId();
    if (channelID.isEmpty())
    {
        this->addSystemMessage("Cannot check the current pin before the "
                               "channel finishes loading.");
        return;
    }

    this->invalidatePinnedMessageRefresh();

    this->pinnedMessageFetchInFlight_ = true;
    const auto requestGeneration =
        this->pinnedMessageRequestGeneration_.fetch_add(1) + 1;
    const auto weak = this->weak_from_this();
    TwitchGql::getCurrentPin(
        channelID, getApp()->getAccounts()->twitch.getCurrent(),
        [weak, requestGeneration](std::optional<PinnedMessage> loadedPin) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared || shared->pinnedMessageRequestGeneration_.load() !=
                               requestGeneration)
            {
                return;
            }
            shared->pinnedMessageFetchInFlight_ = false;
            shared->lastPinnedMessageRefreshAt_ =
                QDateTime::currentDateTimeUtc();
            if (!loadedPin)
            {
                shared->setPinnedMessage(std::nullopt);
                shared->addSystemMessage(
                    "No message is currently pinned to unpin.");
                return;
            }

            if (loadedPin->endsAt && loadedPin->endsAt->isValid() &&
                loadedPin->endsAt->toUTC() <= QDateTime::currentDateTimeUtc())
            {
                shared->setPinnedMessage(std::nullopt);
                shared->addSystemMessage(
                    "No message is currently pinned to unpin.");
                return;
            }

            auto pin = std::move(*loadedPin);
            shared->setPinnedMessage(pin);
            shared->unpinKnownMessage(std::move(pin));
        },
        [weak, requestGeneration](const QString &error) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared || shared->pinnedMessageRequestGeneration_.load() !=
                               requestGeneration)
            {
                return;
            }
            shared->pinnedMessageFetchInFlight_ = false;
            shared->addSystemMessage(
                "Could not load the current pin before unpinning: " + error);
        });
}

void TwitchChannel::keepPinned()
{
    std::optional<PinnedMessage> pin;
    {
        auto pinGuard = this->accessPinnedMessage();
        pin = *pinGuard;
    }
    if (!pin)
    {
        return;
    }

    const auto channelID = this->roomId();
    if (channelID.isEmpty())
    {
        this->addSystemMessage("Cannot update pinned messages before the "
                               "channel finishes loading.");
        return;
    }

    const auto weak = this->weak_from_this();

    if (!MoltorinoAuth::hasConfiguredAuth())
    {
        auto account = getApp()->getAccounts()->twitch.getCurrent();
        if (!account || account->isAnon() || account->getUserId().isEmpty())
        {
            this->addSystemMessage(
                "You must be logged in to Twitch to update pinned messages.");
            return;
        }
        if (pin->messageId.isEmpty())
        {
            this->addSystemMessage("The current pin is missing its message ID. "
                                   "Refresh it and try again.");
            return;
        }

        this->invalidatePinnedMessageRefresh();
        const auto mutationGeneration =
            this->pinnedMessageRequestGeneration_.load();
        getHelix()->updatePinnedChatMessage(
            channelID, account->getUserId(), pin->messageId, std::nullopt,
            [weak, mutationGeneration] {
                if (auto shared =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                    shared && shared->pinnedMessageRequestGeneration_.load() ==
                                  mutationGeneration)
                {
                    shared->schedulePinnedMessageRefresh(750);
                }
            },
            [weak, mutationGeneration](HelixPinMessageError error,
                                       const QString &message) {
                if (auto shared =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock()))
                {
                    shared->addSystemMessage(
                        "Failed to keep message pinned: " +
                        nativePinErrorText("keep the message pinned", error,
                                           message));
                    if (shared->pinnedMessageRequestGeneration_.load() ==
                            mutationGeneration &&
                        (error == HelixPinMessageError::Unknown ||
                         error == HelixPinMessageError::Forwarded))
                    {
                        shared->schedulePinnedMessageRefresh(750);
                    }
                }
            });
        return;
    }

    QString authError;
    auto auth = MoltorinoAuth::resolveModerationToken(
        channelID, this->getName(), &authError);
    if (!auth.hasToken())
    {
        this->addSystemMessage(authError);
        return;
    }
    if (pin->pinId.isEmpty())
    {
        this->addSystemMessage("The current pin is missing its Twitch pin ID. "
                               "Refresh it and try again.");
        return;
    }

    this->invalidatePinnedMessageRefresh();
    const auto mutationGeneration =
        this->pinnedMessageRequestGeneration_.load();
    TwitchGql::updatePinnedMessage(
        pin->pinId, std::nullopt, auth.token,
        [weak, mutationGeneration] {
            if (auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                shared && shared->pinnedMessageRequestGeneration_.load() ==
                              mutationGeneration)
            {
                shared->schedulePinnedMessageRefresh(750);
            }
        },
        [weak](const QString &error) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared)
            {
                return;
            }
            shared->addSystemMessage(
                "Failed to keep message pinned: " +
                normalizeMoltorinoAuthError("changing pin duration", error));
        });
}

bool TwitchChannel::isLive() const
{
    return this->streamStatus_.accessConst()->live;
}

bool TwitchChannel::isRerun() const
{
    return this->streamStatus_.accessConst()->rerun;
}

SharedAccessGuard<const TwitchChannel::StreamStatus>
    TwitchChannel::accessStreamStatus() const
{
    return this->streamStatus_.accessConst();
}

std::optional<EmotePtr> TwitchChannel::twitchEmote(const EmoteName &name) const
{
    auto emotes = this->localTwitchEmotes();
    auto it = emotes->find(name);

    if (it == emotes->end())
    {
        return getApp()->getAccounts()->twitch.getCurrent()->twitchEmote(name);
    }
    return it->second;
}

std::optional<EmotePtr> TwitchChannel::bttvEmote(const EmoteName &name) const
{
    auto emotes = this->bttvEmotes_.get();
    auto it = emotes->find(name);

    if (it == emotes->end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::optional<EmotePtr> TwitchChannel::ffzEmote(const EmoteName &name) const
{
    auto emotes = this->ffzEmotes_.get();
    auto it = emotes->find(name);

    if (it == emotes->end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::optional<EmotePtr> TwitchChannel::seventvEmote(const EmoteName &name) const
{
    auto emotes = this->seventvEmotes_.get();
    auto it = emotes->find(name);

    if (it == emotes->end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::shared_ptr<const EmoteMap> TwitchChannel::localTwitchEmotes() const
{
    return this->localTwitchEmotes_.get();
}

std::shared_ptr<const EmoteMap> TwitchChannel::bttvEmotes() const
{
    return this->bttvEmotes_.get();
}

std::shared_ptr<const EmoteMap> TwitchChannel::ffzEmotes() const
{
    return this->ffzEmotes_.get();
}

std::shared_ptr<const EmoteMap> TwitchChannel::seventvEmotes() const
{
    return this->seventvEmotes_.get();
}

const QString &TwitchChannel::seventvUserID() const
{
    return this->seventvUserID_;
}
const QString &TwitchChannel::seventvEmoteSetID() const
{
    return this->seventvEmoteSetID_;
}

void TwitchChannel::joinBttvChannel() const
{
    if (getApp()->getBttvLiveUpdates())
    {
        const auto currentAccount =
            getApp()->getAccounts()->twitch.getCurrent();
        QString userID;
        if (currentAccount && !currentAccount->isAnon())
        {
            userID = currentAccount->getUserId();
        }
        getApp()->getBttvLiveUpdates()->joinChannel(this->roomId(), userID);
    }
}

void TwitchChannel::addBttvEmote(
    const BttvLiveUpdateEmoteUpdateAddMessage &message)
{
    auto emote = BttvEmotes::addEmote(this->getDisplayName(), this->bttvEmotes_,
                                      message);

    this->addOrReplaceLiveUpdatesAddRemove(true, "BTTV", QString() /*actor*/,
                                           emote->name.string);
}

void TwitchChannel::updateBttvEmote(
    const BttvLiveUpdateEmoteUpdateAddMessage &message)
{
    auto updated = BttvEmotes::updateEmote(this->getDisplayName(),
                                           this->bttvEmotes_, message);
    if (!updated)
    {
        return;
    }

    const auto [oldEmote, newEmote] = *updated;
    if (oldEmote->name == newEmote->name)
    {
        return;  // only the creator changed
    }

    auto builder = MessageBuilder(liveUpdatesUpdateEmoteMessage, "BTTV",
                                  QString() /* actor */, newEmote->name.string,
                                  oldEmote->name.string);
    this->addMessage(builder.release(), MessageContext::Original);
}

void TwitchChannel::removeBttvEmote(
    const BttvLiveUpdateEmoteRemoveMessage &message)
{
    auto removed = BttvEmotes::removeEmote(this->bttvEmotes_, message);
    if (!removed)
    {
        return;
    }

    this->addOrReplaceLiveUpdatesAddRemove(false, "BTTV", QString() /*actor*/,
                                           (*removed)->name.string);
}

void TwitchChannel::addSeventvEmote(
    const seventv::eventapi::EmoteAddDispatch &dispatch)
{
    if (!SeventvEmotes::addEmote(this->seventvEmotes_, dispatch))
    {
        return;
    }

    this->addOrReplaceLiveUpdatesAddRemove(
        true, "7TV", dispatch.actorName, dispatch.emoteJson["name"].toString());
}

void TwitchChannel::updateSeventvEmote(
    const seventv::eventapi::EmoteUpdateDispatch &dispatch)
{
    if (!SeventvEmotes::updateEmote(this->seventvEmotes_, dispatch))
    {
        return;
    }

    auto builder =
        MessageBuilder(liveUpdatesUpdateEmoteMessage, "7TV", dispatch.actorName,
                       dispatch.emoteName, dispatch.oldEmoteName);
    this->addMessage(builder.release(), MessageContext::Original);
}

void TwitchChannel::removeSeventvEmote(
    const seventv::eventapi::EmoteRemoveDispatch &dispatch)
{
    auto removed = SeventvEmotes::removeEmote(this->seventvEmotes_, dispatch);
    if (!removed)
    {
        return;
    }

    this->addOrReplaceLiveUpdatesAddRemove(false, "7TV", dispatch.actorName,
                                           (*removed)->name.string);
}

void TwitchChannel::updateSeventvUser(
    const seventv::eventapi::UserConnectionUpdateDispatch &dispatch)
{
    if (dispatch.connectionIndex != this->seventvUserTwitchConnectionIndex_)
    {
        // A different connection was updated
        return;
    }

    this->updateSeventvData(this->seventvUserID_, dispatch.emoteSetID);
    SeventvEmotes::getEmoteSet(
        dispatch.emoteSetID,
        [weak = this->weakFromThis(), dispatch](auto &&emotes,
                                                const auto &name) {
            postToThread([weak, dispatch, emotes, name]() {
                if (auto shared = weak.lock();
                    shared && shared->seventvEmoteSetID_ == dispatch.emoteSetID)
                {
                    shared->seventvEmotes_.set(
                        std::make_shared<EmoteMap>(emotes));
                    auto builder =
                        MessageBuilder(liveUpdatesUpdateEmoteSetMessage, "7TV",
                                       dispatch.actorName, name);
                    shared->addMessage(builder.release(),
                                       MessageContext::Original);
                }
            });
        },
        [weak = this->weakFromThis(),
         emoteSetID = dispatch.emoteSetID](const auto &reason) {
            postToThread([weak, emoteSetID, reason]() {
                if (auto shared = weak.lock();
                    shared && shared->seventvEmoteSetID_ == emoteSetID)
                {
                    shared->seventvEmotes_.set(EMPTY_EMOTE_MAP);
                    shared->addSystemMessage(
                        QString("Failed updating 7TV emote set (%1).")
                            .arg(reason));
                }
            });
        });
}

void TwitchChannel::updateSeventvData(const QString &newUserID,
                                      const QString &newEmoteSetID)
{
    if (this->seventvUserID_ == newUserID &&
        this->seventvEmoteSetID_ == newEmoteSetID)
    {
        return;
    }

    const auto oldUserID = makeConditionedOptional(
        !this->seventvUserID_.isEmpty() && this->seventvUserID_ != newUserID,
        this->seventvUserID_);
    const auto oldEmoteSetID =
        makeConditionedOptional(!this->seventvEmoteSetID_.isEmpty() &&
                                    this->seventvEmoteSetID_ != newEmoteSetID,
                                this->seventvEmoteSetID_);

    this->seventvUserID_ = newUserID;
    this->seventvEmoteSetID_ = newEmoteSetID;
    runInGuiThread([this, oldUserID, oldEmoteSetID]() {
        if (getApp()->getSeventvEventAPI())
        {
            getApp()->getSeventvEventAPI()->subscribeUser(
                this->seventvUserID_, this->seventvEmoteSetID_);

            if (oldUserID || oldEmoteSetID)
            {
                getApp()->getTwitch()->dropSeventvChannel(
                    oldUserID.value_or(QString()),
                    oldEmoteSetID.value_or(QString()));
            }
        }
    });
}

void TwitchChannel::addOrReplaceLiveUpdatesAddRemove(bool isEmoteAdd,
                                                     const QString &platform,
                                                     const QString &actor,
                                                     const QString &emoteName,
                                                     const QDateTime &now)
{
    if (this->tryReplaceLastLiveUpdateAddOrRemove(
            isEmoteAdd ? MessageFlag::LiveUpdatesAdd
                       : MessageFlag::LiveUpdatesRemove,
            platform, actor, emoteName, now))
    {
        return;
    }

    this->lastLiveUpdateEmoteNames_ = {emoteName};

    MessagePtr msg;
    if (isEmoteAdd)
    {
        msg = MessageBuilder(liveUpdatesAddEmoteMessage, platform, actor,
                             this->lastLiveUpdateEmoteNames_, now)
                  .release();
    }
    else
    {
        msg = MessageBuilder(liveUpdatesRemoveEmoteMessage, platform, actor,
                             this->lastLiveUpdateEmoteNames_, now)
                  .release();
    }
    this->lastLiveUpdateEmotePlatform_ = platform;
    this->lastLiveUpdateMessage_ = msg;
    this->lastLiveUpdateEmoteActor_ = actor;
    this->addMessage(msg, MessageContext::Original);
}

bool TwitchChannel::tryReplaceLastLiveUpdateAddOrRemove(
    MessageFlag op, const QString &platform, const QString &actor,
    const QString &emoteName, const QDateTime &now)
{
    if (this->lastLiveUpdateEmotePlatform_ != platform)
    {
        return false;
    }
    auto last = this->lastLiveUpdateMessage_.lock();
    if (!last || !last->flags.has(op) ||
        last->serverReceivedTime < now.addSecs(-5) || last->loginName != actor)
    {
        return false;
    }
    // Update the message
    this->lastLiveUpdateEmoteNames_.push_back(emoteName);

    auto makeReplacement = [&](MessageFlag op) -> MessageBuilder {
        if (op == MessageFlag::LiveUpdatesAdd)
        {
            return {
                liveUpdatesAddEmoteMessage,      platform, last->loginName,
                this->lastLiveUpdateEmoteNames_, now,
            };
        }

        // op == RemoveEmoteMessage
        return {
            liveUpdatesRemoveEmoteMessage,   platform, last->loginName,
            this->lastLiveUpdateEmoteNames_, now,
        };
    };

    auto replacement = makeReplacement(op);

    replacement->flags = last->flags;

    auto msg = replacement.release();
    this->lastLiveUpdateMessage_ = msg;
    this->replaceMessage(last, msg);

    return true;
}

void TwitchChannel::messageRemovedFromStart(const MessagePtr &msg)
{
    if (msg->id == this->shownChatWarningMessageId_)
    {
        this->shownChatWarningMessageId_.clear();
    }

    if (msg->replyThread)
    {
        if (msg->replyThread->liveCount(msg) == 0)
        {
            this->threads_.erase(msg->replyThread->rootId());
        }
    }
}

const QString &TwitchChannel::subscriptionUrl()
{
    return this->subscriptionUrl_;
}

const QString &TwitchChannel::channelUrl()
{
    return this->channelUrl_;
}

const QString &TwitchChannel::popoutPlayerUrl()
{
    return this->popoutPlayerUrl_;
}

bool TwitchChannel::setLive(bool newLiveStatus)
{
    auto guard = this->streamStatus_.access();
    if (guard->live == newLiveStatus)
    {
        return false;
    }
    guard->live = newLiveStatus;
    if (!newLiveStatus)
    {
        // A rerun is just a fancy livestream
        guard->rerun = false;
    }

    return true;
}

void TwitchChannel::markConnected()
{
    if (this->lastConnectedAt_.has_value() && !this->disconnected_)
    {
        this->lastConnectedAt_ = std::chrono::system_clock::now();
    }
}

void TwitchChannel::markDisconnected()
{
    if (this->roomId().isEmpty())
    {
        // we were never joined in the first place
        return;
    }

    this->leadModLookupAttempted_ = false;
    this->lastLeadModRefreshAt_ = QDateTime();
    this->setLeadMod(false, false);
    this->disconnected_ = true;
}

void TwitchChannel::loadRecentMessages()
{
    if (!getSettings()->loadTwitchMessageHistoryOnConnect)
    {
        return;
    }

    if (this->loadingRecentMessages_.test_and_set())
    {
        return;  // already loading
    }

    auto weak = this->weakFromThis();
    recentmessages::load(
        this->getName(), weak,
        [weak](const auto &messages) {
            assert(!isAppAboutToQuit());
            auto tc = weak.lock();
            if (!tc)
            {
                return;
            }

            tc->addMessagesAtStart(messages);
            tc->loadingRecentMessages_.clear();

            std::vector<MessagePtr> msgs;
            for (const auto &msg : messages)
            {
                const auto highlighted =
                    msg->flags.has(MessageFlag::Highlighted);
                const auto showInMentions =
                    msg->flags.has(MessageFlag::ShowInMentions);
                if (highlighted && showInMentions)
                {
                    msgs.push_back(msg);
                }
            }

            getApp()->getTwitch()->getMentionsChannel()->fillInMissingMessages(
                msgs);
        },
        [weak]() {
            auto shared = weak.lock();
            if (!shared)
            {
                return;
            }

            shared->loadingRecentMessages_.clear();
        },
        getSettings()->twitchMessageHistoryLimit.getValue(), std::nullopt,
        std::nullopt, false);
}

void TwitchChannel::loadRecentMessagesReconnect()
{
    if (!getSettings()->loadTwitchMessageHistoryOnConnect)
    {
        return;
    }

    if (this->loadingRecentMessages_.test_and_set())
    {
        return;  // already loading
    }

    const auto now = std::chrono::system_clock::now();
    int limit = getSettings()->twitchMessageHistoryLimit.getValue();
    if (this->lastConnectedAt_.has_value())
    {
        // calculate how many messages could have occurred
        // while we were not connected to the channel
        // assuming a maximum of 10 messages per second
        const auto secondsSinceDisconnect =
            std::chrono::duration_cast<std::chrono::seconds>(
                now - this->lastConnectedAt_.value())
                .count();
        limit = static_cast<int>(std::min<qint64>(
            (std::clamp<qint64>(secondsSinceDisconnect, 0, limit) + 1) * 10,
            limit));
    }

    auto weak = this->weakFromThis();
    recentmessages::load(
        this->getName(), weak,
        [weak](const auto &messages) {
            auto shared = weak.lock();
            if (!shared)
            {
                return;
            }

            shared->fillInMissingMessages(messages);
            shared->loadingRecentMessages_.clear();
        },
        [weak]() {
            auto shared = weak.lock();
            if (!shared)
            {
                return;
            }

            shared->loadingRecentMessages_.clear();
        },
        limit, this->lastConnectedAt_, now, true);
}

void TwitchChannel::watchActivityFollows(bool watch)
{
    this->activityFollowWatchers_ += watch ? 1 : -1;
    assert(this->activityFollowWatchers_ >= 0);
    if (this->activityFollowWatchers_ == 0)
    {
        this->activityFollowHandle_.reset();
        this->activityModerator_.clear();
    }
    else if (watch && this->activityFollowWatchers_ == 1)
    {
        this->refreshActivityFollows();
    }
}

bool TwitchChannel::acceptActivityFollow(const QString &moderator,
                                         const QString &messageID)
{
    if (!this->activityFollowHandle_ || this->activityModerator_ != moderator ||
        this->recentFollows_.contains(messageID))
    {
        return false;
    }
    this->recentFollows_.insert(messageID, new bool(true));
    return true;
}

void TwitchChannel::refreshActivityFollows()
{
    if (!this->activityFollowWatchers_)
    {
        return;
    }
    MoltorinoAuthToken auth;
    auto room = this->roomId();
    if (!room.isEmpty() && !this->isReadingAnonymously() &&
        !getApp()->getAccounts()->twitch.getCurrent()->isAnon())
    {
        auth = MoltorinoAuth::resolveModerationToken(room, this->getName());
        if (!auth.hasToken() && this->hasModRights())
        {
            auth = MoltorinoAuth::resolveSelectedUserToken();
        }
    }
    if (!auth.hasToken() || auth.legacy || auth.userId.isEmpty() ||
        auth.clientId.isEmpty())
    {
        this->activityFollowHandle_.reset();
        this->activityModerator_.clear();
        return;
    }
    auto helix = std::make_shared<Helix>();
    helix->update(auth.clientId, auth.token);
    this->activityModerator_ = auth.userId;
    this->activityFollowHandle_ = getApp()->getEventSub()->subscribe({
        .subscriptionType = "channel.follow",
        .subscriptionVersion = "2",
        .ownerTwitchUserID = auth.userId,
        .conditions = {{"broadcaster_user_id", room},
                       {"moderator_user_id", auth.userId}},
        .clientID = auth.clientId,
        .helix = std::move(helix),
    });
}

void TwitchChannel::refreshPubSub()
{
    if (getApp()->isTest())
    {
        return;
    }

    this->refreshActivityFollows();
    this->refreshShoutoutSubscriptions();

    auto resetEventSubHandles = [this] {
        this->eventSubChannelModerateHandle.reset();
        this->eventSubAutomodMessageHoldHandle.reset();
        this->eventSubAutomodMessageUpdateHandle.reset();
        this->eventSubSuspiciousUserMessageHandle.reset();
        this->eventSubSuspiciousUserUpdateHandle.reset();
        this->eventSubChannelChatUserMessageHoldHandle.reset();
        this->eventSubChannelChatUserMessageUpdateHandle.reset();
    };

    auto roomId = this->roomId();
    if (roomId.isEmpty())
    {
        return;
    }

    if (getSettings()->enablePinnedMessages)
    {
        getApp()->getTwitchPubSub()->listenToPinnedChatUpdates(roomId);
    }

    if (this->isReadingAnonymously())
    {
        resetEventSubHandles();
        return;
    }

    auto currentAccount = getApp()->getAccounts()->twitch.getCurrent();

    getApp()->getTwitchPubSub()->listenToChannelPointRewards(roomId);

    if (getSettings()->enablePredictions)
    {
        getApp()->getTwitchPubSub()->listenToPredictions(roomId);
    }
    if (getSettings()->enablePolls)
    {
        getApp()->getTwitchPubSub()->listenToPolls(roomId);
    }
    if (getSettings()->showRaidStatusAboveInput)
    {
        getApp()->getTwitchPubSub()->listenToRaids(roomId);
    }
    if (getSettings()->showHypeTrainBar || getSettings()->showHypeTrainMessages)
    {
        getApp()->getTwitchPubSub()->listenToHypeTrain(roomId);
    }

    const auto currentUserId = currentAccount->getUserId();
    if (!currentAccount->isAnon() && !currentUserId.isEmpty())
    {
        auto auth = MoltorinoAuth::resolveCurrentUserToken();
        if (auth.hasToken())
        {
            const auto authUserId =
                auth.userId.isEmpty() ? currentUserId : auth.userId;
            getApp()->getTwitchPubSub()->forgetOtherUserAuthenticatedTopics(
                authUserId);
            getApp()->getTwitchPubSub()->listenToChatWarnings(authUserId,
                                                              auth.token);

            // Chillerino: raider highlights, like Twitch web (mods and
            // broadcaster only)
            if (this->isMod() || this->isBroadcaster())
            {
                getApp()->getTwitchPubSub()->listenToChatHighlights(
                    authUserId, roomId, auth.token);
                // Chillerino: for the activity and mod actions windows
                getApp()->getTwitchPubSub()->listenToShoutouts(roomId,
                                                               auth.token);
                getApp()->getTwitchPubSub()->listenToUnbanRequests(
                    authUserId, roomId, auth.token);
            }

            if (getSettings()->enablePredictions)
            {
                getApp()->getTwitchPubSub()->listenToUserPredictions(
                    authUserId, auth.token);
            }

            if (getSettings()->enableChannelPointsDisplay)
            {
                getApp()->getTwitchPubSub()->listenToUserChannelPoints(
                    authUserId, auth.token);
            }
        }
        else
        {
            getApp()->getTwitchPubSub()->forgetOtherUserAuthenticatedTopics(
                QString());
        }
    }

    if (currentAccount->isAnon())
    {
        getApp()->getTwitchPubSub()->forgetOtherUserAuthenticatedTopics(
            QString());
        resetEventSubHandles();
        return;
    }

    const auto &currentTwitchUserID = currentAccount->getUserId();

    if (this->hasModRights())
    {
        this->eventSubChannelModerateHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "channel.moderate",
                .subscriptionVersion = "2",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "moderator_user_id",
                            currentTwitchUserID,
                        },
                    },
            });
        this->eventSubAutomodMessageHoldHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "automod.message.hold",
                .subscriptionVersion = "2",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "moderator_user_id",
                            currentTwitchUserID,
                        },
                    },
            });
        this->eventSubAutomodMessageUpdateHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "automod.message.update",
                .subscriptionVersion = "2",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "moderator_user_id",
                            currentTwitchUserID,
                        },
                    },
            });
        this->eventSubSuspiciousUserMessageHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "channel.suspicious_user.message",
                .subscriptionVersion = "1",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "moderator_user_id",
                            currentTwitchUserID,
                        },
                    },
            });
        this->eventSubSuspiciousUserUpdateHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "channel.suspicious_user.update",
                .subscriptionVersion = "1",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "moderator_user_id",
                            currentTwitchUserID,
                        },
                    },
            });

        this->eventSubChannelChatUserMessageHoldHandle.reset();
        this->eventSubChannelChatUserMessageUpdateHandle.reset();
    }
    else
    {
        this->eventSubChannelModerateHandle.reset();
        this->eventSubAutomodMessageHoldHandle.reset();
        this->eventSubAutomodMessageUpdateHandle.reset();
        this->eventSubSuspiciousUserMessageHandle.reset();
        this->eventSubSuspiciousUserUpdateHandle.reset();

        this->eventSubChannelChatUserMessageHoldHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "channel.chat.user_message_hold",
                .subscriptionVersion = "1",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "user_id",
                            currentTwitchUserID,
                        },
                    },
            });

        this->eventSubChannelChatUserMessageUpdateHandle =
            getApp()->getEventSub()->subscribe(eventsub::SubscriptionRequest{
                .subscriptionType = "channel.chat.user_message_update",
                .subscriptionVersion = "1",
                .ownerTwitchUserID = currentTwitchUserID,
                .conditions =
                    {
                        {
                            "broadcaster_user_id",
                            roomId,
                        },
                        {
                            "user_id",
                            currentTwitchUserID,
                        },
                    },
            });
    }
}

void TwitchChannel::addReplyThread(const std::shared_ptr<MessageThread> &thread)
{
    this->threads_[thread->rootId()] = thread;
}

const std::unordered_map<QString, std::weak_ptr<MessageThread>> &
    TwitchChannel::threads() const
{
    return this->threads_;
}

std::shared_ptr<MessageThread> TwitchChannel::getOrCreateThread(
    const MessagePtr &message)
{
    assert(message != nullptr);

    auto threadIt = this->threads_.find(message->id);
    if (threadIt != this->threads_.end() && !threadIt->second.expired())
    {
        return threadIt->second.lock();
    }

    auto thread = std::make_shared<MessageThread>(message);
    this->addReplyThread(thread);
    return thread;
}

void TwitchChannel::cleanUpReplyThreads()
{
    for (auto it = this->threads_.begin(), last = this->threads_.end();
         it != last;)
    {
        bool doErase = true;
        if (auto thread = it->second.lock())
        {
            doErase = thread->liveCount() == 0;
        }

        if (doErase)
        {
            it = this->threads_.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

void TwitchChannel::refreshBadges()
{
    if (this->roomId().isEmpty())
    {
        return;
    }

    getHelix()->getChannelBadges(
        this->roomId(),
        // successCallback
        [weak = this->weakFromThis()](const auto &channelBadges) {
            auto shared = weak.lock();
            if (!shared)
            {
                // The channel has been closed inbetween us making the request and the request finishing
                return;
            }

            shared->addTwitchBadgeSets(channelBadges);
        },
        // failureCallback
        [weak = this->weakFromThis()](auto error, const auto &message) {
            auto shared = weak.lock();
            if (!shared)
            {
                // The channel has been closed inbetween us making the request and the request finishing
                return;
            }

            QString errorMessage("Failed to load channel badges - ");

            switch (error)
            {
                case HelixGetChannelBadgesError::Forwarded: {
                    errorMessage += message;
                }
                break;

                // This would most likely happen if the service is down, or if the JSON payload returned has changed format
                case HelixGetChannelBadgesError::Unknown: {
                    errorMessage += "An unknown error has occurred.";
                }
                break;
            }

            shared->addSystemMessage(errorMessage);
        });
}

void TwitchChannel::addTwitchBadgeSets(const HelixChannelBadges &channelBadges)
{
    auto badgeSets = this->badgeSets_.access();

    for (const auto &badgeSet : channelBadges.badgeSets)
    {
        const auto &setID = badgeSet.setID;
        for (const auto &version : badgeSet.versions)
        {
            auto emote = Emote{
                .name = EmoteName{},
                .images =
                    ImageSet{
                        Image::fromUrl(version.imageURL1x, 1, BASE_BADGE_SIZE),
                        Image::fromUrl(version.imageURL2x, .5,
                                       BASE_BADGE_SIZE * 2),
                        Image::fromUrl(version.imageURL4x, .25,
                                       BASE_BADGE_SIZE * 4),
                    },
                .tooltip = Tooltip{version.title},
                .homePage = version.clickURL,
            };
            (*badgeSets)[setID][version.id] = std::make_shared<Emote>(emote);
        }
    }
}

void TwitchChannel::refreshCheerEmotes()
{
    getHelix()->getCheermotes(
        this->roomId(),
        [weak = this->weakFromThis()](
            const std::vector<HelixCheermoteSet> &cheermoteSets) {
            auto shared = weak.lock();
            if (!shared)
            {
                return;
            }

            shared->setCheerEmoteSets(cheermoteSets);
        },
        [] {
            // Failure
        });
}

void TwitchChannel::setCheerEmoteSets(
    const std::vector<HelixCheermoteSet> &cheermoteSets)
{
    std::vector<std::shared_ptr<const CheerEmoteSet>> emoteSets;
    emoteSets.reserve(cheermoteSets.size());
    for (const auto &set : cheermoteSets)
    {
        emoteSets.push_back(cachedCheerEmoteSet(set));
    }

    *this->cheerEmoteSets_.access() = std::move(emoteSets);
}

void TwitchChannel::createClip(const QString &title,
                               const std::optional<int> duration)
{
    if (!this->isLive())
    {
        this->addSystemMessage(
            "Cannot create clip while the channel is offline!");
        return;
    }

    // timer has never started, proceed and start it
    if (!this->clipCreationTimer_.isValid())
    {
        this->clipCreationTimer_.start();
    }
    else if (this->clipCreationTimer_.elapsed() < CLIP_CREATION_COOLDOWN ||
             this->isClipCreationInProgress)
    {
        return;
    }

    this->addSystemMessage("Creating clip...");
    this->isClipCreationInProgress = true;

    const auto weak = this->weakFromThis();
    getHelix()->createClip(
        this->roomId(), title, duration,
        // successCallback
        [weak](const HelixClip &clip) {
            auto channel = weak.lock();
            if (!channel)
            {
                return;
            }

            MessageBuilder builder;
            QString text(
                "Clip created! Copy link to clipboard or edit it in browser.");
            builder.message().messageText = text;
            builder.message().searchText = text;
            builder.message().flags.set(MessageFlag::System);

            builder.emplace<TimestampElement>();
            // text
            builder.emplace<TextElement>("Clip created!",
                                         MessageElementFlag::Text,
                                         MessageColor::System);
            // clip link
            builder
                .emplace<TextElement>("Copy link to clipboard",
                                      MessageElementFlag::Text,
                                      MessageColor::Link)
                ->setLink(Link(Link::CopyToClipboard, CLIPS_LINK.arg(clip.id)));
            // separator text
            builder.emplace<TextElement>("or", MessageElementFlag::Text,
                                         MessageColor::System);
            // edit link
            builder
                .emplace<TextElement>("edit it in browser.",
                                      MessageElementFlag::Text,
                                      MessageColor::Link)
                ->setLink(Link(Link::Url, clip.editUrl));

            channel->addMessage(builder.release(), MessageContext::Original);
        },
        // failureCallback
        [weak](auto error, auto errorMessage) {
            auto channel = weak.lock();
            if (!channel)
            {
                return;
            }

            MessageBuilder builder;
            QString text;
            builder.message().flags.set(MessageFlag::System);

            builder.emplace<TimestampElement>();

            switch (error)
            {
                case HelixClipError::ClipsUnavailable: {
                    builder.emplace<TextElement>(
                        CLIPS_FAILURE_CLIPS_UNAVAILABLE_TEXT.arg(errorMessage),
                        MessageElementFlag::Text, MessageColor::System);
                    text =
                        CLIPS_FAILURE_CLIPS_UNAVAILABLE_TEXT.arg(errorMessage);
                }
                break;

                case HelixClipError::ClipsDisabled: {
                    builder.emplace<TextElement>(
                        CLIPS_FAILURE_CLIPS_DISABLED_TEXT,
                        MessageElementFlag::Text, MessageColor::System);
                    text = CLIPS_FAILURE_CLIPS_DISABLED_TEXT;
                }
                break;

                case HelixClipError::ClipsRestricted: {
                    builder.emplace<TextElement>(
                        CLIPS_FAILURE_CLIPS_RESTRICTED_TEXT,
                        MessageElementFlag::Text, MessageColor::System);
                    text = CLIPS_FAILURE_CLIPS_RESTRICTED_TEXT;
                }
                break;

                case HelixClipError::ClipsRestrictedCategory: {
                    builder.emplace<TextElement>(
                        CLIPS_FAILURE_CLIPS_RESTRICTED_CATEGORY_TEXT,
                        MessageElementFlag::Text, MessageColor::System);
                    text = CLIPS_FAILURE_CLIPS_RESTRICTED_CATEGORY_TEXT;
                }
                break;

                case HelixClipError::UserNotAuthenticated: {
                    builder.emplace<TextElement>(
                        CLIPS_FAILURE_NOT_AUTHENTICATED_TEXT,
                        MessageElementFlag::Text, MessageColor::System);
                    builder
                        .emplace<TextElement>(LOGIN_PROMPT_TEXT,
                                              MessageElementFlag::Text,
                                              MessageColor::Link)
                        ->setLink(ACCOUNTS_LINK);
                    text = QString("%1 %2").arg(
                        CLIPS_FAILURE_NOT_AUTHENTICATED_TEXT,
                        LOGIN_PROMPT_TEXT);
                }
                break;

                // This would most likely happen if the service is down, or if the JSON payload returned has changed format
                case HelixClipError::Unknown:
                default: {
                    builder.emplace<TextElement>(
                        CLIPS_FAILURE_UNKNOWN_ERROR_TEXT.arg(errorMessage),
                        MessageElementFlag::Text, MessageColor::System);
                    text = CLIPS_FAILURE_UNKNOWN_ERROR_TEXT.arg(errorMessage);
                }
                break;
            }

            builder.message().messageText = text;
            builder.message().searchText = text;

            channel->addMessage(builder.release(), MessageContext::Original);
        },
        // finallyCallback - this will always execute, so clip creation won't ever be stuck
        [weak] {
            if (auto channel = weak.lock())
            {
                channel->clipCreationTimer_.restart();
                channel->isClipCreationInProgress = false;
            }
        });
}

void TwitchChannel::deleteMessagesAs(const QString &messageID,
                                     TwitchAccount *moderator)
{
    getHelix()->deleteChatMessages(
        this->roomId(), moderator->getUserId(), messageID,
        []() {
            // Success handling, we do nothing: IRC/pubsub will dispatch the correct
            // events to update state for us.
        },
        [lifetime{this->weakFromThis()}, messageID](auto error,
                                                    const auto &message) {
            auto self = lifetime.lock();
            if (!self)
            {
                return;
            }

            QString errorMessage = QString("Failed to delete chat messages - ");

            switch (error)
            {
                case HelixDeleteChatMessagesError::UserMissingScope: {
                    errorMessage +=
                        "Missing required scope. Re-login with your "
                        "account and try again.";
                }
                break;

                case HelixDeleteChatMessagesError::UserNotAuthorized: {
                    errorMessage +=
                        "you don't have permission to perform that action.";
                }
                break;

                case HelixDeleteChatMessagesError::MessageUnavailable: {
                    // Override default message prefix to match with IRC message format
                    errorMessage =
                        QString("The message %1 does not exist, was deleted, "
                                "or is too old to be deleted.")
                            .arg(messageID);
                }
                break;

                case HelixDeleteChatMessagesError::UserNotAuthenticated: {
                    errorMessage += "you need to re-authenticate.";
                }
                break;

                case HelixDeleteChatMessagesError::Forwarded: {
                    errorMessage += message;
                }
                break;

                case HelixDeleteChatMessagesError::Unknown:
                default: {
                    errorMessage += "An unknown error has occurred.";
                }
                break;
            }

            self->addSystemMessage(errorMessage);
        });
}

std::optional<EmotePtr> TwitchChannel::twitchBadge(const QString &set,
                                                   const QString &version) const
{
    auto badgeSets = this->badgeSets_.access();
    auto it = badgeSets->find(set);
    if (it != badgeSets->end())
    {
        auto it2 = it->second.find(version);
        if (it2 != it->second.end())
        {
            return it2->second;
        }
    }
    return std::nullopt;
}

std::vector<FfzBadges::Badge> TwitchChannel::ffzChannelBadges(
    const QString &userID) const
{
    this->tgFfzChannelBadges_.guard();

    auto it = this->ffzChannelBadges_.find(userID);
    if (it == this->ffzChannelBadges_.end())
    {
        return {};
    }

    std::vector<FfzBadges::Badge> badges;

    const auto *ffzBadges = getApp()->getFfzBadges();

    for (const auto &badgeID : it->second)
    {
        auto badge = ffzBadges->getBadge(badgeID);
        if (badge.has_value())
        {
            badges.emplace_back(*badge);
        }
    }

    return badges;
}

void TwitchChannel::setFfzChannelBadges(FfzChannelBadgeMap map)
{
    this->tgFfzChannelBadges_.guard();
    this->ffzChannelBadges_ = std::move(map);
}

std::optional<EmotePtr> TwitchChannel::ffzCustomModBadge() const
{
    return this->ffzCustomModBadge_.get();
}

std::optional<EmotePtr> TwitchChannel::ffzCustomVipBadge() const
{
    return this->ffzCustomVipBadge_.get();
}

void TwitchChannel::setFfzCustomModBadge(std::optional<EmotePtr> badge)
{
    this->ffzCustomModBadge_.set(std::move(badge));
}

void TwitchChannel::setFfzCustomVipBadge(std::optional<EmotePtr> badge)
{
    this->ffzCustomVipBadge_.set(std::move(badge));
}

std::optional<CheerEmote> TwitchChannel::cheerEmote(const QString &string) const
{
    auto sets = this->cheerEmoteSets_.access();
    for (const auto &set : *sets)
    {
        auto match = set->regex.match(string);
        if (!match.hasMatch())
        {
            continue;
        }
        QString amount = match.captured(1);
        bool ok = false;
        int bitAmount = amount.toInt(&ok);
        if (!ok)
        {
            qCDebug(chatterinoTwitch)
                << "Error parsing bit amount in cheerEmote";
        }
        for (const auto &emote : set->cheerEmotes)
        {
            if (bitAmount >= emote.minBits)
            {
                return emote;
            }
        }
    }
    return std::nullopt;
}

void TwitchChannel::updateBttvActivity()
{
    if (!getApp()->getBttvLiveUpdates())
    {
        return;
    }

    auto now = QDateTime::currentDateTimeUtc();
    if (this->nextBttvActivity_.isValid() && now < this->nextBttvActivity_)
    {
        return;
    }
    this->nextBttvActivity_ = now.addSecs(60);

    qCDebug(chatterinoBttv) << "Sending activity in" << this->getName();

    auto acc = getApp()->getAccounts()->twitch.getCurrent();
    if (acc->isAnon())
    {
        return;
    }
    getApp()->getBttvLiveUpdates()->broadcastMe(this->roomId(),
                                                acc->getUserId());
}

void TwitchChannel::updateSevenTVActivity()
{
    static const QString seventvActivityUrl =
        QStringLiteral("https://7tv.io/v3/users/%1/presences");

    const auto currentSeventvUserID =
        getApp()->getAccounts()->twitch.getCurrent()->getSeventvUserID();
    if (currentSeventvUserID.isEmpty())
    {
        return;
    }

    if (!getSettings()->enableSevenTVEventAPI ||
        !getSettings()->sendSevenTVActivity || this->isReadingAnonymously())
    {
        return;
    }

    if (this->seventvActivityUserID_ != currentSeventvUserID)
    {
        this->seventvActivityUserID_ = currentSeventvUserID;
        this->nextSeventvActivity_ = {};
    }

    if (this->nextSeventvActivity_.isValid() &&
        QDateTime::currentDateTimeUtc() < this->nextSeventvActivity_)
    {
        return;
    }
    // Make sure to not send activity again before receiving the response
    this->nextSeventvActivity_ = QDateTime::currentDateTimeUtc().addSecs(300);

    qCDebug(chatterinoSeventv) << "Sending activity in" << this->getName();

    getApp()->getSeventvAPI()->updatePresence(
        this->roomId(), currentSeventvUserID,
        [chan = this->weakFromThis(), currentSeventvUserID]() {
            const auto self = chan.lock();
            if (!self || self->seventvActivityUserID_ != currentSeventvUserID)
            {
                return;
            }
            self->nextSeventvActivity_ =
                QDateTime::currentDateTimeUtc().addSecs(60);
        },
        [chan = this->weakFromThis(),
         currentSeventvUserID](const auto &result) {
            qCDebug(chatterinoSeventv)
                << "Failed to update 7TV activity:" << result.formatError();
            const auto self = chan.lock();
            if (!self || self->seventvActivityUserID_ != currentSeventvUserID)
            {
                return;
            }
            self->nextSeventvActivity_ =
                QDateTime::currentDateTimeUtc().addSecs(30);
            const auto status = result.status();
            if (status && *status < 500 && *status != 429)
            {
                return;
            }
            const auto retryAt = self->nextSeventvActivity_;
            QTimer::singleShot(
                std::chrono::seconds(30), Qt::PreciseTimer,
                &self->lifetimeGuard_, [chan, currentSeventvUserID, retryAt] {
                    if (const auto channel = chan.lock();
                        channel && channel->nextSeventvActivity_ == retryAt &&
                        getApp()->getAccounts()
                                ->twitch.getCurrent()
                                ->getSeventvUserID() == currentSeventvUserID)
                    {
                        channel->nextSeventvActivity_ = {};
                        channel->updateSevenTVActivity();
                    }
                });
        });
}

void TwitchChannel::listenSevenTVCosmetics() const
{
    if (getApp()->getSeventvEventAPI())
    {
        getApp()->getSeventvEventAPI()->subscribeTwitchChannel(this->roomId());
    }
}

void TwitchChannel::syncSendWaitTimer()
{
    auto now = std::chrono::steady_clock::now();
    const auto remaining =
        this->sendWaitEnd_.has_value()
            ? std::chrono::duration_cast<std::chrono::seconds>(
                  this->sendWaitEnd_.value() - now)
            : 0s;
    if (remaining <= 0s)
    {
        this->sendWaitTimer_.stop();
        this->sendWaitUpdate.invoke("");
    }
    else
    {
        this->sendWaitUpdate.invoke(formatTime(remaining, 2));
    }
}

void TwitchChannel::setSendWait(int seconds)
{
    if (seconds <= 0)
    {
        if (this->sendWaitEnd_.has_value())
        {
            this->sendWaitEnd_ = std::nullopt;
            this->syncSendWaitTimer();
        }
        return;
    }
    this->sendWaitEnd_ =
        std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    if (!this->sendWaitTimer_.isActive())
    {
        this->sendWaitTimer_.start(1s);
        this->syncSendWaitTimer();
    }
}

bool TwitchChannel::isLoadingRecentMessages() const
{
    return this->loadingRecentMessages_.test();
}

void TwitchChannel::handlePinnedChatUpdate(const QJsonObject &data)
{
    QString type = data.value("type").toString();
    const auto innerDataValue = data.value("data");
    const auto innerData =
        innerDataValue.isObject() ? innerDataValue.toObject() : QJsonObject{};

    if (type == "pin-message" || type == "update-message")
    {
        this->invalidatePinnedMessageRefresh();
        this->schedulePinnedMessageRefresh();
    }
    else if (type == "unpin-message")
    {
        const auto eventPinId = pinnedChatEventPinId(innerData);
        auto currentPin = std::optional<PinnedMessage>{};
        {
            auto locked = this->currentPin_.accessConst();
            if (locked->has_value())
            {
                currentPin = **locked;
            }
        }

        if (currentPin.has_value() && !eventPinId.isEmpty() &&
            !currentPin->pinId.isEmpty() && eventPinId != currentPin->pinId)
        {
            qCDebug(chatterinoTwitch)
                << "Ignoring stale pinned chat unpin for" << this->getName()
                << "event pin:" << eventPinId
                << "current pin:" << currentPin->pinId;
            return;
        }

        this->invalidatePinnedMessageRefresh();

        this->lastPinnedMessageRefreshAt_ = QDateTime::currentDateTimeUtc();

        if (currentPin.has_value() && getSettings()->showUnpinNotifications)
        {
            QString unpinnerName;
            if (!innerData.isEmpty())
            {
                if (innerData.contains("unpinned_by") &&
                    innerData["unpinned_by"].isObject())
                {
                    auto unpinner = innerData["unpinned_by"].toObject();
                    unpinnerName = unpinner.value("display_name").toString();
                    if (unpinnerName.isEmpty())
                    {
                        unpinnerName = unpinner.value("login").toString();
                    }
                }
            }

            if (unpinnerName.isEmpty())
            {
                this->addSystemMessage("Pinned message was removed.");
            }
            else
            {
                this->addSystemMessage(
                    QString("%1 unpinned the message.").arg(unpinnerName));
            }
        }
        this->setPinnedMessage(std::nullopt);
    }
}

SharedAccessGuard<const std::optional<TwitchChannel::PredictionEvent>>
    TwitchChannel::accessPrediction() const
{
    return this->activePrediction_.accessConst();
}

SharedAccessGuard<const std::optional<TwitchChannel::PollEvent>>
    TwitchChannel::accessPoll() const
{
    return this->activePoll_.accessConst();
}

SharedAccessGuard<const std::optional<TwitchChannel::RaidEvent>>
    TwitchChannel::accessRaid() const
{
    return this->activeRaid_.accessConst();
}

void TwitchChannel::setActivePrediction(
    std::optional<PredictionEvent> prediction)
{
    assertInGuiThread();
    ++this->predictionStateRevision_;

    this->lastPredictionUpdateAt_ = QDateTime::currentDateTimeUtc();

    {
        auto locked = this->activePrediction_.access();
        if (prediction && locked->has_value() && !prediction->id.isEmpty() &&
            (*locked)->id == prediction->id)
        {
            mergeMissingPredictionParticipation(*prediction, **locked);
        }
        *locked = std::move(prediction);
    }
    this->predictionChanged.invoke();
}

void TwitchChannel::setActivePoll(std::optional<PollEvent> poll)
{
    assertInGuiThread();
    ++this->pollStateRevision_;

    this->lastPollUpdateAt_ = QDateTime::currentDateTimeUtc();

    // Chillerino: poll started / ended, for the activity window
    if (poll && !poll->id.isEmpty())
    {
        const bool active =
            poll->status.isEmpty() || poll->status == QStringLiteral("ACTIVE");
        const bool recent =
            !poll->createdAt.isValid() ||
            poll->createdAt.secsTo(QDateTime::currentDateTimeUtc()) < 120;
        if (active && recent && poll->id != this->lastPollStartedId_)
        {
            this->lastPollStartedId_ = poll->id;
            const auto text =
                poll->createdByName.isEmpty()
                    ? QStringLiteral("A poll started: \"%1\"").arg(poll->title)
                    : QStringLiteral("%1 started a poll: \"%2\"")
                          .arg(poll->createdByName, poll->title);
            auto message =
                std::const_pointer_cast<Message>(makeSystemMessage(text));
            message->noticeType = QStringLiteral("poll_start");
            this->addSideEvent(message);
        }
        else if (!active && poll->id != this->lastPollEndedId_ &&
                 poll->id == this->lastPollStartedId_)
        {
            this->lastPollEndedId_ = poll->id;
            const PollChoice *winner = nullptr;
            for (const auto &choice : poll->choices)
            {
                if (!winner || choice.totalVotes > winner->totalVotes)
                {
                    winner = &choice;
                }
            }
            auto text =
                QStringLiteral("The poll \"%1\" ended").arg(poll->title);
            if (winner && winner->totalVotes > 0)
            {
                text +=
                    QStringLiteral(": \"%1\" won with %2 %3")
                        .arg(winner->title, QString::number(winner->totalVotes),
                             winner->totalVotes == 1 ? QStringLiteral("vote")
                                                     : QStringLiteral("votes"));
            }
            text += '.';
            auto message =
                std::const_pointer_cast<Message>(makeSystemMessage(text));
            message->noticeType = QStringLiteral("poll_end");
            this->addSideEvent(message);
        }
    }

    {
        auto locked = this->activePoll_.access();
        if (poll && locked->has_value() && (*locked)->id == poll->id)
        {
            mergeMissingPollDetails(*poll, **locked);
        }
        *locked = std::move(poll);
    }
    this->pollChanged.invoke();
}

void TwitchChannel::setActiveRaid(std::optional<RaidEvent> raid)
{
    assertInGuiThread();

    if (raid && raid->id != this->locallyClearedRaidId_)
    {
        this->locallyClearedRaidId_.clear();
        this->locallyClearedRaidAt_ = QDateTime();
    }

    {
        auto locked = this->activeRaid_.access();
        *locked = std::move(raid);
    }
    this->raidChanged.invoke();
}

void TwitchChannel::clearActiveRaid()
{
    assertInGuiThread();

    {
        auto locked = this->activeRaid_.access();
        if (locked->has_value() && !(**locked).id.isEmpty())
        {
            this->locallyClearedRaidId_ = (**locked).id;
            this->locallyClearedRaidAt_ = QDateTime::currentDateTimeUtc();
        }
        *locked = std::nullopt;
    }
    this->raidChanged.invoke();
}

void TwitchChannel::handlePredictionUpdate(const QJsonObject &payload)
{
    assertInGuiThread();

    QString type = payload.value("type").toString();
    auto data = payload.value("data").toObject();

    auto event = data.value("event").toObject();
    if (event.isEmpty())
    {
        event = data;
    }

    PredictionEvent prediction;
    prediction.id = event.value("id").toString();
    prediction.title = event.value("title").toString();
    prediction.status = event.value("status").toString();
    prediction.predictionWindowSeconds =
        event.value("prediction_window_seconds").toInt();
    prediction.winningOutcomeId = event.value("winning_outcome_id").toString();
    if (prediction.winningOutcomeId.isEmpty())
    {
        prediction.winningOutcomeId =
            event.value("winningOutcomeId").toString();
    }

    auto createdAtStr = event.value("created_at").toString();
    if (!createdAtStr.isEmpty())
    {
        prediction.createdAt = QDateTime::fromString(createdAtStr, Qt::ISODate);
    }

    auto lockedAtStr = event.value("locked_at").toString();
    if (!lockedAtStr.isEmpty())
    {
        prediction.lockedAt = QDateTime::fromString(lockedAtStr, Qt::ISODate);
    }

    const auto createdBy = objectFromAnyKey(event, "created_by", "createdBy");
    prediction.createdByName = userDisplayNameFromObject(createdBy);

    const auto lockedBy = objectFromAnyKey(event, "locked_by", "lockedBy");
    prediction.lockedByName = userDisplayNameFromObject(lockedBy);

    const auto endedBy = objectFromAnyKey(event, "ended_by", "endedBy");
    prediction.endedByName = userDisplayNameFromObject(endedBy);

    auto outcomesArray = event.value("outcomes").toArray();
    int outcomeCount = outcomesArray.size();
    for (int i = 0; i < outcomeCount; ++i)
    {
        auto o = outcomesArray[i].toObject();
        PredictionOutcome outcome;
        outcome.id = o.value("id").toString();
        outcome.title = o.value("title").toString();
        outcome.totalPoints = o.value("total_points").toInteger();
        outcome.totalUsers = o.value("total_users").toInt();

        if (outcomeCount == 2)
        {
            outcome.color = (i == 0) ? "BLUE" : "PINK";
        }
        else if (outcomeCount == 3)
        {
            if (i == 0)
                outcome.color = "BLUE";
            else if (i == 1)
                outcome.color = "PINK";
            else
                outcome.color = "GREEN";
        }
        else
        {
            outcome.color = "BLUE";
        }

        // Override with server-provided color if available
        auto serverColor = o.value("color").toString();
        if (!serverColor.isEmpty())
        {
            outcome.color = serverColor;
        }

        // Parse top predictors (for crown icon)
        auto topPredictors = o.value("top_predictors").toArray();
        if (!topPredictors.isEmpty())
        {
            auto top = topPredictors[0].toObject();
            outcome.topPoints = top.value("points").toVariant().toLongLong();
            outcome.topPredictorName =
                top.value("user_display_name").toString();
            if (outcome.topPredictorName.isEmpty())
            {
                outcome.topPredictorName = top.value("user_name").toString();
            }
        }

        prediction.outcomes.push_back(std::move(outcome));
    }

    const auto systemMessageKind =
        predictionSystemMessageKind(type, prediction);
    const auto systemMessageKey =
        predictionSystemMessageKey(systemMessageKind, prediction);
    if (getSettings()->showPredictionSystemMessages &&
        !systemMessageKind.isEmpty() &&
        systemMessageKey != this->lastPredictionSystemMessageKey_)
    {
        this->lastPredictionSystemMessageKey_ = systemMessageKey;
        if (systemMessageKind == "created")
        {
            this->addSystemMessage(
                QString("%1 created a prediction: \"%2\"")
                    .arg(predictionActorOrFallback(prediction.createdByName),
                         prediction.title));
        }
        else if (systemMessageKind == "locked")
        {
            this->addSystemMessage(
                QString("%1 locked the prediction")
                    .arg(predictionActorOrFallback(prediction.lockedByName)));
        }
        else if (systemMessageKind == "canceled")
        {
            this->addSystemMessage(
                QString("%1 deleted and refunded the prediction")
                    .arg(predictionActorOrFallback(prediction.endedByName)));
        }
        else if (systemMessageKind == "resolved")
        {
            const auto winnerTitle = predictionWinnerTitle(prediction);
            if (winnerTitle.isEmpty())
            {
                this->addSystemMessage(QString("%1 paid out the prediction")
                                           .arg(predictionActorOrFallback(
                                               prediction.endedByName)));
            }
            else
            {
                this->addSystemMessage(
                    QString("%1 paid out the prediction: \"%2\" won")
                        .arg(predictionActorOrFallback(prediction.endedByName),
                             winnerTitle));
            }
        }
    }

    if (systemMessageKind == "canceled")
    {
        this->setActivePrediction(std::nullopt);
        return;
    }

    this->setActivePrediction(std::move(prediction));
}

void TwitchChannel::handlePollUpdate(const QJsonObject &payload)
{
    assertInGuiThread();

    const auto type = payload.value("type").toString();
    const auto data = payload.value("data").toObject();
    auto poll = data.value("poll").toObject();
    if (poll.isEmpty())
    {
        poll = data;
    }

    auto finishCurrentPoll = [this, &poll] {
        std::optional<PollEvent> currentPoll;
        {
            auto locked = this->activePoll_.accessConst();
            if (locked->has_value())
            {
                currentPoll = **locked;
            }
        }

        if (!currentPoll)
        {
            this->setActivePoll(std::nullopt);
            return;
        }

        auto status = poll.value("status").toString();
        if (status.isEmpty())
        {
            status = "COMPLETED";
        }
        currentPoll->status = status;
        currentPoll->remainingDurationMilliseconds = 0;
        currentPoll->endsAt = QDateTime::currentDateTimeUtc();
        this->setActivePoll(std::move(currentPoll));
    };

    if (poll.isEmpty())
    {
        if (type == "POLL_END")
        {
            finishCurrentPoll();
            return;
        }

        qCWarning(chatterinoTwitch)
            << "[Polls] Ignoring malformed PubSub payload for"
            << this->getName() << "type:" << type;
        return;
    }

    PollEvent event;
    event.id = poll.value("poll_id").toString();
    if (event.id.isEmpty())
    {
        event.id = poll.value("id").toString();
    }
    event.title = poll.value("title").toString();
    event.status = poll.value("status").toString();
    if (event.status.isEmpty())
    {
        event.status = (type == "POLL_END") ? "COMPLETED" : "ACTIVE";
    }
    event.remainingDurationMilliseconds =
        poll.value("remaining_duration_milliseconds")
            .toInt(poll.value("remainingDurationMilliseconds").toInt());
    event.createdAt = parseIsoDateTime(poll.value("created_at"));
    if (!event.createdAt.isValid())
    {
        event.createdAt = parseIsoDateTime(poll.value("createdAt"));
    }
    auto endsAt = parseIsoDateTime(poll.value("ends_at"));
    if (!endsAt.isValid())
    {
        endsAt = parseIsoDateTime(poll.value("endsAt"));
    }
    if (endsAt.isValid())
    {
        event.endsAt = endsAt;
        if (event.createdAt.isValid())
        {
            event.durationSeconds =
                std::max(0, int(event.createdAt.secsTo(*event.endsAt)));
        }
    }

    const auto settings = poll.value("settings").toObject();
    const auto pointsVotes =
        settings.value("channel_points_votes").toObject().isEmpty()
            ? settings.value("communityPointsVotes").toObject()
            : settings.value("channel_points_votes").toObject();
    event.channelPointsVotingEnabled =
        pointsVotes.value("isEnabled")
            .toBool(pointsVotes.value("is_enabled").toBool());
    event.pointsPerVote = pointsVotes.value("cost").toInt(
        pointsVotes.value("community_points_cost").toInt());

    const auto createdBy = poll.value("created_by").toObject().isEmpty()
                               ? poll.value("createdBy").toObject()
                               : poll.value("created_by").toObject();
    event.createdByName = userDisplayNameFromObject(createdBy);

    const auto topContributor =
        poll.value("top_channel_points_contributor").toObject();
    const auto topContributorName = userDisplayNameFromObject(topContributor);
    const auto topContribution =
        topContributor.value("contribution")
            .toInt(topContributor.value("amount").toInt());

    const auto choices = poll.value("choices").toArray();
    event.choices.reserve(size_t(choices.size()));
    for (const auto &choiceVal : choices)
    {
        const auto choiceObj = choiceVal.toObject();
        PollChoice choice;
        choice.id = choiceObj.value("choice_id").toString();
        if (choice.id.isEmpty())
        {
            choice.id = choiceObj.value("id").toString();
        }
        choice.title = choiceObj.value("title").toString();

        const auto votesObj = choiceObj.value("votes").toObject();
        choice.totalVotes = votesObj.value("total").toInt();
        choice.freeVotes = votesObj.value("base").toInt();
        choice.channelPointsVotes =
            votesObj.value("channel_points")
                .toInt(votesObj.value("communityPoints").toInt());
        choice.totalVoters = choiceObj.value("total_voters")
                                 .toInt(choiceObj.value("totalVoters").toInt());
        if (!topContributorName.isEmpty() && choice.channelPointsVotes > 0)
        {
            choice.topChannelPointsContribution = topContribution;
            choice.topChannelPointsContributorName = topContributorName;
        }

        event.totalVotes += choice.totalVotes;
        event.choices.push_back(std::move(choice));
    }

    if (event.id.isEmpty() || event.title.isEmpty() || event.choices.empty())
    {
        if (type == "POLL_END")
        {
            finishCurrentPoll();
            return;
        }

        qCWarning(chatterinoTwitch)
            << "[Polls] Ignoring incomplete PubSub payload for"
            << this->getName() << "type:" << type;
        return;
    }

    if (type == "POLL_END")
    {
        event.remainingDurationMilliseconds = 0;
        if (!event.endsAt.has_value() || !event.endsAt->isValid())
        {
            event.endsAt = QDateTime::currentDateTimeUtc();
        }
    }

    this->setActivePoll(std::move(event));
}

const std::optional<TwitchChannel::HypeTrainEvent> &TwitchChannel::hypeTrain()
    const
{
    return this->hypeTrain_;
}

namespace {

/// Chillerino: what kind of Hype Train this is, from whatever the payload
/// calls it
void readHypeTrainKind(const QJsonValue &value,
                       TwitchChannel::HypeTrainEvent &train, int depth = 0)
{
    if (depth > 6)
    {
        return;
    }
    auto noteKind = [&train](const QString &raw) {
        const auto text = raw.toLower();
        if (text.contains(u"golden"))
        {
            train.kind = QStringLiteral("golden_kappa");
        }
        else if (text.contains(u"treasure"))
        {
            train.kind = QStringLiteral("treasure");
        }
        else if (text.contains(u"mythic"))
        {
            train.kind = QStringLiteral("mythic");
        }
        else if (text.contains(u"community"))
        {
            train.kind = QStringLiteral("community");
        }
        if (text.contains(u"shared"))
        {
            train.shared = true;
        }
    };
    if (value.isObject())
    {
        const auto object = value.toObject();
        for (auto it = object.begin(); it != object.end(); ++it)
        {
            const auto key = it.key().toLower();
            const auto &child = it.value();
            if (child.isBool() && child.toBool())
            {
                if (key.contains(u"golden"))
                {
                    train.kind = QStringLiteral("golden_kappa");
                }
                else if (key.contains(u"treasure"))
                {
                    train.kind = QStringLiteral("treasure");
                }
                else if (key.contains(u"mythic"))
                {
                    train.kind = QStringLiteral("mythic");
                }
                else if (key.contains(u"community"))
                {
                    train.kind = QStringLiteral("community");
                }
                else if (key.contains(u"shared"))
                {
                    train.shared = true;
                }
            }
            else if (child.isString() &&
                     (key == u"type" || key == u"kind" ||
                      key.contains(u"train_type") ||
                      key.contains(u"traintype") || key == u"variant"))
            {
                noteKind(child.toString());
            }
            else if (child.isArray() &&
                     (key.contains(u"shared") || key.contains(u"participant")))
            {
                // Channels on a Shared Hype Train
                for (const auto &entry : child.toArray())
                {
                    const auto participant = entry.toObject();
                    QString name;
                    for (const auto *nameKey :
                         {"broadcaster_user_name", "broadcaster_display_name",
                          "display_name", "displayName", "channel_display_name",
                          "broadcaster_user_login", "login"})
                    {
                        name = participant.value(QLatin1String(nameKey))
                                   .toString();
                        if (!name.isEmpty())
                        {
                            break;
                        }
                    }
                    if (!name.isEmpty() && !train.sharedWith.contains(name))
                    {
                        train.sharedWith.append(name);
                    }
                }
                if (!child.toArray().isEmpty())
                {
                    train.shared = true;
                }
            }
            else if (child.isObject() || child.isArray())
            {
                if (key != u"participations" && key != u"top_contributions")
                {
                    readHypeTrainKind(child, train, depth + 1);
                }
            }
        }
    }
    else if (value.isArray())
    {
        for (const auto &entry : value.toArray())
        {
            readHypeTrainKind(entry, train, depth + 1);
        }
    }
}

}  // namespace

QString TwitchChannel::HypeTrainEvent::title() const
{
    QString name;
    if (this->kind == u"golden_kappa")
    {
        name = QStringLiteral("Golden Kappa Train");
    }
    else if (this->kind == u"treasure")
    {
        name = QStringLiteral("Treasure Train");
    }
    else if (this->kind == u"mythic")
    {
        name = QStringLiteral("Mythic Train");
    }
    else if (this->kind == u"community")
    {
        name = QStringLiteral("Community Train");
    }
    else
    {
        name = QStringLiteral("Hype Train");
    }
    if (this->shared)
    {
        name = QStringLiteral("Shared ") + name;
    }
    return name;
}

void TwitchChannel::handleHypeTrainUpdate(const QJsonObject &payload)
{
    assertInGuiThread();

    const auto type = payload.value("type").toString();
    const auto data = payload.value("data").toObject();
    const auto now = QDateTime::currentDateTimeUtc();
    const bool showMessages = getSettings()->showHypeTrainMessages;

    // Chillerino: the v2 topic repeats the train's updates; only its kind
    // (Golden Kappa, Treasure, Mythic, Community, Shared) is taken from it,
    // so nothing is announced twice
    if (payload.value("topic").toString().startsWith(u"hype-train-events-v2."))
    {
        HypeTrainEvent info;
        readHypeTrainKind(QJsonValue(data), info);
        if (info.kind.isEmpty() && !info.shared)
        {
            return;
        }
        if (!this->hypeTrain_)
        {
            // Kept for when the train's start arrives
            this->pendingHypeTrainKind_ = info;
            this->pendingHypeTrainKindAt_ = now;
            return;
        }
        auto &train = *this->hypeTrain_;
        const bool newKind = !info.kind.isEmpty() && train.kind != info.kind;
        const bool newShared = info.shared && !train.shared;
        if (!info.kind.isEmpty())
        {
            train.kind = info.kind;
        }
        train.shared = train.shared || info.shared;
        for (const auto &name : info.sharedWith)
        {
            if (!train.sharedWith.contains(name))
            {
                train.sharedWith.append(name);
            }
        }
        if ((newKind || newShared) && showMessages)
        {
            this->addSystemMessage(
                train.sharedWith.isEmpty()
                    ? QStringLiteral("This is a %1!").arg(train.title())
                    : QStringLiteral("This is a %1 with %2!")
                          .arg(train.title(), train.sharedWith.join(", ")));
        }
        this->hypeTrainChanged.invoke();
        return;
    }

    auto readProgress = [&](HypeTrainEvent &train) {
        const auto progress = data.value("progress").toObject();
        if (progress.isEmpty())
        {
            return;
        }
        const auto level = progress.value("level").toObject();
        const auto levelValue = parseJsonInteger(level.value("value"));
        if (levelValue > 0)
        {
            train.level = int(levelValue);
        }
        // "value" is the points in this level, "total" is across all levels
        train.progress =
            std::max<qint64>(0, parseJsonInteger(progress.value("value")));
        train.goal =
            std::max<qint64>(0, parseJsonInteger(progress.value("goal")));
        if (train.goal == 0)
        {
            train.goal =
                std::max<qint64>(0, parseJsonInteger(level.value("goal")));
        }
        train.total =
            std::max<qint64>(0, parseJsonInteger(progress.value("total")));
        const auto remaining =
            parseJsonInteger(progress.value("remaining_seconds"));
        if (remaining > 0)
        {
            train.expiresAt = now.addSecs(remaining);
        }
    };
    auto readExpiry = [&](HypeTrainEvent &train, const char *key) {
        const auto ms = parseJsonInteger(data.value(key));
        if (ms > 0 && !train.expiresAt.isValid())
        {
            train.expiresAt = QDateTime::fromMSecsSinceEpoch(ms, Qt::UTC);
        }
    };

    if (type == "hype-train-start")
    {
        HypeTrainEvent train;
        train.id = data.value("id").toString();
        readProgress(train);
        readExpiry(train, "expires_at");
        readHypeTrainKind(QJsonValue(data), train);
        if (this->pendingHypeTrainKind_ &&
            this->pendingHypeTrainKindAt_.secsTo(now) < 120)
        {
            if (train.kind.isEmpty())
            {
                train.kind = this->pendingHypeTrainKind_->kind;
            }
            train.shared = train.shared || this->pendingHypeTrainKind_->shared;
            if (train.sharedWith.isEmpty())
            {
                train.sharedWith = this->pendingHypeTrainKind_->sharedWith;
            }
        }
        this->pendingHypeTrainKind_.reset();
        this->hypeTrain_ = train;
        if (showMessages)
        {
            QString text;
            if (train.kind == u"golden_kappa")
            {
                text = QStringLiteral(
                    "A Golden Kappa Train has started! Everyone who helps "
                    "gets the Golden Kappa emote for 24 hours.");
            }
            else if (train.kind == u"treasure")
            {
                text = QStringLiteral(
                    "A Treasure Train has started! Reach the goal to unlock "
                    "a reward for the community.");
            }
            else if (train.kind == u"mythic")
            {
                text = QStringLiteral(
                    "A Mythic Train has started! Help it reach level 2 to "
                    "earn a golden emote for 24 hours.");
            }
            else if (train.kind == u"community")
            {
                text = QStringLiteral(
                    "A Community Train has started! Rewards go to everyone "
                    "in chat, even if you don't contribute.");
            }
            else
            {
                text = QStringLiteral("A hype train has started! Subs and "
                                      "bits help it reach the next level.");
            }
            if (train.shared)
            {
                text = train.sharedWith.isEmpty()
                           ? QStringLiteral("Shared: ") + text
                           : QStringLiteral("Shared with %1: ")
                                     .arg(train.sharedWith.join(", ")) +
                                 text;
            }
            this->addSystemMessage(text);
        }
        this->hypeTrainChanged.invoke();
        return;
    }

    if (type == "hype-train-progression" || type == "hype-train-level-up")
    {
        const int previousLevel =
            this->hypeTrain_ ? this->hypeTrain_->level : 0;
        auto train = this->hypeTrain_.value_or(HypeTrainEvent{});
        train.expiresAt = {};
        readProgress(train);
        readHypeTrainKind(QJsonValue(data), train);
        if (type == "hype-train-level-up")
        {
            readExpiry(train, "time_to_expire");
        }
        if (!train.expiresAt.isValid() && this->hypeTrain_)
        {
            train.expiresAt = this->hypeTrain_->expiresAt;
        }
        this->hypeTrain_ = train;
        if (showMessages && type == "hype-train-level-up" &&
            train.level > previousLevel && previousLevel > 0)
        {
            this->addSystemMessage(
                QStringLiteral("The %1 reached level %2!")
                    .arg(train.title().toLower().startsWith(u"hype")
                             ? QStringLiteral("hype train")
                             : train.title())
                    .arg(train.level));
        }
        this->hypeTrainChanged.invoke();
        return;
    }

    if (type == "hype-train-end")
    {
        if (showMessages)
        {
            const auto reason = data.value("ending_reason").toString();
            const int level = this->hypeTrain_ ? this->hypeTrain_->level : 0;
            const auto name = this->hypeTrain_ ? this->hypeTrain_->title()
                                               : QStringLiteral("Hype Train");
            QString text;
            if (reason == "COMPLETED")
            {
                text = level > 0
                           ? QStringLiteral("The %1 finished at level %2!")
                                 .arg(name)
                                 .arg(level)
                           : QStringLiteral("The %1 finished!").arg(name);
            }
            else
            {
                text = level > 0 ? QStringLiteral("The %1 ended at level %2.")
                                       .arg(name)
                                       .arg(level)
                                 : QStringLiteral("The %1 ended.").arg(name);
            }
            this->addSystemMessage(text);
        }
        this->hypeTrain_.reset();
        this->hypeTrainChanged.invoke();
        return;
    }
}

void TwitchChannel::handleRaidUpdate(const QJsonObject &payload)
{
    assertInGuiThread();

    const auto topic = payload.value("topic").toString();
    if (topic != QStringLiteral("raid.%1").arg(this->roomId()))
    {
        return;
    }

    auto raid = payload.value("raid").toObject();
    if (raid.isEmpty())
    {
        raid = payload.value("data").toObject().value("raid").toObject();
    }
    if (raid.isEmpty())
    {
        return;
    }

    const auto sourceId =
        raid.value("source_id").toString(raid.value("sourceID").toString());
    if (!sourceId.isEmpty() && sourceId != this->roomId())
    {
        return;
    }

    RaidEvent event;
    event.id = raid.value("id").toString();
    event.sourceId = sourceId.isEmpty() ? this->roomId() : sourceId;
    event.targetId =
        raid.value("target_id").toString(raid.value("targetID").toString());
    event.targetLogin = raid.value("target_login")
                            .toString(raid.value("targetLogin").toString());
    event.targetDisplayName =
        raid.value("target_display_name")
            .toString(
                raid.value("targetDisplayName").toString(event.targetLogin));
    event.targetProfileImage =
        raid.value("target_profile_image")
            .toString(raid.value("targetProfileImage").toString());
    event.viewerCount = int(std::max<qint64>(
        0, parseJsonInteger(raid.value("viewer_count").isUndefined()
                                ? raid.value("viewerCount")
                                : raid.value("viewer_count"))));
    event.forceRaidNowSeconds =
        int(parseJsonInteger(raid.value("force_raid_now_seconds").isUndefined()
                                 ? raid.value("forceRaidNowSeconds")
                                 : raid.value("force_raid_now_seconds")));
    if (event.forceRaidNowSeconds <= 0)
    {
        event.forceRaidNowSeconds = 90;
    }

    const auto createdAt =
        parseJsonInteger(raid.value("raid_created_at").isUndefined()
                             ? raid.value("raidCreatedAt")
                             : raid.value("raid_created_at"));
    if (createdAt > 0)
    {
        event.raidCreatedAt = QDateTime::fromSecsSinceEpoch(createdAt, Qt::UTC);
    }
    event.receivedAt = QDateTime::currentDateTimeUtc();

    if (!event.raidCreatedAt.isValid())
    {
        auto locked = this->activeRaid_.accessConst();
        if (locked->has_value() && (**locked).id == event.id)
        {
            event.raidCreatedAt = (**locked).raidCreatedAt;
            if ((**locked).receivedAt.isValid())
            {
                event.receivedAt = (**locked).receivedAt;
            }
        }
    }

    if (event.id.isEmpty() || event.targetId.isEmpty())
    {
        return;
    }

    // Chillerino: the raid went through (or was canceled)
    const auto raidType = payload.value("type").toString();
    if (raidType == QStringLiteral("raid_go_v2"))
    {
        if (event.id != this->lastAnnouncedRaidId_)
        {
            this->lastAnnouncedRaidId_ = event.id;
            const auto target = event.targetDisplayName.isEmpty()
                                    ? event.targetLogin
                                    : event.targetDisplayName;
            const auto text =
                event.viewerCount > 0
                    ? QStringLiteral("Raided %1 with %2 %3.")
                          .arg(target, localizeNumbers(event.viewerCount),
                               event.viewerCount == 1
                                   ? QStringLiteral("viewer")
                                   : QStringLiteral("viewers"))
                    : QStringLiteral("Raided %1.").arg(target);
            MessageBuilder builder(systemMessage, text);
            builder->flags.set(MessageFlag::RaidNotice);
            builder->noticeType = QStringLiteral("raid_go");
            builder->modAction = static_cast<uint8_t>(ModActionKind::Raid);
            builder->modActionName = QStringLiteral("raid");
            builder->modActionTarget = event.targetLogin;
            this->addMessage(builder.release(), MessageContext::Original);
        }
        this->clearActiveRaid();
        return;
    }
    if (raidType == QStringLiteral("raid_cancel_v2"))
    {
        this->clearActiveRaid();
        return;
    }

    if (!this->locallyClearedRaidId_.isEmpty())
    {
        const auto elapsedMs = this->locallyClearedRaidAt_.isValid()
                                   ? this->locallyClearedRaidAt_.msecsTo(
                                         QDateTime::currentDateTimeUtc())
                                   : LOCALLY_CLEARED_RAID_SUPPRESSION_MS;
        if (event.id == this->locallyClearedRaidId_ && elapsedMs >= 0 &&
            elapsedMs < LOCALLY_CLEARED_RAID_SUPPRESSION_MS)
        {
            return;
        }

        this->locallyClearedRaidId_.clear();
        this->locallyClearedRaidAt_ = QDateTime();
    }

    this->setActiveRaid(std::move(event));
}

void TwitchChannel::handleUserPointsUpdate(const QJsonObject &payload)
{
    assertInGuiThread();

    const QString type = payload.value("type").toString();

    if (type != "points-earned" && type != "points-spent")
    {
        return;
    }

    const auto dataValue = payload.value("data");
    if (!dataValue.isObject())
    {
        qCWarning(chatterinoTwitch)
            << "[Points] Ignoring malformed PubSub payload for"
            << this->getName() << "type:" << type << "missing data object";
        return;
    }

    const auto data = dataValue.toObject();
    const auto balanceValue = data.value("balance");
    if (!balanceValue.isObject())
    {
        qCWarning(chatterinoTwitch)
            << "[Points] Ignoring malformed PubSub payload for"
            << this->getName() << "type:" << type << "missing balance object";
        return;
    }

    const auto balanceObj = balanceValue.toObject();
    QString channelId = balanceObj.value("channel_id").toString();
    if (channelId.isEmpty())
    {
        channelId = data.value("channel_id").toString();
    }
    if (channelId.isEmpty())
    {
        qCWarning(chatterinoTwitch)
            << "[Points] Ignoring PubSub payload for" << this->getName()
            << "type:" << type << "missing channel id";
        return;
    }
    if (channelId != this->roomId())
    {
        return;
    }

    const auto balanceField = balanceObj.value("balance");
    if (!balanceField.isDouble())
    {
        qCWarning(chatterinoTwitch)
            << "[Points] Ignoring malformed PubSub payload for"
            << this->getName() << "type:" << type << "missing numeric balance";
        return;
    }

    const qint64 newBalance = balanceField.toInteger();

    if (this->channelPoints_.load() == newBalance)
    {
        return;
    }

    qCDebug(chatterinoTwitch) << "[Points] PubSub update for" << this->getName()
                              << "type:" << type << "balance:" << newBalance;

    this->setChannelPointBalance(newBalance);
}

void TwitchChannel::refreshActivePrediction()
{
    auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (!account)
    {
        return;
    }

    auto auth = MoltorinoAuth::resolveReadToken();
    if (!auth.hasToken())
    {
        qCDebug(chatterinoTwitch)
            << "[Predictions] Skipping active prediction fetch for"
            << this->getName() << "because no auth token is available";
        return;
    }

    if (this->predictionFetchInFlight_.exchange(true))
    {
        return;
    }

    const auto weak = this->weak_from_this();
    const auto authGeneration = this->personalAuthGeneration_;
    const auto requestRevision = this->predictionStateRevision_;
    const auto requestRoomId = this->roomId();
    const auto requestToken = auth.token;
    this->lastPredictionRefreshAt_ = QDateTime::currentDateTimeUtc();

    qCDebug(chatterinoTwitch)
        << "[Predictions] Fetching active prediction for" << this->getName();

    TwitchGql::getActivePrediction(
        this->getName(), this->roomId(), auth.token,
        [weak, authGeneration, requestRevision, requestRoomId,
         requestToken](std::optional<PredictionEvent> prediction) {
            runInGuiThread([weak, authGeneration, requestRevision,
                            requestRoomId, requestToken,
                            prediction = std::move(prediction)]() mutable {
                auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                if (!shared ||
                    shared->personalAuthGeneration_ != authGeneration)
                {
                    return;
                }

                shared->predictionFetchInFlight_.store(false);
                if (shared->roomId() != requestRoomId ||
                    MoltorinoAuth::resolveReadToken().token != requestToken)
                {
                    return;
                }
                if (shared->predictionStateRevision_ != requestRevision)
                {
                    bool changed = false;
                    {
                        auto current = shared->activePrediction_.access();
                        if (prediction && current->has_value() &&
                            !prediction->id.isEmpty() &&
                            (*current)->id == prediction->id)
                        {
                            changed = mergeMissingPredictionParticipation(
                                **current, *prediction);
                        }
                    }
                    if (changed)
                    {
                        ++shared->predictionStateRevision_;
                        shared->predictionChanged.invoke();
                    }
                    return;
                }
                if (prediction)
                {
                    {
                        auto cur = shared->activePrediction_.access();
                        if (cur->has_value())
                        {
                            if ((*cur)->id == prediction->id &&
                                (*cur)->selfPoints > 0)
                            {
                                prediction->selfPoints = (*cur)->selfPoints;
                                prediction->selfOutcomeId =
                                    (*cur)->selfOutcomeId;
                            }
                        }
                    }

                    qCDebug(chatterinoTwitch)
                        << "[Predictions] Got active prediction:"
                        << prediction->title << "status:" << prediction->status;
                }
                else
                {
                    qCDebug(chatterinoTwitch)
                        << "[Predictions] No active prediction for"
                        << shared->getName();
                }
                shared->setActivePrediction(std::move(prediction));
            });
        },
        [weak, authGeneration](const QString &error) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared || shared->personalAuthGeneration_ != authGeneration)
            {
                return;
            }

            shared->predictionFetchInFlight_.store(false);
            qCDebug(chatterinoTwitch)
                << "[Predictions] Failed to fetch active prediction for"
                << shared->getName() << ":" << error;
        });
}

void TwitchChannel::refreshPrediction(bool force)
{
    if (!getSettings()->enablePredictions)
    {
        return;
    }

    if (this->roomId().isEmpty())
    {
        return;
    }

    if (this->predictionFetchInFlight_.load())
    {
        return;
    }

    const auto now = QDateTime::currentDateTimeUtc();

    if (!force && this->lastPredictionUpdateAt_.isValid() &&
        this->lastPredictionUpdateAt_.msecsTo(now) < PREDICTION_STALE_AFTER_MS)
    {
        return;
    }

    if (!force && this->lastPredictionRefreshAt_.isValid() &&
        this->lastPredictionRefreshAt_.msecsTo(now) <
            PREDICTION_MIN_REFRESH_INTERVAL_MS)
    {
        return;
    }

    this->refreshActivePrediction();
}

void TwitchChannel::refreshActivePoll()
{
    auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (!account)
    {
        return;
    }

    auto auth = MoltorinoAuth::resolveReadToken();
    if (!auth.hasToken())
    {
        qCDebug(chatterinoTwitch)
            << "[Polls] Skipping active poll fetch for" << this->getName()
            << "because no auth token is available";
        return;
    }

    if (this->pollFetchInFlight_.exchange(true))
    {
        return;
    }

    this->lastPollRefreshAt_ = QDateTime::currentDateTimeUtc();

    const auto weak = this->weak_from_this();
    const auto authGeneration = this->personalAuthGeneration_;
    const auto requestRevision = this->pollStateRevision_;
    const auto requestRoomId = this->roomId();
    const auto requestToken = auth.token;
    TwitchGql::getActivePoll(
        this->getName(), this->roomId(), auth.token,
        [weak, authGeneration, requestRevision, requestRoomId,
         requestToken](std::optional<PollEvent> poll) {
            runInGuiThread([weak, authGeneration, requestRevision,
                            requestRoomId, requestToken,
                            poll = std::move(poll)]() mutable {
                auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                if (!shared ||
                    shared->personalAuthGeneration_ != authGeneration)
                {
                    return;
                }

                shared->pollFetchInFlight_.store(false);
                if (shared->roomId() != requestRoomId ||
                    MoltorinoAuth::resolveReadToken().token != requestToken)
                {
                    return;
                }
                if (shared->pollStateRevision_ != requestRevision)
                {
                    auto current = shared->activePoll_.accessConst();
                    if (!poll || !current->has_value() ||
                        (*current)->id != poll->id ||
                        (*current)->status != poll->status)
                    {
                        return;
                    }

                    auto merged = **current;
                    mergeMissingPollDetails(merged, *poll);
                    poll = std::move(merged);
                }
                shared->setActivePoll(std::move(poll));
            });
        },
        [weak, authGeneration](const QString &error) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared || shared->personalAuthGeneration_ != authGeneration)
            {
                return;
            }

            shared->pollFetchInFlight_.store(false);
            qCDebug(chatterinoTwitch)
                << "[Polls] Failed to fetch active poll for"
                << shared->getName() << ':' << error;
        });
}

void TwitchChannel::refreshPollIfStale(bool force)
{
    if (!getSettings()->enablePolls)
    {
        return;
    }

    if (this->roomId().isEmpty())
    {
        return;
    }

    if (this->pollFetchInFlight_.load())
    {
        return;
    }

    const auto now = QDateTime::currentDateTimeUtc();

    if (!force && this->lastPollUpdateAt_.isValid() &&
        this->lastPollUpdateAt_.msecsTo(now) < POLL_STALE_AFTER_MS)
    {
        return;
    }

    if (!force && this->lastPollRefreshAt_.isValid() &&
        this->lastPollRefreshAt_.msecsTo(now) < POLL_MIN_REFRESH_INTERVAL_MS)
    {
        return;
    }

    this->refreshActivePoll();
}

void TwitchChannel::handleChatWarningPubSub(const QJsonObject &payload)
{
    assertInGuiThread();

    const auto data = payload.value("data").toObject();
    const auto channelId = data.value("channel_id").toString();
    if (channelId.isEmpty() || channelId != this->roomId())
    {
        return;
    }

    auto account = getApp()->getAccounts()->twitch.getCurrent();
    const auto targetId = data.value("target_id").toString();
    const auto auth = MoltorinoAuth::resolveCurrentUserToken();
    const auto expectedTargetId =
        auth.userId.isEmpty() ? (account ? account->getUserId() : QString())
                              : auth.userId;
    if (!targetId.isEmpty() &&
        (expectedTargetId.isEmpty() || targetId != expectedTargetId))
    {
        return;
    }

    const auto action = data.value("action").toString();
    if (action == "acknowledge_warning")
    {
        this->clearChatWarning();
        return;
    }

    if (action != "warn")
    {
        return;
    }

    ChatWarning warning;
    warning.id = data.value("id").toString();
    warning.channelId = channelId;
    warning.reason = data.value("reason").toString();
    warning.createdAt = QDateTime::currentDateTimeUtc();

    this->setActiveChatWarning(std::move(warning), true);
}

void TwitchChannel::handleChatWarningNotice()
{
    this->showPendingChatWarningIfVisible();

    auto auth = MoltorinoAuth::resolveCurrentUserToken();
    if (!auth.hasToken())
    {
        this->showChatWarningAuthFallback();
        return;
    }

    this->refreshChatWarningIfStale(true, true);
}

void TwitchChannel::refreshChatWarningIfStale(bool force, bool notifyOnError)
{
    if (this->roomId().isEmpty())
    {
        return;
    }

    if (this->chatWarningFetchInFlight_.load())
    {
        if (notifyOnError)
        {
            this->chatWarningFetchNotifyOnError_.store(true);
        }
        return;
    }

    auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (!account || account->isAnon() || account->getUserId().isEmpty())
    {
        return;
    }

    const auto now = QDateTime::currentDateTimeUtc();
    if (!force && this->lastChatWarningUpdateAt_.isValid() &&
        this->lastChatWarningUpdateAt_.msecsTo(now) <
            CHAT_WARNING_STALE_AFTER_MS)
    {
        return;
    }

    if (!force && this->lastChatWarningRefreshAt_.isValid() &&
        this->lastChatWarningRefreshAt_.msecsTo(now) <
            CHAT_WARNING_MIN_REFRESH_INTERVAL_MS)
    {
        return;
    }

    auto auth = MoltorinoAuth::resolveCurrentUserToken();
    if (!auth.hasToken())
    {
        this->lastChatWarningRefreshAt_ = now;
        if (notifyOnError)
        {
            this->showChatWarningAuthFallback();
        }
        return;
    }

    if (this->chatWarningFetchInFlight_.exchange(true))
    {
        if (notifyOnError)
        {
            this->chatWarningFetchNotifyOnError_.store(true);
        }
        return;
    }
    this->chatWarningFetchNotifyOnError_.store(notifyOnError);
    this->lastChatWarningRefreshAt_ = now;

    const auto weak = this->weak_from_this();
    const auto requestToken = auth.token;
    const auto requestRevision = this->chatWarningStateRevision_;
    const auto requestRoomId = this->roomId();
    const auto authGeneration = this->personalAuthGeneration_;
    const auto targetUserId =
        auth.userId.isEmpty() ? account->getUserId() : auth.userId;
    TwitchGql::getChatWarningStatus(
        this->roomId(), targetUserId, auth.token,
        [weak, requestToken, requestRevision, requestRoomId,
         authGeneration](std::optional<ChatWarning> warning) mutable {
            runInGuiThread([weak, requestToken, requestRevision, requestRoomId,
                            authGeneration,
                            warning = std::move(warning)]() mutable {
                auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                if (!shared ||
                    shared->personalAuthGeneration_ != authGeneration)
                {
                    return;
                }

                shared->chatWarningFetchInFlight_.store(false);
                if (shared->chatWarningStateRevision_ != requestRevision ||
                    shared->roomId() != requestRoomId ||
                    MoltorinoAuth::resolveCurrentUserToken().token !=
                        requestToken)
                {
                    shared->chatWarningFetchNotifyOnError_.store(false);
                    return;
                }
                const bool shouldNotify =
                    shared->chatWarningFetchNotifyOnError_.exchange(false);
                shared->lastChatWarningUpdateAt_ =
                    QDateTime::currentDateTimeUtc();
                if (warning)
                {
                    if (warning->channelId.isEmpty())
                    {
                        warning->channelId = shared->roomId();
                    }
                    shared->setActiveChatWarning(std::move(warning), true);
                }
                else
                {
                    shared->clearChatWarning();
                    if (shouldNotify)
                    {
                        shared->addSystemMessage(
                            chatWarningMissingDetailsText(shared->getName()));
                    }
                }
            });
        },
        [weak, requestToken, requestRevision, requestRoomId, authGeneration,
         notifyOnError](const QString &error) {
            runInGuiThread([weak, requestToken, requestRevision, requestRoomId,
                            authGeneration, notifyOnError, error] {
                auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                if (!shared ||
                    shared->personalAuthGeneration_ != authGeneration)
                {
                    return;
                }

                shared->chatWarningFetchInFlight_.store(false);
                if (shared->chatWarningStateRevision_ != requestRevision ||
                    shared->roomId() != requestRoomId ||
                    MoltorinoAuth::resolveCurrentUserToken().token !=
                        requestToken)
                {
                    shared->chatWarningFetchNotifyOnError_.store(false);
                    return;
                }
                const bool shouldNotify =
                    notifyOnError ||
                    shared->chatWarningFetchNotifyOnError_.exchange(false);
                if (shouldNotify)
                {
                    shared->addSystemMessage(
                        "Failed to load warning: " +
                        normalizeMoltorinoAuthError("viewing Twitch warnings",
                                                    error));
                }
            });
        });
}

void TwitchChannel::acknowledgeChatWarning()
{
    if (this->roomId().isEmpty())
    {
        return;
    }

    auto auth = MoltorinoAuth::resolveCurrentUserToken();
    if (!auth.hasToken())
    {
        this->showChatWarningAuthFallback();
        return;
    }

    if (this->chatWarningAckInFlight_.exchange(true))
    {
        return;
    }

    if (!this->shownChatWarningMessageId_.isEmpty())
    {
        this->disableMessage(this->shownChatWarningMessageId_);
        getApp()->getWindows()->repaintVisibleChatWidgets(this);
    }

    const auto weak = this->weak_from_this();
    const auto requestToken = auth.token;
    const auto requestRevision = this->chatWarningStateRevision_;
    const auto requestRoomId = this->roomId();
    const auto authGeneration = this->personalAuthGeneration_;
    TwitchGql::acknowledgeChatWarning(
        this->roomId(), auth.token,
        [weak, requestToken, requestRevision, requestRoomId, authGeneration] {
            runInGuiThread([weak, requestToken, requestRevision, requestRoomId,
                            authGeneration] {
                auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                if (!shared ||
                    shared->personalAuthGeneration_ != authGeneration)
                {
                    return;
                }

                shared->chatWarningAckInFlight_.store(false);
                if (shared->chatWarningStateRevision_ != requestRevision ||
                    shared->roomId() != requestRoomId ||
                    MoltorinoAuth::resolveCurrentUserToken().token !=
                        requestToken)
                {
                    shared->showPendingChatWarningIfVisible();
                    return;
                }
                shared->clearChatWarning();
            });
        },
        [weak, requestToken, requestRevision, requestRoomId,
         authGeneration](const QString &error) {
            runInGuiThread([weak, requestToken, requestRevision, requestRoomId,
                            authGeneration, error] {
                auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                if (!shared ||
                    shared->personalAuthGeneration_ != authGeneration)
                {
                    return;
                }

                shared->chatWarningAckInFlight_.store(false);
                if (shared->chatWarningStateRevision_ != requestRevision ||
                    shared->roomId() != requestRoomId ||
                    MoltorinoAuth::resolveCurrentUserToken().token !=
                        requestToken)
                {
                    shared->showPendingChatWarningIfVisible();
                    return;
                }
                shared->addSystemMessage(
                    "Failed to acknowledge warning: " +
                    normalizeMoltorinoAuthError("acknowledging Twitch warnings",
                                                error));
                shared->showPendingChatWarningIfVisible();
            });
        });
}

void TwitchChannel::showPendingChatWarningIfVisible()
{
    assertInGuiThread();

    if (this->chatWarningAckInFlight_.load())
    {
        return;
    }

    if (!isChannelCurrentlyVisible(*this))
    {
        return;
    }

    std::optional<ChatWarning> warning;
    {
        auto locked = this->activeChatWarning_.accessConst();
        if (!locked->has_value())
        {
            return;
        }
        warning = **locked;
    }

    this->showChatWarningMessage(*warning);
}

void TwitchChannel::setActiveChatWarning(std::optional<ChatWarning> warning,
                                         bool showIfVisible)
{
    assertInGuiThread();
    ++this->chatWarningStateRevision_;

    if (warning)
    {
        if (warning->channelId.isEmpty())
        {
            warning->channelId = this->roomId();
        }
        warning->reason = sanitizeChatWarningReason(warning->reason);
        if (!warning->createdAt.isValid())
        {
            warning->createdAt = QDateTime::currentDateTimeUtc();
        }
    }

    {
        auto locked = this->activeChatWarning_.access();
        *locked = std::move(warning);
    }
    this->lastChatWarningUpdateAt_ = QDateTime::currentDateTimeUtc();

    if (showIfVisible)
    {
        this->showPendingChatWarningIfVisible();
    }
}

void TwitchChannel::clearChatWarning()
{
    assertInGuiThread();
    ++this->chatWarningStateRevision_;

    {
        auto locked = this->activeChatWarning_.access();
        *locked = std::nullopt;
    }
    this->lastChatWarningUpdateAt_ = QDateTime::currentDateTimeUtc();

    if (!this->shownChatWarningMessageId_.isEmpty())
    {
        this->disableMessage(this->shownChatWarningMessageId_);
        this->shownChatWarningMessageId_.clear();
        getApp()->getWindows()->repaintVisibleChatWidgets(this);
    }
}

void TwitchChannel::showChatWarningMessage(const ChatWarning &warning)
{
    assertInGuiThread();

    const auto messageId = chatWarningMessageId(warning);
    if (messageId == this->shownChatWarningMessageId_)
    {
        auto existing = this->findMessageByID(messageId);
        if (existing && !existing->flags.has(MessageFlag::Disabled))
        {
            getApp()->getWindows()->scrollToMessage(existing);
            return;
        }

        this->shownChatWarningMessageId_.clear();
    }

    if (!this->shownChatWarningMessageId_.isEmpty())
    {
        this->disableMessage(this->shownChatWarningMessageId_);
        getApp()->getWindows()->repaintVisibleChatWidgets(this);
    }

    this->addMessage(makeChatWarningMessage(*this, warning),
                     MessageContext::Original);
    this->shownChatWarningMessageId_ = messageId;
}

void TwitchChannel::showChatWarningAuthFallback()
{
    assertInGuiThread();

    const auto now = QDateTime::currentDateTimeUtc();
    if (this->lastChatWarningAuthPromptAt_.isValid() &&
        this->lastChatWarningAuthPromptAt_.msecsTo(now) <
            CHAT_WARNING_AUTH_PROMPT_COOLDOWN_MS)
    {
        return;
    }

    this->lastChatWarningAuthPromptAt_ = now;
    this->addSystemMessage(chatWarningAuthFallbackText(this->getName()));
}

void TwitchChannel::refreshChannelPointsIfStale(bool force)
{
    if (this->roomId().isEmpty())
    {
        return;
    }

    this->refreshLeadModStatus();

    if (this->channelPointsFetchInFlight_.load())
    {
        return;
    }

    const auto now = QDateTime::currentDateTimeUtc();

    if (!force && this->lastChannelPointsUpdateAt_.isValid() &&
        this->lastChannelPointsUpdateAt_.msecsTo(now) <
            CHANNEL_POINTS_STALE_AFTER_MS)
    {
        return;
    }

    if (!force && this->lastChannelPointsRefreshAt_.isValid() &&
        this->lastChannelPointsRefreshAt_.msecsTo(now) <
            CHANNEL_POINTS_MIN_REFRESH_INTERVAL_MS)
    {
        return;
    }

    this->refreshChannelPoints();
}

void TwitchChannel::refreshChannelPoints()
{
    const auto now = QDateTime::currentDateTimeUtc();
    auto clearUnavailablePoints = [this, now](bool resetRefreshGate = false,
                                              bool forceSignal = false) {
        this->lastChannelPointsRefreshAt_ = now;
        const bool hadError = !this->lastChannelPointsError_.isEmpty();
        this->lastChannelPointsError_.clear();
        const auto previousBalance = this->channelPoints_.load();
        this->setChannelPointBalance(-1);
        if (resetRefreshGate)
        {
            this->lastChannelPointsRefreshAt_ = QDateTime();
            this->lastChannelPointsUpdateAt_ = QDateTime();
        }
        if (forceSignal || (previousBalance == -1 && hadError))
        {
            this->channelPointsChanged.invoke();
        }
    };

    auto auth = MoltorinoAuth::resolveCurrentUserToken();
    if (!auth.hasToken())
    {
        clearUnavailablePoints();
        qCDebug(chatterinoTwitch)
            << "[Points] Skipping points fetch for" << this->getName()
            << "because no matching Chillerino auth token is set";
        return;
    }

    if (!authTokenHasKnownIdentity(auth) && this->isBroadcaster())
    {
        const bool wasInFlight =
            this->channelPointsFetchInFlight_.exchange(false);
        clearUnavailablePoints(true, wasInFlight);
        return;
    }

    if (authTokenBelongsToChannel(auth, *this))
    {
        const bool wasInFlight =
            this->channelPointsFetchInFlight_.exchange(false);
        clearUnavailablePoints(true, wasInFlight);
        return;
    }

    if (this->roomId().isEmpty())
    {
        return;
    }

    if (this->channelPointsFetchInFlight_.exchange(true))
    {
        return;
    }

    this->channelPointsChanged.invoke();

    this->lastChannelPointsRefreshAt_ = now;

    const auto weak = this->weak_from_this();
    const auto requestRevision = this->channelPointsStateRevision_;
    const auto requestRoomId = this->roomId();
    const auto authGeneration = this->personalAuthGeneration_;
    const auto requestToken = auth.token;

    TwitchGql::getChannelPoints(
        this->getName(), auth.token,
        [weak, requestRevision, requestRoomId, authGeneration,
         requestToken](qint64 points) {
            runInGuiThread([weak, requestRevision, requestRoomId,
                            authGeneration, requestToken, points]() {
                auto shared = weak.lock();
                if (!shared)
                {
                    return;
                }
                auto *channel = dynamic_cast<TwitchChannel *>(shared.get());
                if (!channel ||
                    channel->personalAuthGeneration_ != authGeneration)
                {
                    return;
                }
                channel->channelPointsFetchInFlight_.store(false);
                if (channel->channelPointsStateRevision_ != requestRevision ||
                    channel->roomId() != requestRoomId)
                {
                    channel->channelPointsChanged.invoke();
                    return;
                }
                const auto currentAuth =
                    MoltorinoAuth::resolveCurrentUserToken();
                if (!currentAuth.hasToken() ||
                    currentAuth.token != requestToken)
                {
                    channel->refreshChannelPointsIfStale(true);
                    return;
                }

                /*
                qCDebug(chatterinoTwitch)
                    << "[Points] Got" << points << "channel points for"
                    << channel->getName();
                */
                channel->setChannelPointBalance(points);
                channel->lastChannelPointsError_.clear();
                channel->channelPointsChanged.invoke();
            });
        },
        [weak, requestRevision, requestRoomId, authGeneration,
         requestToken](const QString &error) {
            runInGuiThread([weak, requestRevision, requestRoomId,
                            authGeneration, requestToken, error]() {
                auto shared = weak.lock();
                if (!shared)
                {
                    return;
                }
                auto *channel = dynamic_cast<TwitchChannel *>(shared.get());
                if (!channel ||
                    channel->personalAuthGeneration_ != authGeneration)
                {
                    return;
                }
                channel->channelPointsFetchInFlight_.store(false);
                if (channel->channelPointsStateRevision_ != requestRevision ||
                    channel->roomId() != requestRoomId)
                {
                    channel->channelPointsChanged.invoke();
                    return;
                }
                const auto currentAuth =
                    MoltorinoAuth::resolveCurrentUserToken();
                if (!currentAuth.hasToken() ||
                    currentAuth.token != requestToken)
                {
                    channel->refreshChannelPointsIfStale(true);
                    return;
                }

                channel->lastChannelPointsError_ = normalizeMoltorinoAuthError(
                    "loading channel points", error);
                qCWarning(chatterinoTwitch)
                    << "[Points] Failed to fetch points for"
                    << channel->getName() << ':' << error;
                channel->channelPointsChanged.invoke();
            });
        });
}

qint64 TwitchChannel::channelPointBalance() const
{
    return this->channelPoints_.load();
}

bool TwitchChannel::isChannelPointsFetchInFlight() const
{
    return this->channelPointsFetchInFlight_.load();
}

bool TwitchChannel::shouldShowChannelPoints() const
{
    const auto auth = MoltorinoAuth::resolveCurrentUserToken();
    if (auth.hasToken() && authTokenHasKnownIdentity(auth))
    {
        return !authTokenBelongsToChannel(auth, *this);
    }

    return !this->isBroadcaster();
}

void TwitchChannel::setChannelPointBalance(qint64 balance)
{
    assertInGuiThread();
    ++this->channelPointsStateRevision_;
    this->lastChannelPointsUpdateAt_ = QDateTime::currentDateTimeUtc();

    const qint64 previousBalance = this->channelPoints_.exchange(balance);
    if (previousBalance != balance)
    {
        this->channelPointsChanged.invoke();
    }
}

std::shared_ptr<TwitchChannel> TwitchChannel::sharedFromThis()
{
    return std::static_pointer_cast<TwitchChannel>(this->shared_from_this());
}

std::weak_ptr<TwitchChannel> TwitchChannel::weakFromThis()
{
    return this->sharedFromThis();
}

bool TwitchChannel::isReadingAnonymously() const
{
    return this->anonymous_ || this->anonymousFallback_;
}

void TwitchChannel::setAnonymousFallback(bool enabled)
{
    if (this->anonymousFallback_ == enabled)
    {
        return;
    }
    this->anonymousFallback_ = enabled;
    this->clearExpectedReconnectParts();
    if (enabled)
    {
        this->setMod(false);
        this->setVIP(false);
    }
    this->userStateChanged.invoke();
    this->displayNameChanged.invoke();
}

void TwitchChannel::updateStreamGame(const QString &gameName,
                                     const QString &gameId)
{
    {
        auto status = this->streamStatus_.access();
        if (status->game == gameName && status->gameId == gameId)
        {
            return;
        }
        status->game = gameName;
        status->gameId = gameId;
    }
    this->streamStatusChanged.invoke();
}

void TwitchChannel::handleRoomIdChanged()
{
    if (getApp()->isTest())
    {
        return;
    }
    this->invalidatePinnedMessageRefresh();
    const auto roomId = this->roomId();
    this->refreshPubSub();
    this->refreshBadges();
    this->refreshCheerEmotes();
    this->refreshTwitchChannelEmotes(false);
    this->joinBttvChannel();
    this->listenSevenTVCosmetics();
    getApp()->getTwitchLiveController()->add(this->sharedFromThis());

    this->refreshFFZChannelEmotes(false);
    this->refreshBTTVChannelEmotes(false);
    this->refreshSevenTVChannelEmotes(false);
}

bool TwitchChannel::trySendMessageViaHelixForPin(const QString &message,
                                                 int durationSeconds)
{
    if (this->isReadingAnonymously())
    {
        this->showAnonymousReadOnlyMessage();
        return true;
    }
    if (!getSettings()->shouldSendHelixChat() ||
        shouldUseBotBadgeForSelectedAccount())
    {
        return false;
    }

    auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (!account || account->isAnon() || account->getUserId().isEmpty())
    {
        this->showLoginMessage();
        return true;
    }

    const auto channelID = this->roomId();
    if (channelID.isEmpty())
    {
        this->addSystemMessage(
            "Sending messages in this channel isn't possible yet.");
        return true;
    }

    const auto parsedMessage = this->prepareMessage(message);
    if (parsedMessage.isEmpty())
    {
        return true;
    }
    if (isUnknownCommand(parsedMessage))
    {
        this->addSystemMessage(QString("%1 is not a known command.")
                                   .arg(parsedMessage.split(' ').first()));
        return true;
    }

    const bool pinAtomically =
        !MoltorinoAuth::hasConfiguredAuth() && durationSeconds == 20 * 60;
    const auto weak = this->weak_from_this();
    const auto authGeneration = this->personalAuthGeneration_;
    getHelix()->sendChatMessage(
        {
            .broadcasterID = channelID,
            .senderID = account->getUserId(),
            .message = parsedMessage,
            .pin = pinAtomically,
        },
        [weak, authGeneration, parsedMessage, durationSeconds,
         pinAtomically](const HelixSentMessage &result) {
            auto shared = std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
            if (!shared || shared->personalAuthGeneration_ != authGeneration)
            {
                return;
            }
            if (!result.isSent)
            {
                shared->addSystemMessage(
                    result.dropReason
                        ? result.dropReason->message
                        : QStringLiteral("The message was not sent."));
                return;
            }

            shared->updateBttvActivity();
            shared->updateSevenTVActivity();
            shared->lastSentMessage_ = parsedMessage;

            if (pinAtomically)
            {
                shared->invalidatePinnedMessageRefresh();
                shared->schedulePinnedMessageRefresh(750);
                return;
            }
            if (result.id.isEmpty())
            {
                shared->addSystemMessage(
                    "Twitch sent the message without returning its ID, so it "
                    "could not be pinned.");
                return;
            }
            shared->pinMessage(result.id, durationSeconds);
        },
        [weak, authGeneration](HelixSendMessageError error,
                               const QString &message) {
            if (auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                shared && shared->personalAuthGeneration_ == authGeneration)
            {
                shared->addSystemMessage(
                    helixSendMessageErrorText(error, message));
            }
        });

    return true;
}

void TwitchChannel::showBotBadgeSetup()
{
    getApp()->getWindows()->showSettingsDialog(
        nullptr, SettingsDialogPreference::BotBadge);

    MessageBuilder builder;
    builder.emplace<TimestampElement>();
    builder->flags.set(MessageFlag::System);
    builder->flags.set(MessageFlag::DoNotTriggerNotification);
    builder.emplace<TextElement>("Bot Badge setup opened.",
                                 MessageElementFlag::Text,
                                 MessageColor::System);
    builder
        .emplace<TextElement>("Setup tutorial", MessageElementFlag::Text,
                              MessageColor::Link, FontStyle::ChatMediumBold)
        ->setLink({Link::Url, QStringLiteral("https://youtu.be/BKQkYA1_-3s")});
    builder->messageText =
        QStringLiteral("Bot Badge setup opened. Setup tutorial");
    builder->searchText = builder->messageText;
    this->addMessage(builder.release(), MessageContext::Original);
}

std::uint64_t TwitchChannel::moderatorStatusRevision() const
{
    assertInGuiThread();
    return this->moderatorStatusRevision_;
}

void TwitchChannel::setKnownModeratorStatus(const QString &login,
                                            bool moderator,
                                            const QDateTime &changedAt)
{
    assertInGuiThread();
    const auto key = login.toLower();
    auto it = this->targetModeratorStates_.find(key);
    if (it != this->targetModeratorStates_.end() &&
        it->second.changedAt > changedAt)
    {
        return;
    }
    if (this->targetModeratorStates_.size() >= 512 &&
        !this->targetModeratorStates_.contains(key))
    {
        this->targetModeratorStates_.clear();
    }
    this->targetModeratorStates_.insert_or_assign(
        key, ModeratorStatus{moderator, changedAt});
    if (const auto account = getApp()->getAccounts()->twitch.getCurrent();
        account && !account->isAnon() &&
        account->getUserName().compare(login, Qt::CaseInsensitive) == 0)
    {
        this->setMod(moderator);
        if (!moderator)
            this->setLeadMod(false, false);
    }
    this->targetModeratorChanged.invoke(key);
}

std::optional<TwitchChannel::ModeratorStatus>
    TwitchChannel::knownModeratorStatus(const QString &login) const
{
    assertInGuiThread();
    const auto it = this->targetModeratorStates_.find(login.toLower());
    if (it == this->targetModeratorStates_.end())
    {
        return std::nullopt;
    }
    return it->second;
}

std::vector<TwitchBadge> TwitchChannel::currentUserBadges(
    const QString &userId) const
{
    const auto state = this->currentUserBadges_.access();
    return state->userId == userId ? state->badges : std::vector<TwitchBadge>{};
}

void TwitchChannel::setCurrentUserBadges(QString userId,
                                         std::vector<TwitchBadge> badges)
{
    auto state = this->currentUserBadges_.access();
    state->userId = std::move(userId);
    state->badges = std::move(badges);
}

bool TwitchChannel::canManagePinnedMessages() const
{
    if (this->hasModRights())
    {
        return true;
    }
    if (!MoltorinoAuth::hasConfiguredAuth())
    {
        return false;
    }

    return MoltorinoAuth::resolveModerationToken(this->roomId(),
                                                 this->getName())
        .hasToken();
}

void TwitchChannel::rememberIncomingRaid(const QString &sourceChannelId,
                                         const QString &sourceDisplayName)
{
    if (sourceChannelId.isEmpty() || sourceDisplayName.isEmpty())
    {
        return;
    }
    auto names = this->incomingRaiderNames_.access();
    if (names->size() > 64)
    {
        names->clear();
    }
    (*names)[sourceChannelId] = sourceDisplayName;
}

void TwitchChannel::fetchRecentFollowers(
    std::function<void(std::vector<RecentFollower>, QString error)> callback)
{
    const auto room = this->roomId();
    MoltorinoAuthToken auth;
    if (!room.isEmpty() && !this->isReadingAnonymously() &&
        !getApp()->getAccounts()->twitch.getCurrent()->isAnon())
    {
        auth = MoltorinoAuth::resolveModerationToken(room, this->getName());
        if (!auth.hasToken() && this->hasModRights())
        {
            auth = MoltorinoAuth::resolveSelectedUserToken();
        }
    }
    if (!auth.hasToken() || auth.clientId.isEmpty())
    {
        callback({}, u"Follows only show for the channel owner and its "
                     "moderators, signed in to Chillerino's Twitch login."_s);
        return;
    }

    QUrl url(u"https://api.twitch.tv/helix/channels/followers"_s);
    url.setQuery(QUrlQuery{{u"broadcaster_id"_s, room}, {u"first"_s, u"20"_s}});
    NetworkRequest(url, NetworkRequestType::Get)
        .timeout(15000)
        .maximumResponseSize(256 * 1024)
        .header("Accept", "application/json")
        .header("Authorization", "Bearer " + auth.token)
        .header("Client-ID", auth.clientId)
        .onSuccess([callback](const NetworkResult &result) {
            const auto root = result.parseJson();
            std::vector<RecentFollower> followers;
            for (const auto &value : root.value("data").toArray())
            {
                const auto entry = value.toObject();
                followers.push_back({
                    .id = entry.value("user_id").toString(),
                    .login = entry.value("user_login").toString(),
                    .displayName = entry.value("user_name").toString(),
                    .followedAt = QDateTime::fromString(
                        entry.value("followed_at").toString(), Qt::ISODate),
                });
            }
            if (followers.empty() && root.value("total").toInt() > 0)
            {
                callback({}, QStringLiteral(
                                 "Twitch didn't share who followed. "
                                 "Chillerino's Twitch login needs the 'read "
                                 "followers' permission "
                                 "(moderator:read:followers): sign in again "
                                 "to see follows."));
                return;
            }
            callback(std::move(followers), {});
        })
        .onError([callback](const NetworkResult &result) {
            auto message =
                result.parseJson().value("message").toString().trimmed();
            if (message.isEmpty())
            {
                message = result.formatError();
            }
            callback({}, u"Couldn't load follows from Twitch: "_s + message);
        })
        .execute();
}

std::vector<MessagePtr> TwitchChannel::sideEvents() const
{
    return {this->sideEvents_.begin(), this->sideEvents_.end()};
}

void TwitchChannel::addSideEvent(const MessagePtr &message)
{
    assertInGuiThread();
    if (!message)
    {
        return;
    }
    this->sideEvents_.push_back(message);
    if (modhistory::isModAction(*message))
    {
        modhistory::record(*this, message);
    }
    while (this->sideEvents_.size() > 200)
    {
        this->sideEvents_.pop_front();
    }
    this->sideEventAdded.invoke(message);
}

void TwitchChannel::handleShoutout(const QJsonObject &data)
{
    assertInGuiThread();

    // {"targetLogin", "targetUserDisplayName", "sourceUserLogin",
    //  "shoutoutID", ...} (same fields twitch.tv reads)
    const auto id = data.value("shoutoutID").toString();
    if (!id.isEmpty() && id == this->lastShoutoutId_)
    {
        return;
    }
    this->lastShoutoutId_ = id;

    const auto targetLogin = data.value("targetLogin").toString();
    auto targetName = data.value("targetUserDisplayName").toString();
    if (targetName.isEmpty())
    {
        targetName = targetLogin;
    }
    const auto sourceLogin = data.value("sourceUserLogin").toString();
    this->handleShoutoutGiven(sourceLogin, targetLogin, targetName, 0);
}

void TwitchChannel::handleShoutoutGiven(const QString &moderator,
                                        const QString &targetLogin,
                                        const QString &targetName,
                                        int viewerCount)
{
    assertInGuiThread();

    const auto name = targetName.isEmpty() ? targetLogin : targetName;
    if (name.isEmpty())
    {
        return;
    }
    // PubSub and EventSub can both report the same shoutout
    const auto now = QDateTime::currentDateTime();
    if (targetLogin.compare(this->lastShoutoutTarget_, Qt::CaseInsensitive) ==
            0 &&
        this->lastShoutoutAt_.isValid() &&
        this->lastShoutoutAt_.secsTo(now) < 120)
    {
        return;
    }
    this->lastShoutoutTarget_ = targetLogin;
    this->lastShoutoutAt_ = now;

    auto text =
        moderator.isEmpty()
            ? QStringLiteral("Shoutout to %1!").arg(name)
            : QStringLiteral("%1 gave a shoutout to %2.").arg(moderator, name);
    if (viewerCount > 0)
    {
        text.chop(1);
        text += QStringLiteral(" (%1 %2).")
                    .arg(localizeNumbers(viewerCount),
                         viewerCount == 1 ? QStringLiteral("viewer")
                                          : QStringLiteral("viewers"));
    }
    auto message = std::const_pointer_cast<Message>(makeSystemMessage(text));
    message->noticeType = QStringLiteral("shoutout");
    message->modAction = static_cast<uint8_t>(ModActionKind::Shoutout);
    message->modActionName = QStringLiteral("shoutout");
    message->modActionTarget = targetLogin;
    message->loginName = moderator.toLower();
    this->addMessage(message, MessageContext::Original);
}

void TwitchChannel::handleShoutoutReceived(const QString &fromLogin,
                                           const QString &fromName,
                                           int viewerCount)
{
    assertInGuiThread();

    const auto name = fromName.isEmpty() ? fromLogin : fromName;
    if (name.isEmpty())
    {
        return;
    }
    auto text = QStringLiteral("%1 gave %2 a shoutout!")
                    .arg(name, this->getDisplayName().isEmpty()
                                   ? this->getName()
                                   : this->getDisplayName());
    if (viewerCount > 0)
    {
        text += QStringLiteral(" They were live with %1 %2.")
                    .arg(localizeNumbers(viewerCount),
                         viewerCount == 1 ? QStringLiteral("viewer")
                                          : QStringLiteral("viewers"));
    }
    auto message = std::const_pointer_cast<Message>(makeSystemMessage(text));
    message->noticeType = QStringLiteral("shoutout_received");
    message->loginName = fromLogin;
    // only in the activity window, like Twitch's activity feed
    this->addSideEvent(message);
}

void TwitchChannel::refreshShoutoutSubscriptions()
{
    MoltorinoAuthToken auth;
    const auto room = this->roomId();
    if (!room.isEmpty() && !this->isReadingAnonymously() &&
        !getApp()->getAccounts()->twitch.getCurrent()->isAnon() &&
        (this->isMod() || this->isBroadcaster()))
    {
        auth = MoltorinoAuth::resolveModerationToken(room, this->getName());
        if (!auth.hasToken() && this->hasModRights())
        {
            auth = MoltorinoAuth::resolveSelectedUserToken();
        }
    }
    if (!auth.hasToken() || auth.legacy || auth.userId.isEmpty() ||
        auth.clientId.isEmpty())
    {
        this->eventSubShoutoutCreateHandle_.reset();
        this->eventSubShoutoutReceiveHandle_.reset();
        return;
    }

    auto makeHelix = [&] {
        auto helix = std::make_shared<Helix>();
        helix->update(auth.clientId, auth.token);
        return helix;
    };
    // needs the moderator:read:shoutouts (or manage) permission
    this->eventSubShoutoutCreateHandle_ = getApp()->getEventSub()->subscribe({
        .subscriptionType = "channel.shoutout.create",
        .subscriptionVersion = "1",
        .ownerTwitchUserID = auth.userId,
        .conditions = {{"broadcaster_user_id", room},
                       {"moderator_user_id", auth.userId}},
        .clientID = auth.clientId,
        .helix = makeHelix(),
    });
    this->eventSubShoutoutReceiveHandle_ = getApp()->getEventSub()->subscribe({
        .subscriptionType = "channel.shoutout.receive",
        .subscriptionVersion = "1",
        .ownerTwitchUserID = auth.userId,
        .conditions = {{"broadcaster_user_id", room},
                       {"moderator_user_id", auth.userId}},
        .clientID = auth.clientId,
        .helix = makeHelix(),
    });
}

void TwitchChannel::handleUnbanRequest(const QJsonObject &data)
{
    assertInGuiThread();

    // {"id", "requester_login", "requester_message", ...}
    const auto login = data.value("requester_login").toString();
    if (login.isEmpty())
    {
        return;
    }
    const auto note = data.value("requester_message").toString().trimmed();
    const auto text =
        note.isEmpty() ? QStringLiteral("%1 sent an unban request.").arg(login)
                       : QStringLiteral("%1 sent an unban request: \"%2\"")
                             .arg(login, note);
    auto message = std::const_pointer_cast<Message>(makeSystemMessage(text));
    message->flags.set(MessageFlag::ModerationAction);
    message->noticeType = QStringLiteral("unban_request");
    message->modAction = static_cast<uint8_t>(ModActionKind::UnbanRequest);
    message->modActionName = QStringLiteral("unban_request");
    message->modActionTarget = login;
    this->addSideEvent(message);
}

void TwitchChannel::handleChatHighlight(const QJsonObject &data)
{
    const auto messageId = data.value("msg_id").toString();
    const auto minutes = getSettings()->raiderLabelMinutes.getValue();
    if (messageId.isEmpty() || minutes <= 0)
    {
        return;
    }

    for (const auto &value : data.value("highlights").toArray())
    {
        const auto highlight = value.toObject();
        if (highlight.value("type").toString() != u"raider"_s)
        {
            continue;
        }

        // Twitch web hides the raider highlight once the raid is older than
        // the chosen duration
        const auto secondsSinceRaid =
            highlight.value("seconds_since_event").toDouble();
        if (secondsSinceRaid / 60.0 > minutes)
        {
            continue;
        }

        QString sourceName;
        {
            auto names = this->incomingRaiderNames_.access();
            auto it =
                names->find(highlight.value("source_channel_id").toString());
            if (it != names->end())
            {
                sourceName = it->second;
            }
        }

        {
            auto pending = this->pendingRaiderMessages_.access();
            pending->setMaxCost(256);
            pending->insert(messageId, new QString(sourceName));
        }

        if (const auto original = this->findMessageByID(messageId))
        {
            if (!original->flags.has(MessageFlag::Raider))
            {
                auto replacement = original->clone();
                this->applyRaiderStatus(replacement);
                this->replaceMessage(original, replacement);
            }
        }
        return;
    }
}

namespace {

/// Days since an account was made, if it's new enough to label
int newAccountDays(qint64 createdMs)
{
    const auto limit = getSettings()->newAccountLabelDays.getValue();
    if (limit <= 0 || createdMs <= 0)
    {
        return -1;
    }
    const auto days = (QDateTime::currentMSecsSinceEpoch() - createdMs) /
                      (24LL * 3600 * 1000);
    return days < limit ? static_cast<int>(std::max<qint64>(0, days)) : -1;
}

}  // namespace

void TwitchChannel::applyAccountAge(const MessagePtrMut &message)
{
    // Only from the main thread (the lookups and their timers live there)
    if (QThread::currentThread() != QCoreApplication::instance()->thread())
    {
        return;
    }
    if (!message || message->loginName.isEmpty() ||
        getSettings()->newAccountLabelDays.getValue() <= 0 ||
        !this->hasModRights() ||
        message->loginName.compare(this->getName(), Qt::CaseInsensitive) == 0)
    {
        return;
    }
    const auto login = message->loginName.toLower();
    if (auto it = this->accountCreated_.find(login);
        it != this->accountCreated_.end())
    {
        message->accountAgeDays = newAccountDays(it->second);
        return;
    }
    this->accountLookupQueue_.insert(login);
    if (!this->accountLookupScheduled_)
    {
        // Wait a moment so several new chatters are looked up together
        this->accountLookupScheduled_ = true;
        QTimer::singleShot(1500, [weak = this->weak_from_this()] {
            if (auto self =
                    std::static_pointer_cast<TwitchChannel>(weak.lock()))
            {
                self->lookUpAccountAges();
            }
        });
    }
}

void TwitchChannel::lookUpAccountAges()
{
    this->accountLookupScheduled_ = false;
    QStringList logins;
    for (auto it = this->accountLookupQueue_.begin();
         it != this->accountLookupQueue_.end() && logins.size() < 100;)
    {
        logins.append(*it);
        // Remember it's being looked up, so it isn't asked for again
        this->accountCreated_.emplace(*it, 0);
        it = this->accountLookupQueue_.erase(it);
    }
    if (logins.isEmpty())
    {
        return;
    }
    if (!this->accountLookupQueue_.empty())
    {
        this->accountLookupScheduled_ = true;
        QTimer::singleShot(1500, [weak = this->weak_from_this()] {
            if (auto self =
                    std::static_pointer_cast<TwitchChannel>(weak.lock()))
            {
                self->lookUpAccountAges();
            }
        });
    }
    getHelix()->fetchUsers(
        {}, logins,
        [weak = this->weak_from_this()](const std::vector<HelixUser> &users) {
            auto self = std::static_pointer_cast<TwitchChannel>(weak.lock());
            if (!self)
            {
                return;
            }
            for (const auto &user : users)
            {
                const auto created =
                    QDateTime::fromString(user.createdAt, Qt::ISODateWithMs);
                if (!created.isValid())
                {
                    continue;
                }
                const auto login = user.login.toLower();
                self->accountCreated_[login] = created.toMSecsSinceEpoch();
                if (newAccountDays(created.toMSecsSinceEpoch()) >= 0)
                {
                    self->labelNewAccount(login);
                }
            }
        },
        [](auto &&...) {});
}

void TwitchChannel::labelNewAccount(const QString &login)
{
    const auto it = this->accountCreated_.find(login);
    if (it == this->accountCreated_.end())
    {
        return;
    }
    const auto days = newAccountDays(it->second);
    if (days < 0)
    {
        return;
    }
    // Messages already in chat from them get the label too
    const auto snapshot = this->getMessageSnapshot();
    for (const auto &message : snapshot)
    {
        if (message && message->accountAgeDays < 0 &&
            message->loginName.compare(login, Qt::CaseInsensitive) == 0 &&
            !message->flags.has(MessageFlag::System))
        {
            auto replacement = message->clone();
            replacement->accountAgeDays = days;
            this->replaceMessage(message, replacement);
        }
    }
}

void TwitchChannel::applyRaiderStatus(const MessagePtrMut &message) const
{
    if (!message || message->flags.has(MessageFlag::Raider))
    {
        return;
    }
    QString sourceName;
    {
        auto pending = this->pendingRaiderMessages_.access();
        const auto *found = pending->object(message->id);
        if (!found)
        {
            return;
        }
        sourceName = *found;
    }
    message->flags.set(MessageFlag::Raider);
    message->raidSourceName = sourceName;
}

void TwitchChannel::markMonitoredMessage(const QString &messageId,
                                         const QString &description)
{
    if (messageId.isEmpty())
    {
        return;
    }
    {
        auto pending = this->monitoredMessages_.access();
        pending->setMaxCost(256);
        pending->insert(messageId, new QString(description));
    }
    if (const auto original = this->findMessageByID(messageId))
    {
        if (!original->flags.has(MessageFlag::MonitoredMessage))
        {
            auto replacement = original->clone();
            this->applyMonitoredStatus(replacement);
            this->replaceMessage(original, replacement);
            this->notifyLowTrustMessage(replacement);
        }
    }
}

void TwitchChannel::notifyLowTrustMessage(const MessagePtr &message)
{
    const auto *settings = getSettings();
    if (!message || !settings->enableLowTrustHighlight ||
        message->flags.has(MessageFlag::RecentMessage) ||
        !(message->flags.has(MessageFlag::MonitoredMessage) ||
          message->flags.has(MessageFlag::RestrictedMessage)))
    {
        return;
    }
    if (settings->showLowTrustInMentions)
    {
        getApp()->getTwitch()->getMentionsChannel()->addMessage(
            message, MessageContext::Repost);
    }
    MessageBuilder::triggerHighlights(
        this, message,
        HighlightAlert{
            .customSound = QUrl(settings->lowTrustHighlightSoundUrl.getValue()),
            .playSound = settings->enableLowTrustHighlightSound,
            .windowAlert = settings->enableLowTrustHighlightTaskbar,
            .isPing = settings->pingLowTrustHighlight,
            .pingColor =
                *ColorProvider::instance().color(ColorType::LowTrustHighlight),
        });
}

void TwitchChannel::applyMonitoredStatus(const MessagePtrMut &message) const
{
    if (!message || message->flags.has(MessageFlag::MonitoredMessage))
    {
        return;
    }
    QString description;
    {
        auto pending = this->monitoredMessages_.access();
        const auto *found = pending->object(message->id);
        if (!found)
        {
            return;
        }
        description = *found;
    }
    message->flags.set(MessageFlag::MonitoredMessage);
    auto label = std::make_unique<TextElement>(
        u"Monitored"_s, MessageElementFlag::Misc, MessageColor::System);
    label->setTooltip(description.toHtmlEscaped());
    const auto username =
        std::ranges::find_if(message->elements, [](const auto &element) {
            return element->getFlags().has(MessageElementFlag::Username);
        });
    message->elements.insert(username, std::move(label));
}

std::shared_ptr<ChannelAvatarSource> TwitchChannel::channelAvatar() const
{
    return this->channelAvatar_;
}

void TwitchChannel::schedulePinnedMessageExpiry()
{
    this->pinnedMessageExpiryTimer_.stop();

    std::optional<QDateTime> endsAt;
    {
        const auto locked = this->currentPin_.accessConst();
        if (locked->has_value() && (*locked)->endsAt &&
            (*locked)->endsAt->isValid())
        {
            endsAt = (*locked)->endsAt->toUTC();
        }
    }

    if (!endsAt)
    {
        return;
    }

    const auto remainingMs = QDateTime::currentDateTimeUtc().msecsTo(*endsAt);
    if (remainingMs <= 0)
    {
        this->handlePinnedMessageExpiry();
        return;
    }

    this->pinnedMessageExpiryTimer_.start(static_cast<int>(
        std::min<qint64>(remainingMs, std::numeric_limits<int>::max())));
}

void TwitchChannel::handlePinnedMessageExpiry()
{
    std::optional<QDateTime> endsAt;
    {
        const auto locked = this->currentPin_.accessConst();
        if (locked->has_value() && (*locked)->endsAt &&
            (*locked)->endsAt->isValid())
        {
            endsAt = (*locked)->endsAt->toUTC();
        }
    }

    if (!endsAt)
    {
        return;
    }

    if (QDateTime::currentDateTimeUtc() < *endsAt)
    {
        this->schedulePinnedMessageExpiry();
        return;
    }

    this->invalidatePinnedMessageRefresh();
    this->setPinnedMessage(std::nullopt);
    this->schedulePinnedMessageRefresh(750);
}

void TwitchChannel::invalidatePinnedMessageRefresh()
{
    this->pinnedMessageRefreshTimer_.stop();
    this->pinnedMessageRequestGeneration_.fetch_add(1);
    this->pinnedMessageFetchInFlight_ = false;
    this->pinnedMessageRefreshFailures_ = 0;
}

void TwitchChannel::schedulePinnedMessageRefresh(int delayMs)
{
    if (isAppAboutToQuit() || this->roomId().isEmpty() ||
        !getSettings()->enablePinnedMessages)
    {
        return;
    }

    this->pinnedMessageRefreshTimer_.start(std::max(0, delayMs));
}

void TwitchChannel::refreshPinnedMessageIfStale()
{
    if (this->pinnedMessageFetchInFlight_)
    {
        return;
    }

    const auto now = QDateTime::currentDateTimeUtc();
    if (this->lastPinnedMessageRefreshAt_.isValid() &&
        this->lastPinnedMessageRefreshAt_.msecsTo(now) <
            PINNED_MESSAGE_REFRESH_INTERVAL_MS)
    {
        return;
    }

    this->refreshPinnedMessage();
}

void TwitchChannel::unpinKnownMessage(PinnedMessage pin)
{
    const auto channelID = this->roomId();
    if (channelID.isEmpty())
    {
        this->addSystemMessage(
            "Cannot unpin messages before the channel finishes loading.");
        return;
    }

    const auto weak = this->weak_from_this();

    if (!MoltorinoAuth::hasConfiguredAuth())
    {
        auto account = getApp()->getAccounts()->twitch.getCurrent();
        if (!account || account->isAnon() || account->getUserId().isEmpty())
        {
            this->addSystemMessage(
                "You must be logged in to Twitch to unpin messages.");
            return;
        }
        if (pin.messageId.isEmpty())
        {
            this->addSystemMessage("The current pin is missing its message ID. "
                                   "Refresh it and try again.");
            return;
        }

        this->invalidatePinnedMessageRefresh();
        const auto mutationGeneration =
            this->pinnedMessageRequestGeneration_.load();
        getHelix()->unpinChatMessage(
            channelID, account->getUserId(), pin.messageId,
            [weak, mutationGeneration] {
                if (auto shared =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                    shared && shared->pinnedMessageRequestGeneration_.load() ==
                                  mutationGeneration)
                {
                    shared->schedulePinnedMessageRefresh(750);
                }
            },
            [weak, mutationGeneration](HelixPinMessageError error,
                                       const QString &message) {
                if (auto shared =
                        std::dynamic_pointer_cast<TwitchChannel>(weak.lock()))
                {
                    shared->addSystemMessage(
                        "Failed to unpin message: " +
                        nativePinErrorText("unpin the message", error,
                                           message));
                    if (shared->pinnedMessageRequestGeneration_.load() ==
                            mutationGeneration &&
                        (error == HelixPinMessageError::Unknown ||
                         error == HelixPinMessageError::Forwarded))
                    {
                        shared->schedulePinnedMessageRefresh(750);
                    }
                }
            });
        return;
    }

    QString authError;
    auto auth = MoltorinoAuth::resolveModerationToken(
        channelID, this->getName(), &authError);
    if (!auth.hasToken())
    {
        this->addSystemMessage(authError);
        return;
    }
    if (pin.pinId.isEmpty())
    {
        this->addSystemMessage("The current pin is missing its Twitch pin ID. "
                               "Refresh it and try again.");
        return;
    }

    this->invalidatePinnedMessageRefresh();
    const auto mutationGeneration =
        this->pinnedMessageRequestGeneration_.load();
    TwitchGql::unpinMessage(
        pin.pinId, auth.token,
        [weak, mutationGeneration] {
            if (auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock());
                shared && shared->pinnedMessageRequestGeneration_.load() ==
                              mutationGeneration)
            {
                shared->schedulePinnedMessageRefresh(750);
            }
        },
        [weak](const QString &error) {
            if (auto shared =
                    std::dynamic_pointer_cast<TwitchChannel>(weak.lock()))
            {
                shared->addSystemMessage(
                    "Failed to unpin message: " +
                    normalizeMoltorinoAuthError("unpinning messages", error));
            }
        });
}

}  // namespace chatterino
