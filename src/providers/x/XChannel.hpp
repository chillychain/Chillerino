#pragma once

#include "common/Channel.hpp"
#include "common/websockets/WebSocketPool.hpp"

#include <QDateTime>
#include <QHash>
#include <QJsonObject>
#include <QSet>
#include <QString>
#include <QTimer>

#include <deque>
#include <memory>

namespace chatterino {

/// Chillerino: an X (Twitter) live broadcast's chat, read only.
///
/// The channel's name is the broadcast ID, the part after
/// x.com/i/broadcasts/. Chat is read the way X's own web player does it when
/// you're logged out: a guest token, the broadcast's chat token, and X's
/// Periscope chat server. This isn't an official API, so X may change or
/// block it at any time.
class XChannel : public Channel
{
public:
    /// Takes a broadcast link (x.com/i/broadcasts/...) or a broadcast ID
    static ChannelPtr getOrCreate(const QString &source);
    /// The broadcast ID in a link or ID, or empty
    static QString normalizeBroadcast(const QString &source);

    explicit XChannel(const QString &broadcastID);
    ~XChannel() override;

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
    void receiveText(quint64 generation, const QByteArray &data);

    struct StreamInfo {
        QString title;
        /// The host's @handle and display name
        QString hostHandle;
        QString hostName;
        QString state;
        qint64 viewers = -1;
        QString thumbnailUrl;
        QDateTime startedAt;
    };
    const StreamInfo &streamInfo() const;
    pajlada::Signals::NoArgSignal liveStatusChanged;
    pajlada::Signals::NoArgSignal streamDataChanged;

private:
    std::weak_ptr<XChannel> weakSelf() const;
    void start();
    void notice(const QString &text);
    /// Broadcast details, then the chat token, then the chat server
    void bootstrap();
    void applyBroadcast(const QJsonObject &broadcast);
    void connectChat();
    void fetchHistory(bool backlog);
    void refreshBroadcast();
    void scheduleRetry(const QString &reason);
    /// Parses one chat server message (kind 1). Returns false if it wasn't
    /// a chat line
    bool handleChatPayload(const QString &payload, bool historical);
    void addChatMessage(const QString &uuid, const QString &username,
                        const QString &displayName, const QString &text,
                        const QDateTime &time, bool historical);

    QString displayName_;
    StreamInfo streamInfo_;
    bool live_ = false;
    bool ended_ = false;

    QString mediaKey_;
    QString chatEndpoint_;
    QString chatAccessToken_;
    quint64 generation_ = 0;
    WebSocketHandle socket_;
    bool socketOpen_ = false;

    /// Chat lines already shown, so the socket and the history poll don't
    /// show one twice
    QSet<QString> seen_;
    std::deque<QString> seenOrder_;
    /// Newest chat line's time, for polling history since then
    qint64 newestMs_ = 0;

    QTimer pollTimer_;
    QTimer refreshTimer_;
    QTimer retryTimer_;
    int retries_ = 0;
    bool reportedFailure_ = false;
};

}  // namespace chatterino
