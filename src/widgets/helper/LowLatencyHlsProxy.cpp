#include "widgets/helper/LowLatencyHlsProxy.hpp"

#include <QHash>
#include <QHostAddress>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTcpServer>
#include <QTcpSocket>

#include <algorithm>
#include <cmath>

namespace chatterino {

using namespace Qt::Literals::StringLiterals;

namespace {

constexpr const char *PENDING_REQUEST = "chillerinoPendingRequest";
constexpr const char *BUSY = "chillerinoBusy";

QByteArray httpResponse(int status, const QByteArray &reason,
                        const QByteArray &contentType, const QByteArray &body)
{
    QByteArray out;
    out += "HTTP/1.1 " + QByteArray::number(status) + ' ' + reason + "\r\n";
    out += "Content-Type: " + contentType + "\r\n";
    out += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
    out += "Cache-Control: no-cache\r\n";
    out += "Connection: keep-alive\r\n\r\n";
    out += body;
    return out;
}

}  // namespace

LowLatencyHlsProxy::LowLatencyHlsProxy(QObject *parent)
    : QObject(parent)
    , server_(new QTcpServer(this))
    , network_(new QNetworkAccessManager(this))
{
    QObject::connect(this->server_, &QTcpServer::newConnection, this, [this] {
        this->onNewConnection();
    });
}

LowLatencyHlsProxy::~LowLatencyHlsProxy() = default;

QString LowLatencyHlsProxy::start(const QUrl &upstream, bool prefetch,
                                  bool skipAds)
{
    if (!this->server_->isListening() &&
        !this->server_->listen(QHostAddress::LocalHost, 0))
    {
        return {};
    }
    this->upstream_ = upstream;
    this->prefetch_ = prefetch;
    this->skipAds_ = skipAds;
    this->edge_ = {};
    this->hasPrefetch_ = false;
    this->adBreaks_.clear();
    this->sequenceMap_.clear();
    this->nextSequence_ = -1;
    ++this->generation_;
    // A new address for each stream, so a late request for the old one
    // can't mix them up
    this->path_ =
        "/live/" + QByteArray::number(this->generation_) + '-' +
        QByteArray::number(QRandomGenerator::global()->bounded(1'000'000)) +
        ".m3u8";
    return u"http://127.0.0.1:%1"_s.arg(this->server_->serverPort()) +
           QString::fromLatin1(this->path_);
}

void LowLatencyHlsProxy::stop()
{
    ++this->generation_;
    this->path_.clear();
    this->edge_ = {};
    this->hasPrefetch_ = false;
}

QDateTime LowLatencyHlsProxy::serverNow() const
{
    return QDateTime::currentDateTimeUtc().addMSecs(
        static_cast<qint64>(this->clockOffset_ * 1000));
}

std::optional<double> LowLatencyHlsProxy::liveEdgeAge() const
{
    if (!this->edge_.isValid())
    {
        return std::nullopt;
    }
    return std::max(0.0,
                    double(this->edge_.msecsTo(this->serverNow())) / 1000.0);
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

bool LowLatencyHlsProxy::hasPrefetch() const
{
    return this->hasPrefetch_;
}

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
    // One request at a time per connection; the player waits for each answer
    if (socket->property(BUSY).toBool())
    {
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
    const auto head = pending.left(end);
    socket->setProperty(PENDING_REQUEST, pending.mid(end + 4));

    const auto requestLine = head.left(head.indexOf("\r\n"));
    const auto parts = requestLine.split(' ');
    if (parts.size() < 2 || (parts[0] != "GET" && parts[0] != "HEAD"))
    {
        socket->write(httpResponse(405, "Method Not Allowed", "text/plain",
                                   "Only GET is supported"));
        return;
    }
    this->respond(socket, parts[1]);
}

void LowLatencyHlsProxy::respond(QTcpSocket *socket, const QByteArray &path)
{
    if (this->path_.isEmpty() || path != this->path_)
    {
        socket->write(
            httpResponse(404, "Not Found", "text/plain", "Unknown stream"));
        return;
    }

    socket->setProperty(BUSY, true);
    QNetworkRequest request(this->upstream_);
    request.setRawHeader("User-Agent",
                         "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                         "AppleWebKit/537.36 (KHTML, like Gecko) "
                         "Chrome/126.0.0.0 Safari/537.36");
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute,
                         QNetworkRequest::AlwaysNetwork);
    request.setTransferTimeout(10'000);
    auto *reply = this->network_->get(request);
    const auto generation = this->generation_;
    QPointer<QTcpSocket> target = socket;
    QObject::connect(
        reply, &QNetworkReply::finished, this,
        [this, reply, target, generation] {
            reply->deleteLater();
            if (!target)
            {
                return;
            }
            target->setProperty(BUSY, false);
            if (generation != this->generation_)
            {
                target->write(httpResponse(404, "Not Found", "text/plain",
                                           "Stream changed"));
                return;
            }
            const auto status =
                reply->attribute(QNetworkRequest::HttpStatusCodeAttribute)
                    .toInt();
            if (reply->error() != QNetworkReply::NoError || status >= 400)
            {
                // Pass the failure on so the player reconnects
                const int code = status >= 400 ? status : 502;
                target->write(httpResponse(code, "Upstream Error", "text/plain",
                                           reply->errorString().toUtf8()));
                return;
            }
            this->updateClock(reply->rawHeader("Date"));
            target->write(httpResponse(200, "OK",
                                       "application/vnd.apple.mpegurl",
                                       this->rewrite(reply->readAll())));
            // A request that arrived meanwhile
            if (!target->property(PENDING_REQUEST).toByteArray().isEmpty() ||
                target->bytesAvailable() > 0)
            {
                this->onReadyRead(target);
            }
        });
}

QByteArray LowLatencyHlsProxy::rewrite(const QByteArray &playlist)
{
    struct Segment {
        QStringList tags;
        QString uri;
        double duration = 2.0;
        QString title;
        QDateTime start;
        bool ad = false;
    };

    static const QRegularExpression attributePattern(
        uR"re(([A-Z0-9-]+)=("[^"]*"|[^,]*))re"_s);

    QStringList header;
    QStringList pendingTags;
    std::vector<Segment> segments;
    QStringList prefetch;
    qint64 mediaSequence = 0;
    double duration = 2.0;
    QString title;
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
            continue;
        }
        if (line.startsWith(u"#EXT-X-MEDIA-SEQUENCE:"_s))
        {
            mediaSequence = line.mid(22).trimmed().toLongLong();
            continue;
        }
        if (line.startsWith(u"#EXTM3U"_s) ||
            line.startsWith(u"#EXT-X-VERSION"_s) ||
            line.startsWith(u"#EXT-X-TARGETDURATION"_s) ||
            line.startsWith(u"#EXT-X-PLAYLIST-TYPE"_s) ||
            line.startsWith(u"#EXT-X-INDEPENDENT-SEGMENTS"_s) ||
            line.startsWith(u"#EXT-X-SERVER-CONTROL"_s) ||
            line.startsWith(u"#EXT-X-TWITCH-"_s))
        {
            header.append(line);
            continue;
        }
        if (line.startsWith(u"#EXT-X-DATERANGE:"_s))
        {
            // Twitch marks ad breaks like this
            QHash<QString, QString> attributes;
            auto it = attributePattern.globalMatch(line.mid(17));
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
            pendingTags.append(line);
            continue;
        }
        if (line.startsWith(u"#EXTINF:"_s))
        {
            bool ok = false;
            const auto info = line.mid(8);
            const auto value = info.section(u',', 0, 0).trimmed().toDouble(&ok);
            if (ok && value > 0)
            {
                duration = value;
            }
            title = info.section(u',', 1);
            pendingTags.append(line);
            continue;
        }
        if (line.startsWith(u"#EXT-X-PROGRAM-DATE-TIME:"_s))
        {
            pendingTime = QDateTime::fromString(line.mid(25).trimmed(),
                                                Qt::ISODateWithMs);
            pendingTags.append(line);
            continue;
        }
        if (line.startsWith(u'#'))
        {
            pendingTags.append(line);
            continue;
        }

        // A part of the video. Its address is made absolute, because the
        // player now sees the playlist at a local address.
        Segment segment;
        segment.tags = std::move(pendingTags);
        pendingTags = {};
        segment.uri = this->upstream_.resolved(QUrl(line)).toString();
        segment.duration = duration;
        segment.title = title;
        if (pendingTime.isValid())
        {
            lastStart = pendingTime;
        }
        else if (lastStart.isValid())
        {
            lastStart =
                lastStart.addMSecs(static_cast<qint64>(lastDuration * 1000));
        }
        segment.start = lastStart;
        lastDuration = duration;
        pendingTime = {};
        title.clear();
        segments.push_back(std::move(segment));
    }

