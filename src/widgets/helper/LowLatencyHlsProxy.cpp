#include "widgets/helper/LowLatencyHlsProxy.hpp"

#include <QHostAddress>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QPointer>
#include <QRandomGenerator>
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

QString LowLatencyHlsProxy::start(const QUrl &upstream, bool prefetch)
{
    if (!this->server_->isListening() &&
        !this->server_->listen(QHostAddress::LocalHost, 0))
    {
        return {};
    }
    this->upstream_ = upstream;
    this->prefetch_ = prefetch;
    this->edge_ = {};
    this->hasPrefetch_ = false;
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

std::optional<double> LowLatencyHlsProxy::liveEdgeAge() const
{
    if (!this->edge_.isValid())
    {
        return std::nullopt;
    }
    const auto now = QDateTime::currentDateTimeUtc().addMSecs(
        static_cast<qint64>(this->clockOffset_ * 1000));
    return std::max(0.0, double(this->edge_.msecsTo(now)) / 1000.0);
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
    const auto lines = QString::fromUtf8(playlist).split(u'\n');
    QStringList out;
    QStringList prefetch;
    double duration = 2.0;
    double lastDuration = 2.0;
    QDateTime pendingTime;
    QDateTime lastStart;
    bool sawSegment = false;

    for (auto line : lines)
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
        if (line.startsWith(u"#EXTINF:"_s))
        {
            bool ok = false;
            const auto value =
                line.mid(8).section(u',', 0, 0).trimmed().toDouble(&ok);
            if (ok && value > 0)
            {
                duration = value;
            }
        }
        else if (line.startsWith(u"#EXT-X-PROGRAM-DATE-TIME:"_s))
        {
            pendingTime = QDateTime::fromString(line.mid(25).trimmed(),
                                                Qt::ISODateWithMs);
        }
        else if (!line.startsWith(u'#'))
        {
            // A part of the video: make its address absolute, because the
            // player now sees the playlist at a local address
            line = this->upstream_.resolved(QUrl(line)).toString();
            if (pendingTime.isValid())
            {
                lastStart = pendingTime;
            }
            else if (lastStart.isValid())
            {
                lastStart = lastStart.addMSecs(
                    static_cast<qint64>(lastDuration * 1000));
            }
            pendingTime = {};
            lastDuration = duration;
            sawSegment = true;
        }
        out.append(line);
    }

    this->hasPrefetch_ = !prefetch.isEmpty();
    double ahead = 0;
    if (this->prefetch_ && sawSegment)
    {
        // Insert before an end marker, if there is one
        const auto endIndex = out.indexOf(u"#EXT-X-ENDLIST"_s);
        auto insertAt = endIndex >= 0 ? endIndex : out.size();
        for (const auto &uri : prefetch)
        {
            out.insert(insertAt++,
                       u"#EXTINF:%1,"_s.arg(lastDuration, 0, 'f', 3));
            out.insert(insertAt++,
                       this->upstream_.resolved(QUrl(uri)).toString());
            ahead += lastDuration;
        }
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
