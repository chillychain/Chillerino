#include "providers/lurkology/FirehoseChannel.hpp"

#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "singletons/Settings.hpp"

#include <IrcMessage>
#include <QCoreApplication>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QRandomGenerator>

#include <algorithm>
#include <deque>

namespace chatterino {
using namespace Qt::Literals::StringLiterals;

struct FirehoseChannel::Queue {
    QMutex mutex;
    std::deque<QByteArray> items;
};

namespace {

constexpr int DRAIN_INTERVAL_MS = 200;
// Enough for the fastest setting, 1000 a second, between drains
constexpr size_t QUEUE_LIMIT = 2000;

WebSocketPool &sockets()
{
    // Left alive on purpose: closing the app shouldn't wait on the firehose
    static auto *pool = new WebSocketPool(u"firehose"_s);
    return *pool;
}

std::weak_ptr<FirehoseChannel> &instance()
{
    static std::weak_ptr<FirehoseChannel> channel;
    return channel;
}

class Listener : public WebSocketListener
{
public:
    Listener(std::weak_ptr<FirehoseChannel> channel,
             std::shared_ptr<FirehoseChannel::Queue> queue, quint64 generation)
        : channel_(std::move(channel))
        , queue_(std::move(queue))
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
        // Keep only the newest messages; the rest of Twitch rushes past
        QMutexLocker lock(&this->queue_->mutex);
        auto &items = this->queue_->items;
        items.push_back(std::move(data));
        while (items.size() > QUEUE_LIMIT)
        {
            items.pop_front();
        }
    }

    void onBinaryMessage(QByteArray) override
    {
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
            QCoreApplication::instance(),
            [weak = this->channel_, generation = this->generation_,
             action = std::move(action)]() mutable {
                if (auto channel = weak.lock())
                {
                    action(*channel, generation);
                }
            },
            Qt::QueuedConnection);
    }

    std::weak_ptr<FirehoseChannel> channel_;
    std::shared_ptr<FirehoseChannel::Queue> queue_;
    quint64 generation_;
};

QString escapeTag(const QString &value)
{
    QString out;
    out.reserve(value.size());
    for (const auto ch : value)
    {
        switch (ch.unicode())
        {
            case u';':
                out += u"\\:"_s;
                break;
            case u' ':
                out += u"\\s"_s;
                break;
            case u'\\':
                out += u"\\\\"_s;
                break;
            case u'\r':
                out += u"\\r"_s;
                break;
            case u'\n':
                out += u"\\n"_s;
                break;
            default:
                out += ch;
        }
    }
    return out;
}

bool isLogin(const QString &name)
{
    if (name.isEmpty() || name.size() > 40)
    {
        return false;
    }
    return std::ranges::all_of(name, [](QChar ch) {
        return ch.isLetterOrNumber() || ch == u'_';
    });
}

/// A stand-in channel per source channel, so messages say where they're from
Channel *sourceChannel(const QString &name)
{
    static QHash<QString, std::shared_ptr<Channel>> cache;
    if (auto found = cache.constFind(name); found != cache.cend())
    {
        return found->get();
    }
    if (cache.size() > 300)
    {
        cache.clear();
    }
    auto channel = std::make_shared<Channel>(name, Channel::Type::None, 1);
    cache.insert(name, channel);
    return channel.get();
}

MessagePtr buildMessage(const QByteArray &data)
{
    const auto json = QJsonDocument::fromJson(data).object();
    const auto tagsJson = json["tags"_L1].toObject();
    if (tagsJson.contains("target-msg-id"_L1))
    {
        return {};  // a deleted message, not a new one
    }
    const auto channelName = json["channel"_L1].toString().toLower();
    auto text = json["text"_L1].toString();
    auto login = tagsJson["login"_L1].toString();
    if (login.isEmpty())
    {
        login = json["displayName"_L1].toString().toLower();
    }
    if (!isLogin(channelName) || !isLogin(login) || text.isEmpty())
    {
        return {};
    }

    MessageParseArgs args;
    args.disablePingSounds = true;
    if (text.startsWith(u"\u0001ACTION "_s) && text.endsWith(u'\u0001'))
    {
        args.isAction = true;
        text = text.mid(8, text.size() - 9);
    }

    QString tags;
    for (auto it = tagsJson.begin(); it != tagsJson.end(); ++it)
    {
        if (!tags.isEmpty())
        {
            tags += u';';
        }
        tags += it.key() + u'=' + escapeTag(it.value().toString());
    }
    const auto line = u"@%1 :%2!%2@%2.tmi.twitch.tv PRIVMSG #%3 :%4"_s.arg(
        tags, login, channelName, text);
    std::unique_ptr<Communi::IrcMessage> irc(
        Communi::IrcMessage::fromData(line.toUtf8(), nullptr));
    if (!irc)
    {
        return {};
    }
    auto [message, alert] = MessageBuilder::makeIrcMessage(
        sourceChannel(channelName), irc.get(), args, text, 0);
    if (!message)
    {
        return {};
    }
    // A sample of strangers' chats shouldn't ping you or fill mentions
    message->flags.unset(MessageFlag::ShowInMentions);
    message->flags.set(MessageFlag::DoNotTriggerNotification);
    return message;
}

}  // namespace

