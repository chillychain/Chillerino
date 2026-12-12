#include "providers/x/XChannel.hpp"

#include "Application.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "controllers/highlights/HighlightController.hpp"
#include "controllers/highlights/HighlightResult.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageElement.hpp"
#include "providers/twitch/TwitchBadge.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "singletons/Settings.hpp"
#include "util/Helpers.hpp"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QUrl>

#include <algorithm>
#include <functional>
#include <vector>

using namespace Qt::Literals::StringLiterals;

namespace {

using namespace chatterino;

/// The public token X's own web page sends when you're logged out. It isn't
/// a secret, and X rarely changes it
const char *const WEB_BEARER =
    "Bearer AAAAAAAAAAAAAAAAAAAAANRILgAAAAAAnNwIzUejRCOuH5E6I8xnZz4puTs%"
    "3D1Zv7ttfk8LF81IUq16cHjhLTvJu4FA33AGWWjCpTnA";
const char *const USER_AGENT =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, "
    "like Gecko) Chrome/146.0.0.0 Safari/537.36";

/// Messages kept to tell the socket's and the history poll's copies apart
constexpr size_t SEEN_LIMIT = 5000;
/// Chat lines shown from before the split was opened
constexpr int BACKLOG_LIMIT = 100;
constexpr int POLL_INTERVAL_MS = 3000;
constexpr int REFRESH_INTERVAL_MS = 60000;

QHash<QString, std::weak_ptr<XChannel>> &broadcasts()
{
    static QHash<QString, std::weak_ptr<XChannel>> instance;
    return instance;
}

WebSocketPool &sockets()
{
    // Left alive on purpose: closing the app shouldn't wait on X
    static auto *pool = new WebSocketPool(u"x"_s);
    return *pool;
}

QObject *appObject()
{
    return QCoreApplication::instance();
}

/// X's API, logged out
NetworkRequest xRequest(const QUrl &url,
                        NetworkRequestType type = NetworkRequestType::Get)
{
    return NetworkRequest(url, type)
        .manualCookies()
        .caller(appObject())
        .timeout(15000)
        .header("User-Agent", USER_AGENT)
        .header("Origin", "https://x.com")
        .header("Referer", "https://x.com/");
}

/// X's Periscope chat servers
NetworkRequest chatRequest(const QUrl &url)
{
    return xRequest(url, NetworkRequestType::Post)
        .header("x-periscope-user-agent", "Twitter/m5")
        .header("x-attempt", "1")
        .header("x-idempotence",
                QByteArray::number(QDateTime::currentMSecsSinceEpoch()));
}

struct GuestToken {
    QString token;
    QDateTime fetchedAt;
};

GuestToken &guestToken()
{
    static GuestToken token;
    return token;
}

/// Gets a guest token (they last about three hours) and runs `done` with it,
/// or with an empty string and the reason on failure
void withGuestToken(bool forceNew,
                    std::function<void(QString token, QString error)> done)
{
    auto &cached = guestToken();
    if (!forceNew && !cached.token.isEmpty() &&
        cached.fetchedAt.secsTo(QDateTime::currentDateTimeUtc()) < 2 * 3600)
    {
        done(cached.token, {});
        return;
    }
    xRequest(QUrl(u"https://api.x.com/1.1/guest/activate.json"_s),
             NetworkRequestType::Post)
        .header("Authorization", WEB_BEARER)
        .onSuccess([done](const NetworkResult &result) {
            const auto token = result.parseJson()["guest_token"_L1].toString();
            if (token.isEmpty())
            {
                done({}, u"X didn't give a guest token"_s);
                return;
            }
            guestToken() = {token, QDateTime::currentDateTimeUtc()};
            done(token, {});
        })
        .onError([done](const NetworkResult &result) {
            done({}, result.formatError());
        })
        .execute();
}

/// One of X's chat server messages: the payload is JSON whose "body" is
/// more JSON as a string
QJsonObject parseJsonString(const QString &text)
{
    return QJsonDocument::fromJson(text.toUtf8()).object();
}

}  // namespace