    // Which parts are ads: Twitch's ad parts are titled "Amazon...", and the
    // ad break markers cover their times
    for (auto &segment : segments)
    {
        segment.ad = segment.title.contains(u"Amazon"_s);
        if (segment.ad && segment.start.isValid())
        {
            this->noteAdBreak(segment.start,
                              segment.start.addMSecs(static_cast<qint64>(
                                  segment.duration * 1000)));
        }
    }
    for (auto &segment : segments)
    {
        if (!segment.ad && segment.start.isValid())
        {
            for (const auto &ad : this->adBreaks_)
            {
                if (ad.start <= segment.start && segment.start < ad.end)
                {
                    segment.ad = true;
                    break;
                }
            }
        }
    }

    const bool endsInAd = !segments.empty() && segments.back().ad;
    this->hasPrefetch_ = !prefetch.isEmpty() && !endsInAd;
    const bool usePrefetch = this->prefetch_ && this->hasPrefetch_;
    const double prefetchDuration = lastDuration;

    QStringList out;
    double ahead = 0;
    if (!this->skipAds_)
    {
        out += header;
        out.append(u"#EXT-X-MEDIA-SEQUENCE:%1"_s.arg(mediaSequence));
        for (const auto &segment : segments)
        {
            out += segment.tags;
            out.append(segment.uri);
        }
        if (usePrefetch)
        {
            for (const auto &uri : prefetch)
            {
                out.append(
                    u"#EXTINF:%1,live"_s.arg(prefetchDuration, 0, 'f', 3));
                out.append(this->upstream_.resolved(QUrl(uri)).toString());
                ahead += prefetchDuration;
            }
        }
    }
    else
    {
        // Leave the ad parts out. The player keeps track of parts by number,
        // so the parts it gets are renumbered without gaps.
        if (this->nextSequence_ < 0)
        {
            this->nextSequence_ = mediaSequence;
        }
        auto numberFor = [this](qint64 upstream) {
            auto it = this->sequenceMap_.find(upstream);
            if (it != this->sequenceMap_.end())
            {
                return it->second;
            }
            const auto number = this->nextSequence_++;
            this->sequenceMap_.emplace(upstream, number);
            return number;
        };

        QStringList body;
        std::optional<qint64> first;
        bool skippedBefore = false;
        for (size_t i = 0; i < segments.size(); ++i)
        {
            const auto upstream = mediaSequence + static_cast<qint64>(i);
            const auto &segment = segments[i];
            const bool known = this->sequenceMap_.contains(upstream);
            if (segment.ad && !known)
            {
                skippedBefore = true;
                continue;
            }
            const auto number = numberFor(upstream);
            if (!first)
            {
                first = number;
            }
            if (skippedBefore &&
                !segment.tags.contains(u"#EXT-X-DISCONTINUITY"_s))
            {
                // The video jumps where the ads were
                body.append(u"#EXT-X-DISCONTINUITY"_s);
            }
            skippedBefore = false;
            for (const auto &tag : segment.tags)
            {
                if (!tag.startsWith(u"#EXT-X-DATERANGE"_s))
                {
                    body.append(tag);
                }
            }
            body.append(segment.uri);
        }
        if (usePrefetch && !skippedBefore)
        {
            const auto base =
                mediaSequence + static_cast<qint64>(segments.size());
            for (qsizetype j = 0; j < prefetch.size(); ++j)
            {
                const auto number = numberFor(base + j);
                if (!first)
                {
                    first = number;
                }
                body.append(
                    u"#EXTINF:%1,live"_s.arg(prefetchDuration, 0, 'f', 3));
                body.append(
                    this->upstream_.resolved(QUrl(prefetch[j])).toString());
                ahead += prefetchDuration;
            }
        }
        // Forget numbers that have scrolled out of the playlist
        std::erase_if(this->sequenceMap_, [&](const auto &entry) {
            return entry.first < mediaSequence - 50;
        });

        out += header;
        out.append(u"#EXT-X-MEDIA-SEQUENCE:%1"_s.arg(
            first.value_or(this->nextSequence_)));
        out += body;
    }

    if (lastStart.isValid())
    {
        // The newest video is at the end of the last part. Prefetch parts
        // are made live, so while one is being made, video is current.
        this->edge_ = lastStart.addMSecs(
            static_cast<qint64>((lastDuration + ahead) * 1000));
    }
    else
    {
        this->edge_ = {};
    }
    return out.join(u'\n').toUtf8() + '\n';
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