ChannelPtr FirehoseChannel::getOrCreate()
{
    if (auto existing = instance().lock())
    {
        return existing;
    }
    auto channel = std::make_shared<FirehoseChannel>();
    instance() = channel;
    channel->connectSocket();
    return channel;
}

FirehoseChannel::FirehoseChannel()
    : Channel(u"firehose"_s, Channel::Type::Firehose)
    , queue_(std::make_shared<Queue>())
{
    this->drainTimer_.setInterval(DRAIN_INTERVAL_MS);
    QObject::connect(&this->drainTimer_, &QTimer::timeout, &this->lifetime_,
                     [this] {
                         this->drain();
                     });
    this->retryTimer_.setSingleShot(true);
    QObject::connect(&this->retryTimer_, &QTimer::timeout, &this->lifetime_,
                     [this] {
                         this->connectSocket();
                     });
}

FirehoseChannel::~FirehoseChannel()
{
    this->generation_++;
    this->socket_.close();
}

const QString &FirehoseChannel::getDisplayName() const
{
    static const QString name = u"Firehose"_s;
    return name;
}

const QString &FirehoseChannel::getLocalizedName() const
{
    return this->getDisplayName();
}

bool FirehoseChannel::isWritable() const
{
    return false;
}

bool FirehoseChannel::canSendMessage() const
{
    return false;
}

bool FirehoseChannel::canReconnect() const
{
    return true;
}

void FirehoseChannel::reconnect()
{
    this->failures_ = 0;
    this->retryTimer_.stop();
    this->connectSocket();
}

void FirehoseChannel::connectSocket()
{
    const auto generation = ++this->generation_;
    this->socket_.close();
    this->connected_ = false;
    {
        QMutexLocker lock(&this->queue_->mutex);
        this->queue_->items.clear();
    }
    WebSocketOptions options;
    // catquery's firehose, the "firehose.catquery.com" instance on Lurkology
    options.url =
        QUrl(u"wss://firehose.catquery.com/firehose?jsonBasic=true"_s);
    options.headers = {{"Origin", "https://lurkology.com"}};
    options.maxMessageBytes = 256 * 1024;
    this->socket_ = sockets().createSocket(
        std::move(options),
        std::make_unique<Listener>(
            std::static_pointer_cast<FirehoseChannel>(this->shared_from_this()),
            this->queue_, generation));
}

void FirehoseChannel::socketOpened(quint64 generation)
{
    if (generation != this->generation_)
    {
        return;
    }
    this->connected_ = true;
    this->failures_ = 0;
    this->drainTimer_.start();
    this->addSystemMessage(
        u"Connected to the Twitch firehose (firehose.catquery.com). Showing about %1 messages a second; change it in Settings > Chillerino > Firehose."_s
            .arg(getSettings()->firehoseMessagesPerSecond.getValue()));
}

void FirehoseChannel::socketClosed(quint64 generation)
{
    if (generation != this->generation_)
    {
        return;
    }
    this->drainTimer_.stop();
    if (this->connected_ || this->failures_ == 0)
    {
        this->addSystemMessage(
            u"Disconnected from the firehose. Reconnecting…"_s);
    }
    this->connected_ = false;
    this->failures_ = std::min(this->failures_ + 1, 6);
    this->retryTimer_.start(std::min(120000, 2000 * (1 << this->failures_)) +
                            QRandomGenerator::global()->bounded(1000));
}

void FirehoseChannel::drain()
{
    const auto perSecond = std::clamp(
        getSettings()->firehoseMessagesPerSecond.getValue(), 1, 1000);
    // Spread whole messages evenly over time
    static double owed = 0;
    owed += perSecond * DRAIN_INTERVAL_MS / 1000.0;
    auto take = static_cast<size_t>(owed);
    owed -= static_cast<double>(take);

    std::deque<QByteArray> picked;
    {
        QMutexLocker lock(&this->queue_->mutex);
        auto &items = this->queue_->items;
        take = std::min(take, items.size());
        // The newest messages, so it stays live
        picked.assign(items.end() - static_cast<std::ptrdiff_t>(take),
                      items.end());
        items.clear();
    }
    for (const auto &data : picked)
    {
        if (auto message = buildMessage(data))
        {
            this->addMessage(message, MessageContext::Original);
        }
    }
}

}  // namespace chatterino
