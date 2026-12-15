#pragma once

#include "common/Channel.hpp"
#include "common/ChannelChatters.hpp"
#include "messages/Emote.hpp"
#include "providers/BannerSource.hpp"
#include "providers/youtube/YouTubeApi.hpp"
#include "providers/youtube/YouTubeTypes.hpp"

#include <pajlada/signals/signal.hpp>
#include <QUrl>

#include <chrono>
#include <cstdint>
#include <deque>
#include <optional>
#include <unordered_map>
#include <unordered_set>

namespace chatterino {

class YouTubeChatServer;
struct YouTubeAuthor;

class YouTubeChannel : public Channel,
                       public ChannelChatters,
                       public BannerSource
{
public:
    YouTubeChannel(QString stableSource, YouTubeChatServer &server);
    ~YouTubeChannel() override;

    std::shared_ptr<YouTubeChannel> sharedFromThis();
    std::weak_ptr<YouTubeChannel> weakFromThis();

    const QString &getDisplayName() const override;
    const QString &getLocalizedName() const override;
    bool canSendMessage() const override;
    bool isWritable() const override;
    void sendMessage(const QString &message) override;
    bool isMod() const override;
    bool isBroadcaster() const override;
    bool hasModRights() const override;
    bool isLive() const override;
    bool canReconnect() const override;
    void reconnect() override;
    QString getCurrentStreamID() const override;
    QUrl browserUrl() const;

    const QString &channelID() const;
    const QString &videoID() const;
    const QString &liveChatID() const;
    const QString &streamTitle() const;
    /// Current viewers, if YouTube has told us
    std::optional<qint64> viewerCount() const;
    /// Like "1,234 watching now"
    const QString &viewerCountText() const;
    void applyLiveMetadata(const YouTubeLiveMetadata &metadata);
    std::shared_ptr<const EmoteMap> youtubeEmotes() const;
    EmotePtr youtubeEmote(QStringView shortcut) const;

    void beginResolving();
    void applyResolved(const YouTubeResolvedChannel &resolved);
    void applyResolutionError(const QString &error);
    void receiveMessages(const std::vector<YouTubeMessage> &messages,
                         bool historical);
    void setObservedSelfRole(const YouTubeAuthor &author);
    void setConnectionState(bool connected, const QString &detail = {});
    void markChatEnded();
    void refreshAccountState(bool recheckRole = false);

    void deleteMessage(const QString &messageID);
    void moderateUser(const QString &channelID,
                      std::optional<std::chrono::seconds> duration);
    bool canUnbanUser(const QString &channelID) const;
    void unbanUser(const QString &channelID);

    bool canUseModerationTools() const;

    /// Chillerino: polls and moderators. YouTube only lets the channel owner
    /// do these
    void startPoll(const QString &question, const QStringList &options);
    void endPoll();
    void setModerator(const QString &channelID, bool moderator);

    bool canModerateTarget(const YouTubeAuthor &author) const;

    /// Chillerino: like Twitch's "Monitor" (low trust), but kept on this
    /// computer only: the user's messages get a "Monitored user" label and
    /// the low trust highlight. Nobody else sees it
    bool isMonitoredUser(const QString &userChannelID) const;
    void setMonitoredUser(const QString &userChannelID, bool monitored);

    pajlada::Signals::NoArgSignal liveStatusChanged;
    pajlada::Signals::NoArgSignal streamDataChanged;
    pajlada::Signals::NoArgSignal userStateChanged;
    pajlada::Signals::NoArgSignal moderationStateChanged;
    pajlada::Signals::NoArgSignal youtubeEmotesChanged;

private:
    struct PendingModerationEcho {
        QString key;
        QString targetChannelID;
        MessagePtr message;
        std::chrono::steady_clock::time_point receivedAt;
    };

    struct KnownAuthorRole {
        bool isOwner = false;
        bool isModerator = false;
    };

    using UnauthorizedRetry = std::function<bool(const YouTubeApiError &error)>;
    using AuthenticatedAction = std::function<void(
        const QString &accessToken, UnauthorizedRetry retryUnauthorized)>;
    using AuthenticationFailure = std::function<void(const QString &error)>;

    void addLoginMessage();
    /// Runs an owner-only action with a fresh token, reporting errors in chat
    void runOwnerAction(
        const QString &what,
        std::function<void(const QString &accessToken,
                           std::function<void(const YouTubeApiError &)> fail,
                           std::function<void()> done)>
            action,
        std::function<void()> onDone = {});
    QString ownPollMessageID_;

    /// Chillerino: YouTube's web chat only says "a moderator removed
    /// messages". For moderators and owners, YouTube's API says who did it
    /// and whether it was a timeout or a ban, so look it up and replace the
    /// notice
    void requestModerationDetails(const QString &targetChannelID);
    void requestDeletionDetails(const QString &messageID);
    void lookUpModerationDetails();
    /// "<mod> deleted a message from <user>: <text>", from the API's event
    void addDeletionNotice(const YouTubeMessage &deletion);
    std::unordered_set<QString> moderationLookupTargets_;
    std::unordered_set<QString> moderationLookupDeletions_;
    bool moderationLookupScheduled_ = false;
    void withAccessToken(AuthenticatedAction action,
                         AuthenticationFailure failure = {});
    void loadCustomEmotes();
    void learnMessageEmotes(const std::vector<YouTubeMessage> &messages);
    void upgradePendingCustomEmotes();
    bool containsKnownCustomEmote(QStringView text) const;
    void receiveAcknowledgedMessage(YouTubeMessage message,
                                    QStringView localMessageID);
    void failPendingMessage(QStringView localMessageID, const QString &error);
    void failAllPendingMessages(const QString &error);
    QString displayNameForUser(const QString &channelID) const;
    /// Tracks pins and polls. Returns false if the event shouldn't be shown
    bool prepareBannerEvent(YouTubeMessage &source);
    /// Chillerino: pins and polls in the banners above chat
    void showPinBanner(const YouTubeMessage &source);
    void showPollBanner(const QString &id, const YouTubePoll &poll, bool ended);
    void disableMessagesForBan(const QString &channelID);
    void restoreMessagesForUser(const QString &channelID);
    void rejectModerationAccess(const YouTubeApiError &error);
    bool isCurrentModerationContext(std::uint64_t generation,
                                    const QString &liveChatID,
                                    const QString &accountID) const;

    YouTubeChatServer &server_;
    QString displayName_;
    QString channelID_;
    QString videoID_;
    QString liveChatID_;
    QString streamTitle_;
    std::optional<qint64> viewerCount_;
    QString viewerCountText_;
    /// Pinned banners we've shown, so we only announce matching unpins
    std::unordered_set<QString> pinnedBannerIDs_;
    struct ActivePoll {
        QString id;
        YouTubePoll poll;
    };
    std::optional<ActivePoll> activePoll_;
    YouTubeReadTransport readTransport_ = YouTubeReadTransport::Relay;
    std::shared_ptr<const EmoteMap> youtubeEmotes_ = EMPTY_EMOTE_MAP;
    bool live_ = false;
    bool liveStatusKnown_ = false;
    bool connected_ = false;
    bool everConnected_ = false;
    /// Chillerino: YouTube's chat session expires about once an hour and is
    /// renewed within seconds. The "disconnected" notice waits a bit so
    /// these quick renewals don't show up in chat.
    bool disconnectNoticePending_ = false;
    std::uint64_t disconnectNoticeGeneration_ = 0;
    bool observedMod_ = false;
    bool observedOwner_ = false;
    bool selfRoleKnown_ = false;
    QString roleAccountChannelID_;
    QString roleTargetChannelID_;

    std::uint64_t moderationGeneration_ = 0;
    bool resolutionErrorShown_ = false;
    bool reconnectNoticePending_ = false;
    bool offlineNoticeShown_ = false;
    bool chatEndedMessageSeen_ = false;
    bool initialResolutionNoticeShown_ = false;
    bool customEmojiSendNoticeShown_ = false;
    bool youtubeEmotesLoading_ = false;
    std::uint64_t youtubeEmoteGeneration_ = 0;
    std::unordered_map<QString, YouTubeMessage> pendingEmojiUpgrades_;
    std::unordered_map<QString, QString> banIDsByChannel_;
    std::unordered_map<QString, std::chrono::steady_clock::time_point>
        banCreatedAtByChannel_;
    std::unordered_set<QString> pendingModerationChannelIDs_;
    std::unordered_map<QString, KnownAuthorRole> knownAuthorRoles_;
    std::unordered_map<QString, std::unordered_set<QString>>
        restorableBanMessageIDs_;
    std::deque<PendingModerationEcho> pendingModerationEchoes_;
    YouTubePendingSendTracker pendingSends_;
    std::chrono::steady_clock::time_point lastSend_{};
};

}  // namespace chatterino
