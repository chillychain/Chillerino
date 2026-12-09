#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QObject>
#include <QString>
#include <QUrl>

#include <optional>

class QNetworkAccessManager;
class QTcpServer;
class QTcpSocket;

namespace chatterino {

/// Chillerino: a tiny local web server that sits between the stream player
/// and Twitch (or Kick). Each time the player reloads the stream's playlist,
/// it fetches the real one and passes it on with two changes:
///
/// - Low-latency "prefetch" parts, which Twitch lists ahead of time but the
///   player would ignore, become normal parts, so the player downloads video
///   while it's still being made instead of a part or two later.
/// - The time stamps in it are kept, so the player can tell how far behind
///   live it really is.
///
/// Only the small playlist goes through here; the video itself is still
/// downloaded straight from Twitch.
class LowLatencyHlsProxy : public QObject
{
public:
    explicit LowLatencyHlsProxy(QObject *parent);
    ~LowLatencyHlsProxy() override;

    /// Starts serving this media playlist. Returns the local address to
    /// play, or an empty string if the local server couldn't start.
    QString start(const QUrl &upstream, bool prefetch);
    void stop();

    /// Seconds between now and the newest video in the latest playlist (0
    /// while prefetch parts are still being made), if the playlist has time
    /// stamps
    std::optional<double> liveEdgeAge() const;

    /// Whether the latest playlist had low-latency parts
    bool hasPrefetch() const;

private:
    void onNewConnection();
    void onReadyRead(QTcpSocket *socket);
    void respond(QTcpSocket *socket, const QByteArray &path);
    QByteArray rewrite(const QByteArray &playlist);
    void updateClock(const QByteArray &dateHeader);

    QTcpServer *server_ = nullptr;
    QNetworkAccessManager *network_ = nullptr;
    QUrl upstream_;
    bool prefetch_ = true;
    int generation_ = 0;
    QByteArray path_;

    // Live edge, in the server's clock
    QDateTime edge_;
    bool hasPrefetch_ = false;
    /// Seconds to add to the local clock to get the server's clock
    double clockOffset_ = 0;
};

}  // namespace chatterino
