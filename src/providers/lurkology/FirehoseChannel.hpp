#pragma once

#include "common/Channel.hpp"
#include "common/websockets/WebSocketPool.hpp"

#include <QObject>
#include <QTimer>

#include <memory>

namespace chatterino {

/// Chillerino: a sample of every Twitch chat message, live, from catquery's
/// public firehose (firehose.catquery.com, listed on Lurkology). All of
/// Twitch is thousands of messages a second, so it shows a steady sample
/// (Settings > Chillerino > Firehose sets the speed).
class FirehoseChannel : public Channel
{
public:
    struct Queue;

    /// One firehose is shared by every split showing it, and disconnects
    /// when the last one closes
    static ChannelPtr getOrCreate();

    FirehoseChannel();
    ~FirehoseChannel() override;

    const QString &getDisplayName() const override;
    const QString &getLocalizedName() const override;
    bool isWritable() const override;
    bool canSendMessage() const override;
    bool canReconnect() const override;
    void reconnect() override;

    void socketOpened(quint64 generation);
    void socketClosed(quint64 generation);

private:
    void connectSocket();
    void drain();

    std::shared_ptr<Queue> queue_;
    WebSocketHandle socket_;
    quint64 generation_ = 0;
    bool connected_ = false;
    int failures_ = 0;
    QTimer drainTimer_;
    QTimer retryTimer_;
    QObject lifetime_;
};

}  // namespace chatterino