namespace chatterino {

class XChatListener : public WebSocketListener
{
public:
    XChatListener(std::weak_ptr<XChannel> channel, quint64 generation)
        : channel_(std::move(channel))
        , generation_(generation)
    {
    }

    void onOpen() override
    {
        this->post([](auto &channel, auto generation) {
            channel.socketOpened(generation);
        });
    }

    void onTextMessage(QByteArray data) override
    {
        this->post([data = std::move(data)](auto &channel, auto generation) {
            channel.receiveText(generation, data);
        });
    }

    void onBinaryMessage(QByteArray data) override
    {
        this->onTextMessage(std::move(data));
    }

    void onClose(std::unique_ptr<WebSocketListener>) override
    {
        this->post([](auto &channel, auto generation) {
            channel.socketClosed(generation);
        });
    }

private:
    void post(auto action)
    {
        QMetaObject::invokeMethod(
            appObject(),
            [weak = this->channel_, generation = this->generation_,
             action = std::move(action)]() mutable {
                if (auto channel = weak.lock())
                {
                    action(*channel, generation);
                }
            },
            Qt::QueuedConnection);
    }

    std::weak_ptr<XChannel> channel_;
    quint64 generation_;
};

QString XChannel::normalizeBroadcast(const QString &source)
{
    const auto text = source.trimmed();
    static const QRegularExpression link(
        QStringLiteral("(?:x|twitter)\\.com/i/broadcasts/([A-Za-z0-9]+)"),
        QRegularExpression::CaseInsensitiveOption);
    if (auto match = link.match(text); match.hasMatch())
    {
        return match.captured(1);
    }
    static const QRegularExpression bare(u"^[A-Za-z0-9]{10,20}$"_s);
    if (bare.match(text).hasMatch())
    {
        return text;
    }
    return {};
}

ChannelPtr XChannel::getOrCreate(const QString &source)
{
    auto id = normalizeBroadcast(source);
    if (id.isEmpty())
    {
        id = source.trimmed();
    }
    if (auto existing = broadcasts().value(id).lock())
    {
        return existing;
    }
    auto channel = std::make_shared<XChannel>(id);
    broadcasts().insert(id, channel);
    channel->start();
    return channel;
}

XChannel::XChannel(const QString &broadcastID)
    : Channel(broadcastID, Type::X)
    , displayName_(u"X "_s + broadcastID)
{
    this->pollTimer_.setInterval(POLL_INTERVAL_MS);
    QObject::connect(&this->pollTimer_, &QTimer::timeout, [this] {
        this->fetchHistory(false);
    });
    this->refreshTimer_.setInterval(REFRESH_INTERVAL_MS);
    QObject::connect(&this->refreshTimer_, &QTimer::timeout, [this] {
        this->refreshBroadcast();
    });
    this->retryTimer_.setSingleShot(true);
    QObject::connect(&this->retryTimer_, &QTimer::timeout, [this] {
        this->bootstrap();
    });
}

XChannel::~XChannel()
{
    this->socket_.close();
    broadcasts().remove(this->getName());
}

std::weak_ptr<XChannel> XChannel::weakSelf() const
{
    return std::static_pointer_cast<XChannel>(
        std::const_pointer_cast<Channel>(this->shared_from_this()));
}

const QString &XChannel::getDisplayName() const
{
    return this->displayName_;
}

const QString &XChannel::getLocalizedName() const
{
    return this->displayName_;
}

bool XChannel::isLive() const
{
    return this->live_;
}

bool XChannel::isWritable() const
{
    return false;
}

bool XChannel::canSendMessage() const
{
    return false;
}

void XChannel::sendMessage(const QString & /*message*/)
{
    this->notice(u"Sending messages to X chat isn't supported yet. Chat "
                 u"here is read only."_s);
}

bool XChannel::canReconnect() const
{
    return true;
}

void XChannel::reconnect()
{
    this->retries_ = 0;
    this->reportedFailure_ = false;
    this->ended_ = false;
    this->notice(u"Reconnecting..."_s);
    this->bootstrap();
}

const XChannel::StreamInfo &XChannel::streamInfo() const
{
    return this->streamInfo_;
}

void XChannel::notice(const QString &text)
{
    this->addSystemMessage(u"X: "_s + text);
}

void XChannel::start()
{
    if (normalizeBroadcast(this->getName()).isEmpty())
    {
        this->notice(u"That doesn't look like an X broadcast. Use a link "
                     u"like x.com/i/broadcasts/1ABCdefGHIjkl."_s);
        return;
    }
    this->notice(u"Joining the broadcast. Chat on X is read through X's web "
                 u"player, which X may change without warning."_s);
    this->bootstrap();
}

void XChannel::scheduleRetry(const QString &reason)
{
    this->pollTimer_.stop();
    if (!this->reportedFailure_)
    {
        this->reportedFailure_ = true;
        this->notice(u"Couldn't connect to the chat: "_s + reason +
                     u". Trying again..."_s);
    }
    // 5, 10, 20... seconds, at most 2 minutes
    const int delay = std::min(5000 << std::min(this->retries_, 5), 120000);
    this->retries_++;
    this->retryTimer_.start(delay);
}

void XChannel::bootstrap()
{
    const auto generation = ++this->generation_;
    this->socket_.close();
    this->socketOpen_ = false;
    auto weak = this->weakSelf();
    const auto id = this->getName();

    // A guest token, then the broadcast's details
    auto withToken = [weak, id, generation](bool retried, auto &&self,
                                            QString token,
                                            QString error) -> void {
        auto channel = weak.lock();
        if (!channel || channel->generation_ != generation)
        {
            return;
        }
        if (token.isEmpty())
        {
            channel->scheduleRetry(error);
            return;
        }
        xRequest(
            QUrl(u"https://api.x.com/1.1/broadcasts/show.json?ids="_s + id))
            .header("Authorization", WEB_BEARER)
            .header("x-guest-token", token)
            .onSuccess([weak, id, generation, token, retried,
                        self](const NetworkResult &result) {
                auto channel = weak.lock();
                if (!channel || channel->generation_ != generation)
                {
                    return;
                }
                const auto broadcast = result.parseJson()["broadcasts"_L1]
                                           .toObject()[id]
                                           .toObject();
                if (broadcast.isEmpty())
                {
                    // An old guest token gives an empty answer; a fresh one
                    // tells whether the broadcast really doesn't exist
                    if (!retried)
                    {
                        withGuestToken(true, [self](QString t, QString e) {
                            self(true, self, std::move(t), std::move(e));
                        });
                        return;
                    }
                    channel->notice(
                        u"X has no broadcast with that ID. Check the link."_s);
                    return;
                }
                channel->applyBroadcast(broadcast);
                if (channel->ended_)
                {
                    channel->notice(u"This broadcast has ended, so there's "
                                    u"no live chat."_s);
                    return;
                }

                // The chat token
                xRequest(
                    QUrl(u"https://api.x.com/1.1/live_video_stream/status/"_s +
                         channel->mediaKey_ +
                         u"?client=web&use_syndication_guest_id=false&"
                         u"cookie_set_host=x.com"_s))
                    .header("Authorization", WEB_BEARER)
                    .header("x-guest-token", token)
                    .onSuccess([weak, generation](const NetworkResult &status) {
                        auto channel = weak.lock();
                        if (!channel || channel->generation_ != generation)
                        {
                            return;
                        }
                        const auto chatToken =
                            status.parseJson()["chatToken"_L1].toString();
                        if (chatToken.isEmpty())
                        {
                            channel->scheduleRetry(
                                u"X didn't give a chat token"_s);
                            return;
                        }

                        // The chat server and its access token
                        chatRequest(QUrl(u"https://proxsee-cf.pscp.tv/api/v2/"
                                         u"accessChatPublic"_s))
                            .json(QJsonObject{{"chat_token"_L1, chatToken}})
                            .onSuccess([weak, generation](
                                           const NetworkResult &access) {
                                auto channel = weak.lock();
                                if (!channel ||
                                    channel->generation_ != generation)
                                {
                                    return;
                                }
                                const auto json = access.parseJson();
                                auto endpoint = json["endpoint"_L1].toString();
                                auto token = json["access_token"_L1].toString();
                                if (endpoint.isEmpty())
                                {
                                    endpoint =
                                        json["replay_endpoint"_L1].toString();
                                    token = json["replay_access_token"_L1]
                                                .toString();
                                }
                                if (endpoint.isEmpty() || token.isEmpty())
                                {
                                    channel->scheduleRetry(
                                        u"X's chat server didn't answer "
                                        u"with a chat room"_s);
                                    return;
                                }
                                while (endpoint.endsWith(u'/'))
                                {
                                    endpoint.chop(1);
                                }
                                channel->chatEndpoint_ = endpoint;
                                channel->chatAccessToken_ = token;
                                channel->connectChat();
                            })
                            .onError([weak,
                                      generation](const NetworkResult &result) {
                                auto channel = weak.lock();
                                if (channel &&
                                    channel->generation_ == generation)
                                {
                                    channel->scheduleRetry(
                                        result.formatError());
                                }
                            })
                            .execute();
                    })
                    .onError([weak, generation](const NetworkResult &result) {
                        auto channel = weak.lock();
                        if (channel && channel->generation_ == generation)
                        {
                            channel->scheduleRetry(result.formatError());
                        }
                    })
                    .execute();
            })
            .onError([weak, generation](const NetworkResult &result) {
                auto channel = weak.lock();
                if (channel && channel->generation_ == generation)
                {
                    channel->scheduleRetry(result.formatError());
                }
            })
            .execute();
    };
    withGuestToken(false, [withToken](QString token, QString error) {
        withToken(false, withToken, std::move(token), std::move(error));
    });
}

void XChannel::applyBroadcast(const QJsonObject &broadcast)
{
    auto &info = this->streamInfo_;
    info.title = broadcast["status"_L1].toString();
    info.hostHandle = broadcast["twitter_username"_L1].toString();
    if (info.hostHandle.isEmpty())
    {
        info.hostHandle = broadcast["username"_L1].toString();
    }
    info.hostName = broadcast["user_display_name"_L1].toString();
    info.state = broadcast["state"_L1].toString();
    info.thumbnailUrl = broadcast["image_url"_L1].toString();
    // Numbers come as strings
    bool ok = false;
    const auto watching =
        broadcast["total_watching"_L1].toVariant().toLongLong(&ok);
    info.viewers = ok ? watching : -1;
    const auto startMs = broadcast["start_ms"_L1].toVariant().toLongLong(&ok);
    if (ok && startMs > 0)
    {
        info.startedAt = QDateTime::fromMSecsSinceEpoch(startMs);
    }
    this->mediaKey_ = broadcast["media_key"_L1].toString();

    const bool wasLive = this->live_;
    this->live_ = info.state.compare(u"RUNNING"_s, Qt::CaseInsensitive) == 0;
    this->ended_ =
        !this->live_ && !info.state.isEmpty() &&
        info.state.compare(u"NOT_STARTED"_s, Qt::CaseInsensitive) != 0;

    const auto name = !info.hostHandle.isEmpty() ? u"X @"_s + info.hostHandle
                                                 : u"X "_s + this->getName();
    if (name != this->displayName_)
    {
        this->displayName_ = name;
        this->displayNameChanged.invoke();
    }
    if (wasLive != this->live_)
    {
        this->liveStatusChanged.invoke();
    }
    this->streamDataChanged.invoke();
    if (!this->refreshTimer_.isActive())
    {
        this->refreshTimer_.start();
    }
}

void XChannel::refreshBroadcast()
{
    auto weak = this->weakSelf();
    const auto id = this->getName();
    withGuestToken(false, [weak, id](QString token, QString /*error*/) {
        if (token.isEmpty() || !weak.lock())
        {
            return;
        }
        xRequest(
            QUrl(u"https://api.x.com/1.1/broadcasts/show.json?ids="_s + id))
            .header("Authorization", WEB_BEARER)
            .header("x-guest-token", token)
            .onSuccess([weak, id](const NetworkResult &result) {
                auto channel = weak.lock();
                if (!channel)
                {
                    return;
                }
                const auto broadcast = result.parseJson()["broadcasts"_L1]
                                           .toObject()[id]
                                           .toObject();
                if (broadcast.isEmpty())
                {
                    return;
                }
                const bool wasEnded = channel->ended_;
                channel->applyBroadcast(broadcast);
                if (channel->ended_ && !wasEnded)
                {
                    channel->notice(u"The broadcast has ended."_s);
                    channel->pollTimer_.stop();
                    channel->socket_.close();
                    channel->refreshTimer_.stop();
                }
            })
            .execute();
    });
}

void XChannel::connectChat()
{
    const auto generation = this->generation_;
    auto url = this->chatEndpoint_;
    if (url.startsWith(u"https:"_s))
    {
        url.replace(0, 5, u"wss:"_s);
    }
    else if (url.startsWith(u"http:"_s))
    {
        url.replace(0, 4, u"ws:"_s);
    }
    WebSocketOptions options;
    options.url = QUrl(url + u"/chatapi/v1/chatnow"_s);
    options.headers = {
        {"User-Agent", USER_AGENT},
        {"Origin", "https://x.com"},
    };
    options.maxMessageBytes = 4 * 1024 * 1024;
    this->socket_ = sockets().createSocket(
        std::move(options),
        std::make_unique<XChatListener>(this->weakSelf(), generation));

    // What was said before the split was opened, then the poll that catches
    // anything the socket misses
    this->fetchHistory(true);
    this->pollTimer_.start();
}

void XChannel::socketOpened(quint64 generation)
{
    if (generation != this->generation_)
    {
        return;
    }
    this->socketOpen_ = true;
    if (this->reportedFailure_ || this->retries_ > 0)
    {
        this->notice(u"Connected."_s);
    }
    this->retries_ = 0;
    this->reportedFailure_ = false;

    // Log in to the chat server, then join the broadcast's room
    const auto auth =
        QJsonDocument(QJsonObject{
                          {"access_token"_L1, this->chatAccessToken_},
                      })
            .toJson(QJsonDocument::Compact);
    this->socket_.sendText(
        QJsonDocument(QJsonObject{
                          {"payload"_L1, QString::fromUtf8(auth)},
                          {"kind"_L1, 3},
                      })
            .toJson(QJsonDocument::Compact));

    const auto room = QJsonDocument(QJsonObject{
                                        {"room"_L1, this->getName()},
                                    })
                          .toJson(QJsonDocument::Compact);
    const auto join = QJsonDocument(QJsonObject{
                                        {"body"_L1, QString::fromUtf8(room)},
                                        {"kind"_L1, 1},
                                    })
                          .toJson(QJsonDocument::Compact);
    this->socket_.sendText(
        QJsonDocument(QJsonObject{
                          {"payload"_L1, QString::fromUtf8(join)},
                          {"kind"_L1, 2},
                      })
            .toJson(QJsonDocument::Compact));
}

void XChannel::socketClosed(quint64 generation)
{
    if (generation != this->generation_)
    {
        return;
    }
    this->socketOpen_ = false;
    if (this->ended_)
    {
        return;
    }
    // The access token may have run out, so start over
    this->scheduleRetry(u"the chat connection closed"_s);
}

void XChannel::receiveText(quint64 generation, const QByteArray &data)
{
    if (generation != this->generation_)
    {
        return;
    }
    const auto message = QJsonDocument::fromJson(data).object();
    if (message["kind"_L1].toInt() == 1)
    {
        this->handleChatPayload(message["payload"_L1].toString(), false);
    }
}

void XChannel::fetchHistory(bool backlog)
{
    if (this->chatEndpoint_.isEmpty() || this->chatAccessToken_.isEmpty())
    {
        return;
    }
    QJsonObject body{
        {"access_token"_L1, this->chatAccessToken_},
        {"cursor"_L1, u""_s},
        {"limit"_L1, backlog ? 1000 : 200},
        {"quick_get"_L1, backlog},
    };
    if (!backlog && this->newestMs_ > 0)
    {
        // Nanoseconds, just after the newest line already shown
        body.insert("since"_L1,
                    static_cast<double>(this->newestMs_) * 1'000'000.0 + 1);
    }
    else
    {
        body.insert("since"_L1, QJsonValue::Null);
    }

    const auto generation = this->generation_;
    auto weak = this->weakSelf();
    chatRequest(QUrl(this->chatEndpoint_ + u"/chatapi/v1/history"_s))
        .json(body)
        .onSuccess([weak, generation, backlog](const NetworkResult &result) {
            auto channel = weak.lock();
            if (!channel || channel->generation_ != generation)
            {
                return;
            }
            const auto messages = result.parseJson()["messages"_L1].toArray();
            // Oldest first, and only the last part of a long backlog
            std::vector<QString> payloads;
            for (const auto &value : messages)
            {
                const auto message = value.toObject();
                if (message["kind"_L1].toInt() == 1)
                {
                    payloads.push_back(message["payload"_L1].toString());
                }
            }
            if (backlog && payloads.size() > BACKLOG_LIMIT)
            {
                payloads.erase(payloads.begin(),
                               payloads.end() - BACKLOG_LIMIT);
            }
            for (const auto &payload : payloads)
            {
                channel->handleChatPayload(payload, backlog);
            }
        })
        .onError([weak, generation](const NetworkResult &result) {
            auto channel = weak.lock();
            if (!channel || channel->generation_ != generation)
            {
                return;
            }
            // The access token ran out: start over
            if (result.status() == 401 || result.status() == 403)
            {
                channel->scheduleRetry(u"the chat token expired"_s);
            }
        })
        .execute();
}

bool XChannel::handleChatPayload(const QString &payload, bool historical)
{
    const auto outer = parseJsonString(payload);
    if (outer.isEmpty())
    {
        return false;
    }
    QJsonObject inner;
    const auto bodyValue = outer["body"_L1];
    if (bodyValue.isString())
    {
        inner = parseJsonString(bodyValue.toString());
    }
    else
    {
        inner = bodyValue.toObject();
    }

    const auto text = inner["body"_L1].toString().trimmed();
    // Type 1 is a chat line; hearts, joins and the like have no text
    if (text.isEmpty() ||
        (inner.contains("type"_L1) && inner["type"_L1].toInt() != 1))
    {
        return false;
    }

    const auto sender = outer["sender"_L1].toObject();
    auto username = inner["username"_L1].toString();
    if (username.isEmpty())
    {
        username = sender["username"_L1].toString();
    }
    auto displayName = inner["displayName"_L1].toString();
    if (displayName.isEmpty())
    {
        displayName = sender["display_name"_L1].toString();
    }
    if (displayName.isEmpty())
    {
        displayName = username;
    }

    qint64 timestampMs = 0;
    const auto timestamp = inner["timestamp"_L1];
    if (timestamp.isDouble())
    {
        timestampMs = static_cast<qint64>(timestamp.toDouble());
        // Some servers send nanoseconds
        if (timestampMs > 100'000'000'000'000LL)
        {
            timestampMs /= 1'000'000;
        }
    }
    else if (inner["programDateTime"_L1].isString())
    {
        timestampMs =
            QDateTime::fromString(inner["programDateTime"_L1].toString(),
                                  Qt::ISODateWithMs)
                .toMSecsSinceEpoch();
    }
    if (timestampMs <= 0)
    {
        timestampMs = QDateTime::currentMSecsSinceEpoch();
    }

    auto uuid = inner["uuid"_L1].toString();
    if (uuid.isEmpty())
    {
        uuid = username + u':' + QString::number(timestampMs) + u':' + text;
    }
    if (this->seen_.contains(uuid))
    {
        return true;
    }
    this->seen_.insert(uuid);
    this->seenOrder_.push_back(uuid);
    while (this->seenOrder_.size() > SEEN_LIMIT)
    {
        this->seen_.remove(this->seenOrder_.front());
        this->seenOrder_.pop_front();
    }
    this->newestMs_ = std::max(this->newestMs_, timestampMs);

    this->addChatMessage(uuid, username, displayName, text,
                         QDateTime::fromMSecsSinceEpoch(timestampMs),
                         historical);
    return true;
}

void XChannel::addChatMessage(const QString &uuid, const QString &username,
                              const QString &displayName, const QString &text,
                              const QDateTime &time, bool historical)
{
    const auto handle = username.isEmpty() ? u"x-user"_s : username;
    const auto name = displayName.isEmpty() ? handle : displayName;

    MessageBuilder builder;
    builder->platform = MessagePlatform::X;
    builder->channelName = this->getName();
    builder->id = uuid;
    builder->userID = handle;
    builder->displayName = name;
    builder->loginName = handle;
    builder->usernameColor = getRandomColor(handle);
    builder->serverReceivedTime = time;
    builder->parseTime = QTime::currentTime();
    builder->messageText = text;
    builder->searchText = name + u' ' + handle + u": "_s + text;
    builder->flags.set(MessageFlag::InvalidReplyTarget);
    if (historical)
    {
        builder->flags.set(MessageFlag::RecentMessage);
    }

    builder.emplace<ChannelNameElement>(u'#' + this->displayName_)
        ->setLink({Link::JumpToChannel, u":x:"_s + this->getName()});
    builder.emplace<TimestampElement>(time.time());
    auto *usernameElement = builder.emplace<TextElement>(
        name + u':', MessageElementFlags{MessageElementFlag::Username},
        MessageColor(builder->usernameColor), FontStyle::ChatMediumBold);
    // Opens their X profile
    usernameElement->setLink({Link::Url, u"https://x.com/"_s + handle});

    for (const auto word : QStringView(text).tokenize(u' ', Qt::SkipEmptyParts))
    {
        builder.addWordFromUserMessage(word);
    }

    HighlightAlert alert;
    if (!getSettings()->isBlacklistedUser(handle))
    {
        MessageParseArgs args;
        auto [highlighted, result] = getApp()->getHighlights()->check(
            args, {}, handle, text, builder->flags, MessagePlatform::X, handle,
            this->getName());
        if (highlighted)
        {
            builder->flags.set(MessageFlag::Highlighted);
            builder->highlightColor = result.color;
            if (!result.matches.empty())
            {
                builder->highlightMatches =
                    std::make_shared<const std::vector<HighlightMatch>>(
                        std::move(result.matches));
            }
            if (result.showInMentions)
            {
                builder->flags.set(MessageFlag::ShowInMentions);
            }
            alert = {result.customSoundUrl.value_or(QUrl{}), result.playSound,
                     result.alert};
        }
    }

    MessagePtr message = builder.release();
    this->addMessage(message, MessageContext::Original);
    if (!historical)
    {
        if (message->flags.has(MessageFlag::ShowInMentions))
        {
            getApp()->getTwitch()->getMentionsChannel()->addMessage(
                message, MessageContext::Repost);
        }
        MessageBuilder::triggerHighlights(this, message, alert);
    }
}

}  // namespace chatterino
