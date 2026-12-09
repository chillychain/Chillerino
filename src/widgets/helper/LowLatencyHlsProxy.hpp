#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QUrl>

#include <deque>
#include <optional>
#include <vector>

class QNetworkAccessManager;
class QNetworkReply;
class QTcpServer;
class QTcpSocket;
class QTimer;

namespace chatterino {

/// Chillerino: downloads a live stream (Twitch or Kick) itself and hands it
/// to the player as one continuous stream from a tiny local web server, the
/// way Streamlink does.
///
/// - The stream's list of parts is checked every half second, and each new
///   part is downloaded the moment it's listed, a few at a time. The player's
///   own downloader only rechecks about once per part (around every 2
///   seconds), so this gets video to it sooner and more steadily.
/// - Low-latency "prefetch" parts, which Twitch lists before they're
///   finished, are downloaded while they're being made.
/// - Twitch ad breaks are recognised, and can be left out of the stream.
/// - Time stamps in the list tell how far behind live the player is.
class LowLatencyHlsProxy : public QObject
{
public:
    explicit LowLatencyHlsProxy(QObject *parent);
    ~LowLatencyHlsProxy() override;

    /// Starts relaying this media playlist. Returns the local address to
    /// play, or an empty string if the local server couldn't start.
    QString start(const QUrl &upstream, bool prefetch, bool skipAds = false);
    void stop();

    /// Seconds between now and the newest video handed to the player (0
    /// while a part that's still being made is coming in), if the stream has
    /// time stamps
    std::optional<double> liveEdgeAge() const;

    /// Whether the latest playlist had low-latency parts
    bool hasPrefetch() const;

    struct AdState {
        double secondsLeft = 0;
        double length = 0;
    };
    /// The Twitch ad break at the moment `behindSeconds` behind live, if any
    std::optional<AdState> adAt(double behindSeconds) const;
    /// Whether ad parts are being left out of the stream
    bool skipsAds() const;

private:
    struct Part {
        qint64 sequence = -1;
        QUrl url;
        double duration = 2.0;
        QDateTime start;
        bool init = false;
        QPointer<QNetworkReply> reply;
        QByteArray data;
        qsizetype written = 0;
        bool done = false;
        bool failed = false;
    };

    void onNewConnection();
    void onReadyRead(QTcpSocket *socket);
    void beginSession(QTcpSocket *socket);
    void endSession();
    void poll();
    void handlePlaylist(const QByteArray &playlist);
    void startDownloads();
    void flush();
    void noteAdBreak(const QDateTime &start, const QDateTime &end);
    void updateClock(const QByteArray &dateHeader);
    QDateTime serverNow() const;

    QTcpServer *server_ = nullptr;
    QNetworkAccessManager *network_ = nullptr;
    QTimer *pollTimer_ = nullptr;

    QUrl upstream_;
    bool prefetch_ = true;
    bool skipAds_ = false;
    int generation_ = 0;
    QByteArray path_;

    // The player's connection and what's on its way to it
    QPointer<QTcpSocket> client_;
    std::deque<Part> queue_;
    qint64 nextSequence_ = -1;
    QString lastMapUrl_;
    bool pollInFlight_ = false;
    int playlistFailures_ = 0;

    // Live edge
    QDateTime lastWrittenEnd_;
    bool hasPrefetch_ = false;
    /// Seconds to add to the local clock to get the server's clock
    double clockOffset_ = 0;

    // Ads
    struct AdBreak {
        QDateTime start;
        QDateTime end;
    };
    std::vector<AdBreak> adBreaks_;
};

}  // namespace chatterino
