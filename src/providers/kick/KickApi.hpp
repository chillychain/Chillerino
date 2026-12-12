#pragma once

#include "util/Expected.hpp"

#include <QDateTime>
#include <QString>
#include <QStringList>
#include <QTimeZone>

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace chatterino {

class BoostJsonObject;
class NetworkRequest;

struct KickPrivateUserInfo {
    KickPrivateUserInfo(BoostJsonObject obj);

    uint64_t userID = 0;
    QString username;
    std::optional<QString> profilePictureURL;
};

struct KickPrivateChatroomInfo {
    KickPrivateChatroomInfo(BoostJsonObject obj);

    uint64_t roomID = 0;
    QDateTime createdAt;
    bool subscribersMode = false;
    bool emotesMode = false;
    std::optional<std::chrono::seconds> slowModeDuration;
    std::optional<std::chrono::minutes> followersModeDuration;
};

struct KickPrivateChannelSubBadge {
    KickPrivateChannelSubBadge(BoostJsonObject obj);
    unsigned months;
    QString badgeImageUrl;
};

struct KickPrivateChannelInfo {
    KickPrivateChannelInfo(BoostJsonObject obj);

    uint64_t channelID = 0;
    uint64_t followersCount = 0;
    QString slug;
    KickPrivateUserInfo user;
    KickPrivateChatroomInfo chatroom;
    std::vector<KickPrivateChannelSubBadge> subBadges;
    std::optional<bool> isLive;
    QString streamTitle;
    /// Chillerino: the profile banner, for usercards (may be empty)
    QString bannerUrl;
    /// Chillerino: the live video's HLS link, for the stream player
    QString playbackUrl;
    /// Chillerino: live details for signed-out viewers
    uint64_t viewerCount = 0;
    QDateTime startTime;
    QString categoryName;
};

struct KickPrivateUserInChannelInfo {
    KickPrivateUserInChannelInfo(BoostJsonObject obj);

    uint64_t userID = 0;
    std::optional<QDateTime> followingSince;
    std::optional<uint16_t> subscriptionMonths;
    std::optional<QString> profilePictureURL;
};

struct KickPrivateEmoteInfo {
    KickPrivateEmoteInfo(BoostJsonObject obj);

    uint64_t emoteID = 0;
    QString name;
    bool subscribersOnly = false;
};

struct KickPrivateEmoteSetInfo {
    KickPrivateEmoteSetInfo(BoostJsonObject obj);

    std::optional<uint64_t> userID;
    std::vector<KickPrivateEmoteInfo> emotes;
};

struct KickCategoryInfo {
    KickCategoryInfo(BoostJsonObject obj);

    QString name;
};

struct KickStreamInfo {
    KickStreamInfo(BoostJsonObject obj);

    bool isLive = false;
    uint64_t viewerCount = 0;
    QDateTime startTime;
    QString thumbnailUrl;
};

struct KickChannelInfo {
    KickChannelInfo(BoostJsonObject obj);

    uint64_t userID = 0;
    KickCategoryInfo category;
    KickStreamInfo stream;
    QString streamTitle;
    QString slug;
};

/// Chillerino: a category found by name
struct KickCategoryResult {
    explicit KickCategoryResult(BoostJsonObject obj);
    uint64_t id = 0;
    QString name;
};

/// Chillerino: a channel reward of the logged-in streamer
struct KickReward {
    explicit KickReward(BoostJsonObject obj);
    QString id;
    QString title;
    uint64_t cost = 0;
    bool userInputRequired = false;
};

/// Chillerino: a pending redemption. Kick may group them by reward, in which
/// case the group's reward is filled in
struct KickRedemption {
    explicit KickRedemption(BoostJsonObject obj);
    QString id;
    QString rewardID;
    QString rewardTitle;
    uint64_t userID = 0;
    QString userName;
    QString userInput;
    QDateTime redeemedAt;
    /// Filled in when the item was a group of redemptions for one reward
    std::vector<KickRedemption> grouped;
};

struct KickPrivateChannelInfoSmall {
    explicit KickPrivateChannelInfoSmall(BoostJsonObject obj);
    KickPrivateUserInfo user;
};

class KickApi
{
public:
    template <typename T>
    using Callback = std::function<void(ExpectedStr<T>)>;

    static KickApi *instance();

    static void privateChannelInfo(const QString &username,
                                   Callback<KickPrivateChannelInfo> cb);

    static void privateChannelInfoSmall(
        const QString &slug, Callback<KickPrivateChannelInfoSmall> cb);

    static void privateChannelHistory(uint64_t channelID,
                                      Callback<BoostJsonObject> cb);

    static void privateUserInChannelInfo(
        const QString &userUsername, const QString &channelUsername,
        Callback<KickPrivateUserInChannelInfo> cb);

    static void privateEmotesInChannel(
        const QString &username,
        Callback<std::vector<KickPrivateEmoteSetInfo>> cb);

    void sendMessage(uint64_t broadcasterUserID, const QString &message,
                     const QString &replyToMessageID, Callback<void> cb);

    void getChannels(std::span<uint64_t> userIDs,
                     Callback<std::vector<KickChannelInfo>> cb);

    void getChannelByName(const QString &usernameOrSlug,
                          Callback<KickChannelInfo> cb);

    void banUser(uint64_t broadcasterUserID, uint64_t userID,
                 std::optional<std::chrono::minutes> duration,
                 const QString &reason, Callback<void> cb);

    void unbanUser(uint64_t broadcasterUserID, uint64_t userID,
                   Callback<void> cb);

    void deleteChatMessage(const QString &messageID, Callback<void> cb);

    /// Chillerino: stream title and category of the logged-in streamer
    void updateChannel(std::optional<uint64_t> categoryID,
                       std::optional<QString> title, Callback<void> cb);
    void searchCategories(const QString &name,
                          Callback<std::vector<KickCategoryResult>> cb);

    /// Chillerino: channel rewards of the logged-in streamer
    void getRewards(Callback<std::vector<KickReward>> cb);
    void getPendingRedemptions(Callback<std::vector<KickRedemption>> cb);
    void manageRedemptions(bool accept, const QStringList &ids,
                           Callback<void> cb);

    void setAuth(const QString &authToken);

private:
    KickApi();

    template <typename T>
    void getJson(const QString &endpoint, Callback<T> cb);

    template <typename T>
    void postJson(const QString &endpoint, const QJsonObject &json,
                  Callback<T> cb);

    template <typename T>
    void deleteJson(const QString &endpoint, const QJsonObject &json,
                    Callback<T> cb);

    template <typename T>
    void deleteEmptyBody(const QString &endpoint, Callback<T> cb);

    template <typename T>
    void doRequest(NetworkRequest &&req, Callback<T> cb);

    QByteArray authToken;
};

KickApi *getKickApi();

}  // namespace chatterino
