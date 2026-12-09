#include "widgets/helper/LowLatencyHlsProxy.hpp"

#include <QHash>
#include <QHostAddress>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <cmath>

namespace chatterino {

using namespace Qt::Literals::StringLiterals;

namespace {

constexpr const char *PENDING_REQUEST = "chillerinoPendingRequest";
/// How often the list of parts is checked
constexpr int POLL_MS = 500;
/// Parts downloaded at the same time
constexpr size_t PARALLEL_DOWNLOADS = 3;
/// If the player stops reading (paused for a long time), start over at live
constexpr qint64 MAX_UNREAD_BYTES = 96LL * 1024 * 1024;

const QByteArray USER_AGENT = "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                              "AppleWebKit/537.36 (KHTML, like Gecko) "
                              "Chrome/126.0.0.0 Safari/537.36";

QByteArray simpleResponse(int status, const QByteArray &reason)
{
    return "HTTP/1.1 " + QByteArray::number(status) + ' ' + reason +
           "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
}

}  // namespace

LowLatencyHlsProxy::LowLatencyHlsProxy(QObject *parent)
    : QObject(parent)
    , server_(new QTcpServer(this))
    , network_(new QNetworkAccessManager(this))
    , pollTimer_(new QTimer(this))
{
    QObject::connect(this->server_, &QTcpServer::newConnection, this, [this] {
        this->onNewConnection();
    });
    this->pollTimer_->setInterval(POLL_MS);
    QObject::connect(this->pollTimer_, &QTimer::timeout, this, [this] {
        this->poll();
    });
}

LowLatencyHlsProxy::~LowLatencyHlsProxy()
{
    this->endSession();
}

QString LowLatencyHlsProxy::start(const QUrl &upstream, bool prefetch,
                                  bool skipAds)
{
    this->endSession();
    if (!this->server_->isListening() &&
        !this->server_->listen(QHostAddress::LocalHost, 0))
    {
        return {};
    }
    this->upstream_ = upstream;
    this->prefetch_ = prefetch;
    this->skipAds_ = skipAds;
    this->hasPrefetch_ = false;
    this->adBreaks_.clear();
    ++this->generation_;
    // A new address for each stream, so the player can't get the old one
    this->path_ =
        "/live/" + QByteArray::number(this->generation_) + '-' +
        QByteArray::number(QRandomGenerator::global()->bounded(1'000'000)) +
        ".ts";
    return u"http://127.0.0.1:%1"_s.arg(this->server_->serverPort()) +
           QString::fromLatin1(this->path_);
}

void LowLatencyHlsProxy::stop()
{
    ++this->generation_;
    this->path_.clear();
    this->endSession();
    this->hasPrefetch_ = false;
}

QDateTime LowLatencyHlsProxy::serverNow() const
{
    return QDateTime::currentDateTimeUtc().addMSecs(
        static_cast<qint64>(this->clockOffset_ * 1000));
}

std::optional<double> LowLatencyHlsProxy::liveEdgeAge() const
{
    const auto now = this->serverNow();
    QDateTime edge = this->lastWrittenEnd_;
    // A part that's coming in right now: its video is as new as it gets
    if (!this->queue_.empty())
    {
        const auto &head = this->queue_.front();
        if (!head.init && head.written > 0 && !head.done &&
            head.start.isValid())
        {
            edge = std::min(
                now,
                head.start.addMSecs(static_cast<qint64>(head.duration * 1000)));
        }
    }
    if (!edge.isValid())
    {
        return std::nullopt;
    }
    return std::max(0.0, double(edge.msecsTo(now)) / 1000.0);
}

bool LowLatencyHlsProxy::hasPrefetch() const
{
    return this->hasPrefetch_;
}

std::optional<LowLatencyHlsProxy::AdState> LowLatencyHlsProxy::adAt(
    double behindSeconds) const
{
    const auto at = this->serverNow().addMSecs(
        -static_cast<qint64>(std::max(0.0, behindSeconds) * 1000));
    for (const auto &ad : this->adBreaks_)
    {
        if (ad.start <= at && at < ad.end)
        {
            return AdState{
                .secondsLeft = double(at.msecsTo(ad.end)) / 1000.0,
                .length = double(ad.start.msecsTo(ad.end)) / 1000.0,
            };
        }
    }
    return std::nullopt;
}

bool LowLatencyHlsProxy::skipsAds() const
{
    return this->skipAds_;
}

// The player's connection

void LowLatencyHlsProxy::onNewConnection()
{
    while (auto *socket = this->server_->nextPendingConnection())
    {
        QObject::connect(socket, &QTcpSocket::disconnected, socket,
                         &QObject::deleteLater);
        QObject::connect(socket, &QTcpSocket::readyRead, this, [this, socket] {
            this->onReadyRead(socket);
        });
    }
}

void LowLatencyHlsProxy::onReadyRead(QTcpSocket *socket)
{
    if (socket == this->client_)
    {
        // Nothing more is expected from the player once streaming
        socket->readAll();
        return;
    }
    auto pending = socket->property(PENDING_REQUEST).toByteArray();
    pending += socket->readAll();
    const auto end = pending.indexOf("\r\n\r\n");
    if (end < 0)
    {
        if (pending.size() > 64 * 1024)
        {
            socket->abort();
            return;
        }
        socket->setProperty(PENDING_REQUEST, pending);
        return;
    }
    socket->setProperty(PENDING_REQUEST, QByteArray());
    const auto head = pending.left(end);
    const auto parts = head.left(head.indexOf("\r\n")).split(' ');
    if (parts.size() < 2 || this->path_.isEmpty() || parts[1] != this->path_)
    {
        socket->write(simpleResponse(404, "Not Found"));
        socket->disconnectFromHost();
        return;
    }
    if (parts[0] != "GET")
    {
        socket->write("HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\n"
                      "Connection: close\r\n\r\n");
        socket->disconnectFromHost();
        return;
    }
    this->beginSession(socket);
}

void LowLatencyHlsProxy::beginSession(QTcpSocket *socket)
{
    // One player at a time: a new connection (after a reconnect) starts
    // again at live
    this->endSession();
    this->client_ = socket;
    socket->write("HTTP/1.1 200 OK\r\n"
                  "Content-Type: video/mp2t\r\n"
                  "Cache-Control: no-cache\r\n"
                  "Connection: close\r\n\r\n");
    QObject::connect(socket, &QTcpSocket::disconnected, this, [this, socket] {
        if (socket == this->client_)
        {
            this->endSession();
        }
    });
    QObject::connect(socket, &QTcpSocket::bytesWritten, this, [this] {
        this->flush();
    });
    this->nextSequence_ = -1;
    this->lastMapUrl_.clear();
    this->lastWrittenEnd_ = {};
    this->playlistFailures_ = 0;
    this->poll();
    this->pollTimer_->start();
}

void LowLatencyHlsProxy::endSession()
{
    this->pollTimer_->stop();
    this->pollInFlight_ = false;
    // Clear everything first: aborting a download finishes it right away
    auto queue = std::move(this->queue_);
    this->queue_.clear();
    QPointer<QTcpSocket> client = this->client_;
    this->client_.clear();
    for (auto &part : queue)
    {
        if (part.reply)
        {
            part.reply->abort();
        }
    }
    if (client)
    {
        client->disconnectFromHost();
    }
}

// The list of parts

void LowLatencyHlsProxy::poll()
{
    if (!this->client_ || this->pollInFlight_)
    {
        return;
    }
    this->pollInFlight_ = true;
    QNetworkRequest request(this->upstream_);
    request.setRawHeader("User-Agent", USER_AGENT);
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute,
                         QNetworkRequest::AlwaysNetwork);
    request.setTransferTimeout(5'000);
    auto *reply = this->network_->get(request);
    const auto generation = this->generation_;
    QObject::connect(
        reply, &QNetworkReply::finished, this, [this, reply, generation] {
            reply->deleteLater();
            if (generation != this->generation_ || !this->client_)
            {
                return;
            }
            this->pollInFlight_ = false;
            const auto status =
                reply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                    .toInt();
            if (reply->error() != QNetworkReply::NoError || status >= 400)
            {
                // The stream ended or the address expired: let
                // the player reconnect
                if (++this->playlistFailures_ >= 6)
                {
                    this->endSession();
                }
                return;
            }
            this->playlistFailures_ = 0;
            this->updateClock(reply->rawHeader("Date"));
            this->handlePlaylist(reply->readAll());
        });
}

void LowLatencyHlsProxy::handlePlaylist(const QByteArray &playlist)
{
    struct Entry {
        qint64 sequence = 0;
        QUrl url;
        double duration = 2.0;
        QDateTime start;
        QString map;
        bool ad = false;
    };

    static const QRegularExpression attributePattern(
        uR"re(([A-Z0-9-]+)=("[^"]*"|[^,]*))re"_s);
    auto attributesOf = [](const QString &text) {
        QHash<QString, QString> attributes;
        auto it = attributePattern.globalMatch(text);
        while (it.hasNext())
        {
            const auto match = it.next();
            auto value = match.captured(2);
            if (value.startsWith(u'"'))
            {
                value = value.mid(1, value.size() - 2);
            }
            attributes.insert(match.captured(1), value);
        }
        return attributes;
    };

    std::vector<Entry> entries;
    QStringList prefetch;
    qint64 mediaSequence = 0;
    double duration = 2.0;
    QString title;
    QString map;
    QDateTime pendingTime;
    QDateTime lastStart;
    double lastDuration = 2.0;

    for (auto line : QString::fromUtf8(playlist).split(u'\n'))
    {
        line = line.trimmed();
        if (line.isEmpty())
        {
            continue;
        }
        if (line.startsWith(u"#EXT-X-TWITCH-PREFETCH:"_s) ||
            line.startsWith(u"#EXT-X-PREFETCH:"_s))
        {
            prefetch.append(line.mid(line.indexOf(u':') + 1).trimmed());
        }
        else if (line.startsWith(u"#EXT-X-MEDIA-SEQUENCE:"_s))
        {
            mediaSequence = line.mid(22).trimmed().toLongLong();
        }
        else if (line.startsWith(u"#EXT-X-MAP:"_s))
        {
            map =
                this->upstream_
                    .resolved(QUrl(attributesOf(line.mid(11)).value(u"URI"_s)))
                    .toString();
        }
        else if (line.startsWith(u"#EXT-X-DATERANGE:"_s))
        {
            // Twitch marks ad breaks like this
            const auto attributes = attributesOf(line.mid(17));
            if (attributes.value(u"CLASS"_s) == u"twitch-stitched-ad"_s ||
                attributes.value(u"ID"_s).startsWith(u"stitched-ad-"_s))
            {
                const auto start = QDateTime::fromString(
                    attributes.value(u"START-DATE"_s), Qt::ISODateWithMs);
                bool ok = false;
                auto length = attributes.value(u"DURATION"_s).toDouble(&ok);
                if (!ok || length <= 0)
                {
                    length =
                        attributes.value(u"PLANNED-DURATION"_s).toDouble(&ok);
                }
                if (!ok || length <= 0)
                {
                    length = 30;
                }
                this->noteAdBreak(
                    start, start.addMSecs(static_cast<qint64>(length * 1000)));
            }
        }
        else if (line.startsWith(u"#EXTINF:"_s))
        {
            bool ok = false;
            const auto info = line.mid(8);
            const auto value = info.section(u',', 0, 0).trimmed().toDouble(&ok);
            if (ok && value > 0)
            {
                duration = value;
            }
            title = info.section(u',', 1);
        }
        else if (line.startsWith(u"#EXT-X-PROGRAM-DATE-TIME:"_s))
        {
            pendingTime = QDateTime::fromString(line.mid(25).trimmed(),
                                                Qt::ISODateWithMs);
        }
        else if (!line.startsWith(u'#'))
        {
            Entry entry;
            entry.sequence =
                mediaSequence + static_cast<qint64>(entries.size());
            entry.url = this->upstream_.resolved(QUrl(line));
            entry.duration = duration;
            entry.map = map;
            if (pendingTime.isValid())
            {
                lastStart = pendingTime;
            }
            else if (lastStart.isValid())
            {
                lastStart = lastStart.addMSecs(
                    static_cast<qint64>(lastDuration * 1000));
            }
            entry.start = lastStart;
            lastDuration = duration;
            // Twitch's ad parts are titled "Amazon..."
            entry.ad = title.contains(u"Amazon"_s);
            if (entry.ad && entry.start.isValid())
            {
                this->noteAdBreak(entry.start,
                                  entry.start.addMSecs(static_cast<qint64>(
                                      entry.duration * 1000)));
            }
            pendingTime = {};
            title.clear();
            entries.push_back(std::move(entry));
        }
    }
    if (entries.empty())
    {
        return;
    }
    // Parts inside a marked ad break are ads too
    for (auto &entry : entries)
    {
        if (!entry.ad && entry.start.isValid())
        {
            for (const auto &ad : this->adBreaks_)
            {
                if (ad.start <= entry.start && entry.start < ad.end)
                {
                    entry.ad = true;
                    break;
                }
            }
        }
    }

    const bool endsInAd = entries.back().ad;
    this->hasPrefetch_ = !prefetch.isEmpty() && !endsInAd;
    const auto realCount = entries.size();
    if (this->prefetch_ && this->hasPrefetch_)
    {
        // Parts still being made: listed now, downloaded as they're made
        auto start = entries.back().start.isValid()
                         ? entries.back().start.addMSecs(static_cast<qint64>(
                               entries.back().duration * 1000))
                         : QDateTime();
        for (const auto &uri : prefetch)
        {
            Entry entry;
            entry.sequence =
                mediaSequence + static_cast<qint64>(entries.size());
            entry.url = this->upstream_.resolved(QUrl(uri));
            entry.duration = lastDuration;
            entry.start = start;
            entry.map = map;
            if (start.isValid())
            {
                start =
                    start.addMSecs(static_cast<qint64>(lastDuration * 1000));
            }
            entries.push_back(std::move(entry));
        }
    }

    if (this->nextSequence_ < 0)
    {
        // Start at the last finished part: it downloads straight away and
        // gives the player a small cushion
        this->nextSequence_ = entries[realCount - 1].sequence;
    }
    else if (this->nextSequence_ < entries.front().sequence)
    {
        // Fell behind the list (a long hiccup): carry on from what's there
        this->nextSequence_ = entries.front().sequence;
    }
    else if (this->nextSequence_ > entries.back().sequence + 30)
    {
        // The numbering started over (the stream restarted)
        this->nextSequence_ = entries[realCount - 1].sequence;
    }

    for (const auto &entry : entries)
    {
        if (entry.sequence < this->nextSequence_)
        {
            continue;
        }
        this->nextSequence_ = entry.sequence + 1;
        if (entry.ad && this->skipAds_)
        {
            continue;
        }
        if (!entry.map.isEmpty() && entry.map != this->lastMapUrl_)
        {
            // Streams in newer formats start with a setup part
            Part init;
            init.init = true;
            init.url = QUrl(entry.map);
            this->queue_.push_back(std::move(init));
            this->lastMapUrl_ = entry.map;
        }
        Part part;
        part.sequence = entry.sequence;
        part.url = entry.url;
        part.duration = entry.duration;
        part.start = entry.start;
        this->queue_.push_back(std::move(part));
    }
    this->startDownloads();
}

// Downloading and handing over

void LowLatencyHlsProxy::startDownloads()
{
    size_t active = 0;
    for (auto &part : this->queue_)
    {
        if (active >= PARALLEL_DOWNLOADS)
        {
            break;
        }
        if (part.done)
        {
            continue;
        }
        ++active;
        if (part.reply)
        {
            continue;
        }
        QNetworkRequest request(part.url);
        request.setRawHeader("User-Agent", USER_AGENT);
        request.setAttribute(QNetworkRequest::CacheLoadControlAttribute,
                             QNetworkRequest::AlwaysNetwork);
        // Parts still being made take as long as they take to be made
        request.setTransferTimeout(20'000);
        auto *reply = this->network_->get(request);
        part.reply = reply;
        const auto generation = this->generation_;
        QObject::connect(reply, &QNetworkReply::readyRead, this,
                         [this, reply, generation] {
                             if (generation != this->generation_)
                             {
                                 return;
                             }
                             for (auto &p : this->queue_)
                             {
                                 if (p.reply == reply)
                                 {
                                     p.data += reply->readAll();
                                     break;
                                 }
                             }
                             this->flush();
                         });
        QObject::connect(
            reply, &QNetworkReply::finished, this, [this, reply, generation] {
                reply->deleteLater();
                if (generation != this->generation_)
                {
                    return;
                }
                for (auto &p : this->queue_)
                {
                    if (p.reply == reply)
                    {
                        p.data += reply->readAll();
                        p.done = true;
                        const auto status =
                            reply
                                ->attribute(
                                    QNetworkRequest::HttpStatusCodeAttribute)
                                .toInt();
                        p.failed = reply->error() != QNetworkReply::NoError ||
                                   status >= 400;
                        if (p.failed && p.written == 0)
                        {
                            // Skip a part that couldn't be downloaded
                            p.data.clear();
                        }
                        break;
                    }
                }
                this->flush();
                this->startDownloads();
            });
    }
}

void LowLatencyHlsProxy::flush()
{
    if (!this->client_)
    {
        return;
    }
    if (this->client_->bytesToWrite() > MAX_UNREAD_BYTES)
    {
        // The player hasn't been reading for a long time
        this->endSession();
        return;
    }
    bool popped = false;
    while (!this->queue_.empty())
    {
        auto &head = this->queue_.front();
        if (head.written < head.data.size())
        {
            this->client_->write(head.data.constData() + head.written,
                                 head.data.size() - head.written);
            head.written = head.data.size();
        }
        if (!head.done)
        {
            break;
        }
        if (!head.init && head.start.isValid() && !head.failed)
        {
            this->lastWrittenEnd_ =
                head.start.addMSecs(static_cast<qint64>(head.duration * 1000));
        }
        this->queue_.pop_front();
        popped = true;
    }
    if (popped)
    {
        this->startDownloads();
    }
}

// Ads and clocks

void LowLatencyHlsProxy::noteAdBreak(const QDateTime &start,
                                     const QDateTime &end)
{
    if (!start.isValid() || !end.isValid() || end <= start)
    {
        return;
    }
    for (auto &ad : this->adBreaks_)
    {
        // The same break again, or parts of it seen one at a time
        if (start <= ad.end.addSecs(1) && ad.start <= end.addSecs(1))
        {
            ad.start = std::min(ad.start, start);
            ad.end = std::max(ad.end, end);
            return;
        }
    }
    this->adBreaks_.push_back({start, end});
    // Forget breaks from more than ten minutes ago
    const auto cutoff = this->serverNow().addSecs(-600);
    std::erase_if(this->adBreaks_, [&](const AdBreak &ad) {
        return ad.end < cutoff;
    });
}

void LowLatencyHlsProxy::updateClock(const QByteArray &dateHeader)
{
    if (dateHeader.isEmpty())
    {
        return;
    }
    const auto server =
        QDateTime::fromString(QString::fromLatin1(dateHeader), Qt::RFC2822Date);
    if (!server.isValid())
    {
        return;
    }
    // The header only has whole seconds, so it's only used when this PC's
    // clock is clearly off
    const double offset =
        (double(QDateTime::currentDateTimeUtc().msecsTo(server)) + 500.0) /
        1000.0;
    this->clockOffset_ = std::abs(offset) < 1.5 ? 0.0 : offset;
}

}  // namespace chatterino
