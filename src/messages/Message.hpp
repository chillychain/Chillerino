#pragma once

#include "controllers/highlights/HighlightResult.hpp"
#include "messages/MessageFlag.hpp"
#include "providers/twitch/api/HelixEnums.hpp"
#include "providers/twitch/ChannelPointReward.hpp"
#include "util/DebugCount.hpp"
#include "util/QStringHash.hpp"

#include <QColor>
#include <QTime>

#include <cinttypes>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

class QJsonObject;

namespace chatterino {
class MessageElement;
class MessageThread;
class TwitchBadge;
class ScrollbarHighlight;
namespace automod {
struct ReviewItem;
}

enum class MessagePlatform : uint8_t {
    AnyOrTwitch,
    Kick,
    YouTube,
    TikTok,
    Bilibili,
    /// Chillerino: X (Twitter) live broadcasts
    X,
};

struct Message;
using MessagePtr = std::shared_ptr<const Message>;
using MessagePtrMut = std::shared_ptr<Message>;
/// Chillerino: the kinds of mod actions Twitch's mod actions feed can filter
enum class ModActionKind : uint8_t {
    None = 0,
    ChatWarning,
    MessageDeletion,
    AutoModLevel,
    Terms,
    Shoutout,
    SuspiciousUser,
    Roles,
    GuestStar,
    BanUnban,
    Raid,
    ModVip,
    TimeoutUntimeout,
    ChatMode,
    UnbanRequest,
    ClearChat,
    AutoMod,
};

struct Message {
    Message();
    ~Message();

    Message(const Message &) = delete;
    Message &operator=(const Message &) = delete;

    Message(Message &&) = delete;
    Message &operator=(Message &&) = delete;

    mutable MessageFlags flags;
    QTime parseTime;
    QString id;
    QString searchText;
    QString messageText;

    QString loginName;
    QString displayName;
    QString localizedName;
    QString userID;
    QString timeoutUser;
    QString channelName;
    QColor usernameColor;
    QDateTime serverReceivedTime;

    std::vector<TwitchBadge> twitchBadges;

    std::unique_ptr<const std::vector<TwitchBadge>> sharedChatSourceBadges;

    std::vector<std::pair<QString, QString>> twitchBadgeInfos;

    QStringList externalBadges;

    std::shared_ptr<QColor> highlightColor;
    std::shared_ptr<const std::vector<HighlightMatch>> highlightMatches;
    std::shared_ptr<const automod::ReviewItem> autoModReview;

    std::shared_ptr<MessageThread> replyThread;
    MessagePtr replyParent;
    MessagePtr translatedFrom;
    enum class ReplyStatus : std::uint8_t {

        NotReplyable,

        Replyable,

        ReplyableWithThread,

        NotReplyableWithThread,

        NotReplyableDueToThread,
    };
    ReplyStatus isReplyable() const;
    enum class ClientDetectionStatus : std::uint8_t {
        Unknown = 0,
        Web,
        Android,
        IOS,
        Abnormal,
    };
    static QString clientDetectionStatusToString(ClientDetectionStatus status);
    static ClientDetectionStatus classifyClientNonce(const QString &nonce);

    uint32_t count = 1;

    mutable bool frozen = false;

    MessagePlatform platform = MessagePlatform::AnyOrTwitch;

    std::vector<std::unique_ptr<MessageElement>> elements;
    ClientDetectionStatus clientDetection = ClientDetectionStatus::Unknown;

    bool emoteOnly = false;

    ScrollbarHighlight getScrollBarHighlight() const;
    bool isHiddenByClientNonce() const;
    bool usesTwitchGigantifyPresentation() const;

    bool isConnectionMessage() const;
    // parseTime has no date, so this wraps around at midnight
    qint64 msecsSinceParsed() const;

    QString getHeaderText() const;

    std::shared_ptr<ChannelPointReward> reward = nullptr;
    QString sharedChatSourceId;
    /// Chillerino: display name of the channel a raider came from
    QString raidSourceName;
    /// Chillerino: how many days old the sender's account is, when it's new
    /// enough to label (-1 otherwise)
    int accountAgeDays = -1;
    /// Chillerino: Twitch bits message effect (IRC tag animation-id):
    /// "simmer" (Emote Party), "rainbow-eclipse" or "cosmic-abyss"
    QString messageEffect;
    /// Chillerino: which kind of mod action this is (ModActionKind), so the
    /// mod actions window can filter it like Twitch
    uint8_t modAction = 0;
    /// Chillerino: login of the user a mod action was taken on
    QString modActionTarget;
    /// Chillerino: the exact mod action ("ban", "unban", "timeout",
    /// "untimeout", "delete", "warn", "vip", "unvip", "mod", "unmod", "raid",
    /// "unraid", "chat_mode", "terms", "clear", "approve_unban_request",
    /// "deny_unban_request", "unban_request", "shoutout", "suspicious_user")
    QString modActionName;
    /// Chillerino: Twitch's notice type (IRC msg-id, e.g. "charitydonation")
    QString noticeType;
    /// Chillerino: the bulk gift ("gift bomb") an individual gifted sub
    /// belongs to (IRC tag msg-param-community-gift-id)
    QString communityGiftId;
    /// Chillerino: shown as a Twitch-style card with this label (activity and
    /// mod actions windows)
    QString cardLabel;
    QColor cardColor;
    uint32_t bits{0};
    HelixAnnouncementColor announcementColor{HelixAnnouncementColor::Primary};

    std::shared_ptr<Message> clone() const;

    QJsonObject toJson() const;

    void freeze() const
    {
        this->frozen = true;
    }
};

}  // namespace chatterino
