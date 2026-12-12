#pragma once

#include "common/Channel.hpp"
#include "common/websockets/WebSocketPool.hpp"
#include "messages/Emote.hpp"
#include "messages/MessageElement.hpp"

#include <QColor>
#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QJsonObject>
#include <QTimer>
#include <QUrlQuery>

#include <functional>
#include <memory>
#include <optional>

namespace chatterino {

/// Chillerino: a Bilibili live room's danmaku (chat).
///
/// The channel's name is the room number, like "21452505". Chat is read from
/// Bilibili's live chat server. Bilibili hides chatters' names unless you're
/// logged in, so a login cookie (Settings > Chillerino > Bilibili) shows real
/// names and lets you send messages.
class BilibiliChannel : public Channel
{
public:
    /// Takes a room number or a live.bilibili.com link
    static ChannelPtr getOrCreate(const QString &source);
    /// The room number in a room number or live.bilibili.com link, or empty
    static QString normalizeRoom(const QString &source);

    /// The saved login cookie, loaded from the system's credential store
    static void loadLogin();
    /// Runs once the saved login has been read
    static void onLoginLoaded(std::function<void()> action);
    /// Asks Bilibili whether the saved cookie is logged in, and as whom
    static void checkLogin(
        std::function<void(bool loggedIn, QString name)> done);
    static void setLoginCookie(const QString &cookie);
    static bool isLoggedIn();
    /// The logged in user's Bilibili ID, or 0
    static qint64 loggedInUid();

    explicit BilibiliChannel(const QString &room);
    ~BilibiliChannel() override;

    const QString &getDisplayName() const override;
    const QString &getLocalizedName() const override;
    bool isLive() const override;
    bool isWritable() const override;
    bool canSendMessage() const override;
    void sendMessage(const QString &message) override;
    bool canReconnect() const override;
    void reconnect() override;

    // Called from the chat connection
    void socketOpened(quint64 generation);
    void socketClosed(quint64 generation);
    void socketFailed(quint64 generation, const QString &reason);
    void receiveFrame(quint64 generation, const QByteArray &data);

    pajlada::Signals::NoArgSignal liveStatusChanged;
    /// Chillerino: the room's emoji list (for the emote menu) changed
    pajlada::Signals::NoArgSignal bilibiliEmotesChanged;
    /// Emoji that can be typed in this room: Bilibili's list when it can be
    /// loaded, plus any seen in chat
    std::shared_ptr<const EmoteMap> bilibiliEmotes() const;
    /// Stickers (sent as a whole message), named by their sticker ID
    std::shared_ptr<const EmoteMap> bilibiliStickers() const;
    pajlada::Signals::NoArgSignal streamDataChanged;

    struct StreamInfo {
        QString title;
        QString area;
        /// A recent frame of the stream (or the room's cover)
        QString thumbnailUrl;
        qint64 viewers = -1;
        QDateTime liveSince;
    };
    const StreamInfo &streamInfo() const;

    /// What chat has shown about a chatter, for usercards. The key is their
    /// user ID, or "name:" and their name when Bilibili hides the ID.
    struct UserInfo {
        qint64 uid = 0;
        QString name;
        QString face;
        QString roles;
    };
    std::optional<UserInfo> userInfo(const QString &key) const;
    /// Refreshes the title, viewers and thumbnail (at most every 30 seconds)
    void refreshStreamInfo();

    /// Chillerino: whether the logged-in user is this room's streamer or one
    /// of its moderators (房管), so they can mute chatters
    bool canModerate() const;
    /// The user ID of a chatter seen in chat, by name or "id:<uid>". 0 if
    /// unknown
    qint64 findUser(const QString &nameOrID) const;
    /// Mutes a chatter. hours: -1 for good, 0 for the rest of this stream
    void muteUser(qint64 uid, int hours);
    void unmuteUser(qint64 uid);

private:
    void start();
    void requestDanmuInfo(quint64 generation, bool withLogin);
    void connectChat(qint64 roomID, const QString &token, const QString &host,
                     int port, bool withLogin);
    void retry(const QString &error);
    void handlePackets(const QByteArray &data, int depth);
    void handleCommand(const QJsonObject &command);
    void addDanmaku(const QJsonObject &command);
    MessagePtr addUserMessage(qint64 uid, const QString &name,
                              const QString &label, const QString &text,
                              const QHash<QString, EmotePtr> &emotes,
                              const std::shared_ptr<QColor> &highlight,
                              bool event);
    void notice(const QString &text);
    void addFeedEvent(qint64 uid, const QString &name, const QString &text,
                      int type);
    void postModeration(const QString &url, QUrlQuery form,
                        std::function<void(const QJsonObject &)> done);
    void loadEmoteList();
    void rememberEmote(const QString &code, const EmotePtr &emote);

    std::weak_ptr<BilibiliChannel> weakSelf() const;

    QString displayName_;
    std::shared_ptr<const EmoteMap> emotes_ = std::make_shared<EmoteMap>();
    std::shared_ptr<const EmoteMap> stickers_ = std::make_shared<EmoteMap>();
    qint64 roomID_ = 0;
    qint64 anchorUid_ = 0;
    bool live_ = false;
    bool selfIsMod_ = false;
    bool connected_ = false;
    bool everConnected_ = false;
    quint64 generation_ = 0;
    int failures_ = 0;
    QString lastNotice_;
    QString pendingToken_;
    bool chatUsesLogin_ = false;
    bool loginRefusedForChat_ = false;
    /// 0: login with cookies sent to the chat server, 1: login without them
    int loginChatAttempt_ = 0;
    bool socketWasOpened_ = false;
    QString lastSocketError_;
    QString loginFailureDetail_;
    /// Badges for the danmaku being built (set by addDanmaku)
    std::vector<std::pair<EmotePtr, MessageElementFlag>> pendingBadges_;

    WebSocketHandle socket_;
    QTimer heartbeat_;
    QTimer retryTimer_;
    QTimer infoTimer_;
    StreamInfo streamInfo_;
    QHash<QString, UserInfo> users_;
    QString pendingNameColor_;
    QString pendingFace_;
    QString pendingUserHash_;
    QString pendingRoles_;
    qint64 lastInfoRefresh_ = 0;
    QElapsedTimer lastSend_;
    QObject lifetime_;
};

}  // namespace chatterino
