#include "providers/bilibili/BilibiliChannel.hpp"

#include "Application.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/SecureCredentials.hpp"
#include "controllers/highlights/HighlightController.hpp"
#include "controllers/highlights/HighlightResult.hpp"
#include "messages/Emote.hpp"
#include "messages/Image.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageElement.hpp"
#include "providers/twitch/ActivityFeed.hpp"
#include "providers/twitch/TwitchBadge.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "singletons/Settings.hpp"
#include "util/Helpers.hpp"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMutex>
#include <QPointer>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QtEndian>
#include <QUrlQuery>

#ifdef CHILLERINO_WITH_BROTLI
#    include <brotli/decode.h>
#endif
#include <QTimeZone>

#include <algorithm>
#include <functional>
#include <map>
#include <vector>

namespace chatterino {
using namespace Qt::Literals::StringLiterals;

namespace {

const char *const USER_AGENT =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, "
    "like Gecko) Chrome/147.0.0.0 Safari/537.36";

// Login state, shared by every Bilibili room
struct Login {
    bool loaded = false;
    std::vector<std::function<void()>> waiting;
    QString cookie;
    QString csrf;
    qint64 uid = 0;
    QString buvid;
    QString mixinKey;
    QDateTime mixinFetched;
    /// What Bilibili said about the cookie: -1 not asked yet, 0 not logged
    /// in, 1 logged in
    int verified = -1;
    QString verifiedName;
};

Login &login()
{
    static Login instance;
    return instance;
}

QHash<QString, std::weak_ptr<BilibiliChannel>> &rooms()
{
    static QHash<QString, std::weak_ptr<BilibiliChannel>> instance;
    return instance;
}

WebSocketPool &sockets()
{
    // Left alive on purpose: closing the app shouldn't wait on Bilibili
    static auto *pool = new WebSocketPool(u"bilibili"_s);
    return *pool;
}

QObject *appObject()
{
    return QCoreApplication::instance();
}

QString cookieValue(const QString &cookie, const QString &name)
{
    for (const auto &part : cookie.split(u';', Qt::SkipEmptyParts))
    {
        const auto eq = part.indexOf(u'=');
        if (eq > 0 && part.first(eq).trimmed() == name)
        {
            return part.sliced(eq + 1).trimmed();
        }
    }
    return {};
}

void applyCookie(const QString &raw)
{
    auto &state = login();
    auto cookie = raw.trimmed();
    if (cookie.startsWith(u"Cookie:"_s, Qt::CaseInsensitive))
    {
        cookie = cookie.sliced(7).trimmed();
    }
    cookie.remove(u'\n');
    cookie.remove(u'\r');
    if (cookieValue(cookie, u"SESSDATA"_s).isEmpty())
    {
        cookie.clear();
    }
    state.cookie = cookie;
    state.verified = -1;
    state.verifiedName.clear();
    state.mixinFetched = {};
    state.csrf = cookieValue(cookie, u"bili_jct"_s);
    state.uid = cookieValue(cookie, u"DedeUserID"_s).toLongLong();
    const auto buvid = cookieValue(cookie, u"buvid3"_s);
    if (!buvid.isEmpty())
    {
        state.buvid = buvid;
    }
}

QString requestCookie()
{
    const auto &state = login();
    if (!state.cookie.isEmpty())
    {
        if (cookieValue(state.cookie, u"buvid3"_s).isEmpty() &&
            !state.buvid.isEmpty())
        {
            return state.cookie + u"; buvid3="_s + state.buvid;
        }
        return state.cookie;
    }
    if (!state.buvid.isEmpty())
    {
        return u"buvid3="_s + state.buvid;
    }
    return {};
}

QString anonymousCookie()
{
    const auto &state = login();
    return state.buvid.isEmpty() ? QString{} : u"buvid3="_s + state.buvid;
}

NetworkRequest bilibiliRequest(const QUrl &url,
                               NetworkRequestType type = NetworkRequestType::Get,
                               bool withLogin = true)
{
    auto request = NetworkRequest(url, type)
                       .manualCookies()
                       .caller(appObject())
                       .timeout(15000)
                       .header("User-Agent", USER_AGENT)
                       .header("Referer", "https://live.bilibili.com/")
                       .header("Origin", "https://live.bilibili.com");
    const auto cookie = withLogin ? requestCookie() : anonymousCookie();
    if (!cookie.isEmpty())
    {
        request = std::move(request).header("Cookie", cookie);
    }
    return request;
}

void whenLoginLoaded(std::function<void()> action)
{
    auto &state = login();
    if (state.loaded)
    {
        action();
        return;
    }
    state.waiting.push_back(std::move(action));
    if (state.waiting.size() > 1)
    {
        return;
    }
    SecureCredentials::read(
        u"chillerino.bilibili.cookie"_s, [](ExpectedStr<QString> stored) {
            const auto cookie = stored ? *stored : QString{};
            QMetaObject::invokeMethod(
                appObject(),
                [cookie] {
                    auto &state = login();
                    applyCookie(cookie);
                    state.loaded = true;
                    auto waiting = std::move(state.waiting);
                    state.waiting.clear();
                    for (auto &action : waiting)
                    {
                        action();
                    }
                },
                Qt::QueuedConnection);
        });
}

/// Bilibili wants a browser ID cookie before it hands out chat tokens
void ensureBuvid(std::function<void()> then)
{
    if (!login().buvid.isEmpty())
    {
        then();
        return;
    }
    bilibiliRequest(QUrl(u"https://api.bilibili.com/x/frontend/finger/spi"_s))
        .onSuccess([then](const NetworkResult &result) {
            const auto data = result.parseJson()["data"_L1].toObject();
            const auto buvid = data["b_3"_L1].toString();
            if (!buvid.isEmpty() && login().buvid.isEmpty())
            {
                login().buvid = buvid;
            }
            then();
        })
        .onError([then](const NetworkResult &) {
            then();
        })
        .execute();
}

const int MIXIN_KEY_ORDER[] = {
    46, 47, 18, 2,  53, 8,  23, 32, 15, 50, 10, 31, 58, 3,  45, 35,
    27, 43, 5,  49, 33, 9,  42, 19, 29, 28, 14, 39, 12, 38, 41, 13,
    37, 48, 7,  16, 24, 55, 40, 61, 26, 17, 0,  1,  60, 51, 30, 4,
    22, 25, 54, 21, 56, 59, 6,  63, 57, 62, 11, 36, 20, 34, 44, 52,
};

QString keyFromUrl(const QString &url)
{
    const auto file = url.section(u'/', -1);
    return file.section(u'.', 0, 0);
}

/// Bilibili's request signing ("WBI") needs a key that changes daily
void ensureMixinKey(std::function<void()> then)
{
    auto &state = login();
    if (!state.mixinKey.isEmpty() && state.mixinFetched.isValid() &&
        state.mixinFetched.secsTo(QDateTime::currentDateTimeUtc()) < 3600 &&
        (state.cookie.isEmpty() || state.verified != -1))
    {
        then();
        return;
    }
    bilibiliRequest(QUrl(u"https://api.bilibili.com/x/web-interface/nav"_s))
        .onSuccess([then](const NetworkResult &result) {
            const auto navData = result.parseJson()["data"_L1].toObject();
            // The logged in account, straight from Bilibili
            if (!login().cookie.isEmpty())
            {
                const bool loggedIn = navData["isLogin"_L1].toBool();
                login().verified = loggedIn ? 1 : 0;
                login().verifiedName =
                    loggedIn ? navData["uname"_L1].toString() : QString{};
                const auto mid = navData["mid"_L1].toVariant().toLongLong();
                if (loggedIn && mid != 0)
                {
                    login().uid = mid;
                }
            }
            const auto wbi = navData["wbi_img"_L1].toObject();
            const auto raw = keyFromUrl(wbi["img_url"_L1].toString()) +
                             keyFromUrl(wbi["sub_url"_L1].toString());
            if (raw.size() >= 64)
            {
                QString mixin;
                for (const auto index : MIXIN_KEY_ORDER)
                {
                    mixin += raw[index];
                }
                login().mixinKey = mixin.first(32);
                login().mixinFetched = QDateTime::currentDateTimeUtc();
            }
            then();
        })
        .onError([then](const NetworkResult &) {
            then();
        })
        .execute();
}

QUrl signedUrl(const QString &base, std::map<QString, QString> params)
{
    params[u"wts"_s] =
        QString::number(QDateTime::currentSecsSinceEpoch());
    QStringList parts;
    for (auto &[key, value] : params)
    {
        QString clean;
        for (const auto ch : value)
        {
            if (!u"!'()*"_s.contains(ch))
            {
                clean += ch;
            }
        }
        parts.push_back(QString::fromLatin1(QUrl::toPercentEncoding(key)) +
                        u'=' +
                        QString::fromLatin1(QUrl::toPercentEncoding(clean)));
    }
    auto query = parts.join(u'&');
    const auto &mixin = login().mixinKey;
    if (!mixin.isEmpty())
    {
        const auto hash = QCryptographicHash::hash((query + mixin).toUtf8(),
                                                   QCryptographicHash::Md5);
        query += u"&w_rid="_s + QString::fromLatin1(hash.toHex());
    }
    return QUrl(base + u'?' + query);
}

// The chat server's packet framing
constexpr quint32 OP_HEARTBEAT = 2;
constexpr quint32 OP_MESSAGE = 5;
constexpr quint32 OP_AUTH = 7;
constexpr quint32 OP_AUTH_REPLY = 8;

QByteArray packet(quint32 operation, const QByteArray &body)
{
    QByteArray data(16, '\0');
    auto *raw = reinterpret_cast<uchar *>(data.data());
    qToBigEndian<quint32>(static_cast<quint32>(16 + body.size()), raw);
    qToBigEndian<quint16>(16, raw + 4);
    qToBigEndian<quint16>(1, raw + 6);
    qToBigEndian<quint32>(operation, raw + 8);
    qToBigEndian<quint32>(1, raw + 12);
    return data + body;
}

QByteArray inflate(const QByteArray &body)
{
    // qUncompress wants the size up front; it grows the buffer if needed
    const auto guess = static_cast<quint32>(
        std::clamp<qsizetype>(body.size() * 8, 1024, 8 * 1024 * 1024));
    QByteArray framed(4, '\0');
    qToBigEndian<quint32>(guess, reinterpret_cast<uchar *>(framed.data()));
    framed += body;
    return qUncompress(framed);
}

#ifdef CHILLERINO_WITH_BROTLI
QByteArray brotliDecode(const QByteArray &body)
{
    auto *state = BrotliDecoderCreateInstance(nullptr, nullptr, nullptr);
    if (state == nullptr)
    {
        return {};
    }
    QByteArray out;
    const auto *next = reinterpret_cast<const uint8_t *>(body.constData());
    size_t available = static_cast<size_t>(body.size());
    uint8_t buffer[16384];
    while (true)
    {
        auto *outNext = buffer;
        size_t outAvailable = sizeof(buffer);
        const auto result = BrotliDecoderDecompressStream(
            state, &available, &next, &outAvailable, &outNext, nullptr);
        out.append(reinterpret_cast<const char *>(buffer),
                   static_cast<qsizetype>(sizeof(buffer) - outAvailable));
        if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT &&
            out.size() < 16 * 1024 * 1024)
        {
            continue;
        }
        if (result != BROTLI_DECODER_RESULT_SUCCESS)
        {
            out.clear();
        }
        break;
    }
    BrotliDecoderDestroyInstance(state);
    return out;
}
#endif

/// The chat protocol version: 3 (Brotli) matches Bilibili's own site and
/// is needed for logged in chat; 2 (zlib) is the fallback
constexpr int PROTOCOL_VERSION =
#ifdef CHILLERINO_WITH_BROTLI
    3;
#else
    2;
#endif

class Listener : public WebSocketListener
{
public:
    Listener(std::weak_ptr<BilibiliChannel> channel, quint64 generation)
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

    void onTextMessage(QByteArray) override
    {
    }

    void onBinaryMessage(QByteArray data) override
    {
        this->post([data = std::move(data)](auto &channel, auto generation) {
            channel.receiveFrame(generation, data);
        });
    }

    void onClose(std::unique_ptr<WebSocketListener>) override
    {
        this->post([](auto &channel, auto generation) {
            channel.socketClosed(generation);
        });
    }

    void onFailure(const QString &reason) override
    {
        this->post([reason](auto &channel, auto generation) {
            channel.socketFailed(generation, reason);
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

    std::weak_ptr<BilibiliChannel> channel_;
    quint64 generation_;
};

const auto SUPER_CHAT_COLOR = std::make_shared<QColor>(255, 180, 50, 90);
const auto GIFT_COLOR = std::make_shared<QColor>(0, 174, 236, 70);

EmotePtr bilibiliEmote(const QString &name, const QString &url, int height)
{
    if (!url.startsWith(u"http"_s))
    {
        return {};
    }
    static QHash<QString, EmotePtr> cache;
    const auto key = name + u'\n' + url;
    if (auto found = cache.constFind(key); found != cache.cend())
    {
        return *found;
    }
    auto https = url;
    if (https.startsWith(u"http://"_s))
    {
        https = u"https://"_s + https.sliced(7);
    }
    auto emote = std::make_shared<const Emote>(Emote{
        .name = EmoteName{name},
        .images = ImageSet{Image::fromAutoscaledUrl(Url{https}, height)},
        .tooltip = Tooltip{name.toHtmlEscaped() + u"<br>Bilibili"_s},
    });
    if (cache.size() > 1024)
    {
        cache.clear();
    }
    cache.insert(key, emote);
    return emote;
}

/// Bilibili's own badge pictures. Guard icons are the ones the live site
/// uses; the streamer and room-mod tags are copies of the site's icons.
EmotePtr localBadge(const QString &key, const QString &tooltip, int width18)
{
    static QHash<QString, EmotePtr> cache;
    if (auto found = cache.constFind(key); found != cache.cend())
    {
        return *found;
    }
    auto emote = std::make_shared<const Emote>(Emote{
        .name = EmoteName{tooltip},
        .images =
            ImageSet{
                Image::fromUrl({u":/badges/bilibili-"_s + key + u"-18.webp"_s},
                               1.0, {width18, 18}),
                Image::fromUrl({u":/badges/bilibili-"_s + key + u"-36.webp"_s},
                               .5, {width18 * 2, 36}),
            },
        .tooltip = Tooltip{tooltip},
    });
    cache.insert(key, emote);
    return emote;
}

EmotePtr guardBadge(int level, const QString &iconUrl)
{
    static const QHash<int, QString> official{
        {1, u"https://i0.hdslb.com/bfs/live/0d2b29717af2e7b1bbdc21a4fba8619636f82517.png"_s},
        {2, u"https://i0.hdslb.com/bfs/live/405bffdfd78bb562e0394dd828f8bf69ea01f400.png"_s},
        {3, u"https://i0.hdslb.com/bfs/live/00749d246e2b49b2328cb981de02142fb6aeceba.png"_s},
    };
    static const QHash<int, QString> names{
        {1, u"Governor (总督)"_s},
        {2, u"Admiral (提督)"_s},
        {3, u"Captain (舰长)"_s},
    };
    const auto url = iconUrl.isEmpty() ? official.value(level) : iconUrl;
    if (url.isEmpty())
    {
        return {};
    }
    static QHash<QString, EmotePtr> cache;
    if (auto found = cache.constFind(url); found != cache.cend())
    {
        return *found;
    }
    auto https = url;
    if (https.startsWith(u"http://"_s))
    {
        https = u"https://"_s + https.sliced(7);
    }
    auto emote = std::make_shared<const Emote>(Emote{
        .name = EmoteName{names.value(level, u"Guard"_s)},
        .images = ImageSet{Image::fromAutoscaledUrl(Url{https}, 18)},
        .tooltip = Tooltip{names.value(level, u"Guard"_s)},
    });
    cache.insert(url, emote);
    return emote;
}

QString guardName(int level)
{
    switch (level)
    {
        case 1:
            return u"Governor"_s;
        case 2:
            return u"Admiral"_s;
        case 3:
            return u"Captain"_s;
        default:
            return {};
    }
}

}  // namespace

// ---------------------------------------------------------------- registry

QString BilibiliChannel::normalizeRoom(const QString &source)
{
    auto text = source.trimmed();
    static const QRegularExpression link(
        uR"re((?:live\.bilibili\.com/(?:h5/|blanc/)?)(\d+))re"_s);
    if (auto match = link.match(text); match.hasMatch())
    {
        return QString::number(match.captured(1).toLongLong());
    }
    if (text.startsWith(u"bilibili:"_s, Qt::CaseInsensitive))
    {
        text = text.sliced(9);
    }
    bool ok = false;
    const auto number = text.toLongLong(&ok);
    if (ok && number > 0)
    {
        return QString::number(number);
    }
    return {};
}

ChannelPtr BilibiliChannel::getOrCreate(const QString &source)
{
    auto room = normalizeRoom(source);
    if (room.isEmpty())
    {
        room = source.trimmed();
    }
    if (auto existing = rooms().value(room).lock())
    {
        return existing;
    }
    auto channel = std::make_shared<BilibiliChannel>(room);
    rooms().insert(room, channel);
    channel->start();
    return channel;
}

void BilibiliChannel::loadLogin()
{
    whenLoginLoaded([] {});
}

void BilibiliChannel::onLoginLoaded(std::function<void()> action)
{
    whenLoginLoaded(std::move(action));
}

void BilibiliChannel::checkLogin(
    std::function<void(bool loggedIn, QString name)> done)
{
    whenLoginLoaded([done = std::move(done)] {
        if (login().cookie.isEmpty())
        {
            done(false, {});
            return;
        }
        login().mixinFetched = {};
        ensureMixinKey([done] {
            done(login().verified == 1, login().verifiedName);
        });
    });
}

void BilibiliChannel::setLoginCookie(const QString &cookie)
{
    applyCookie(cookie);
    login().loaded = true;
    if (login().cookie.isEmpty())
    {
        SecureCredentials::remove(u"chillerino.bilibili.cookie"_s, {});
    }
    else
    {
        SecureCredentials::write(u"chillerino.bilibili.cookie"_s,
                                 login().cookie, {});
    }
    // Reconnect open rooms so they pick up the new login
    for (const auto &weak : rooms())
    {
        if (auto channel = weak.lock())
        {
            channel->reconnect();
        }
    }
}

bool BilibiliChannel::isLoggedIn()
{
    return !login().cookie.isEmpty() && !login().csrf.isEmpty();
}

qint64 BilibiliChannel::loggedInUid()
{
    return login().uid;
}

// ---------------------------------------------------------------- channel

BilibiliChannel::BilibiliChannel(const QString &room)
    : Channel(room, Channel::Type::Bilibili)
    , displayName_(u"Bilibili "_s + room)
{
    this->heartbeat_.setInterval(30000);
    QObject::connect(&this->heartbeat_, &QTimer::timeout, &this->lifetime_,
                     [this] {
                         this->socket_.sendBinary(
                             packet(OP_HEARTBEAT, "[object Object]"));
                     });
    this->infoTimer_.setInterval(60000);
    QObject::connect(&this->infoTimer_, &QTimer::timeout, &this->lifetime_,
                     [this] {
                         this->refreshStreamInfo();
                     });
    this->retryTimer_.setSingleShot(true);
    QObject::connect(&this->retryTimer_, &QTimer::timeout, &this->lifetime_,
                     [this] {
                         this->start();
                     });
}

BilibiliChannel::~BilibiliChannel()
{
    this->generation_++;
    this->heartbeat_.stop();
    this->socket_.close();
    auto &all = rooms();
    if (auto it = all.find(this->getName());
        it != all.end() && it->expired())
    {
        all.erase(it);
    }
}

std::weak_ptr<BilibiliChannel> BilibiliChannel::weakSelf() const
{
    return std::static_pointer_cast<BilibiliChannel>(
        std::const_pointer_cast<Channel>(this->shared_from_this()));
}

const QString &BilibiliChannel::getDisplayName() const
{
    return this->displayName_;
}

const QString &BilibiliChannel::getLocalizedName() const
{
    return this->displayName_;
}

std::optional<BilibiliChannel::UserInfo> BilibiliChannel::userInfo(
    const QString &key) const
{
    if (auto it = this->users_.constFind(key); it != this->users_.cend())
    {
        return *it;
    }
    return std::nullopt;
}

bool BilibiliChannel::canModerate() const
{
    const auto self = BilibiliChannel::loggedInUid();
    return BilibiliChannel::isLoggedIn() && self != 0 &&
           (self == this->anchorUid_ || this->selfIsMod_);
}

qint64 BilibiliChannel::findUser(const QString &nameOrID) const
{
    auto spec = nameOrID.trimmed();
    if (spec.startsWith(u'@'))
    {
        spec.remove(0, 1);
    }
    if (spec.startsWith(u"id:"_s, Qt::CaseInsensitive))
    {
        return spec.mid(3).toLongLong();
    }
    for (const auto &user : this->users_)
    {
        if (user.uid != 0 && user.name.compare(spec, Qt::CaseInsensitive) == 0)
        {
            return user.uid;
        }
    }
    // A bare number is taken as an ID
    bool ok = false;
    const auto uid = spec.toLongLong(&ok);
    return ok ? uid : 0;
}

void BilibiliChannel::addFeedEvent(qint64 uid, const QString &name,
                                   const QString &text, int type)
{
    const auto shown = name.isEmpty() ? u"Bilibili user"_s : name;
    MessageBuilder builder(systemMessage, shown + u' ' + text + u'.');
    builder->platform = MessagePlatform::Bilibili;
    builder->channelName = this->getName();
    builder->loginName = shown;
    builder->displayName = shown;
    if (uid != 0)
    {
        builder->userID = QString::number(uid);
    }
    activityfeed::addPlatformEvent(*this, builder.release(),
                                   type == 0 ? activityfeed::EventType::Follow
                                             : activityfeed::EventType::Share);
}

void BilibiliChannel::postModeration(
    const QString &url, QUrlQuery form,
    std::function<void(const QJsonObject &)> done)
{
    form.addQueryItem(u"csrf"_s, login().csrf);
    form.addQueryItem(u"csrf_token"_s, login().csrf);
    form.addQueryItem(u"visit_id"_s, QString{});
    auto body = form.query(QUrl::FullyEncoded).toUtf8();
    body.replace("+", "%2B");
    auto weak = this->weakSelf();
    bilibiliRequest(QUrl(url), NetworkRequestType::Post)
        .header("Content-Type", "application/x-www-form-urlencoded")
        .payload(body)
        .onSuccess([weak, done](const NetworkResult &result) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            const auto json = result.parseJson();
            const auto code = json["code"_L1].toInt();
            if (code != 0)
            {
                auto reason = json["message"_L1].toString();
                if (reason.isEmpty())
                {
                    reason = json["msg"_L1].toString();
                }
                if (code == -101)
                {
                    reason = u"your login expired. Paste a new cookie under "
                             u"Settings > Chillerino > Bilibili"_s;
                }
                self->addSystemMessage(
                    u"Bilibili refused that: %1 (%2)"_s
                        .arg(reason.isEmpty() ? u"unknown error"_s : reason)
                        .arg(code));
                return;
            }
            done(json["data"_L1].toObject());
        })
        .onError([weak](const NetworkResult &result) {
            if (auto self = weak.lock())
            {
                self->addSystemMessage(
                    u"Couldn't reach Bilibili: %1"_s.arg(result.formatError()));
            }
        })
        .execute();
}

void BilibiliChannel::muteUser(qint64 uid, int hours)
{
    if (!this->canModerate())
    {
        this->addSystemMessage(
            u"Only this room's streamer and moderators can mute chatters, "
            u"and you need to be logged in (Settings > Chillerino > Bilibili)."_s);
        return;
    }
    if (uid == 0 || this->roomID_ == 0)
    {
        this->addSystemMessage(u"That chatter isn't known in this room yet."_s);
        return;
    }
    QUrlQuery form;
    form.addQueryItem(u"room_id"_s, QString::number(this->roomID_));
    form.addQueryItem(u"tuid"_s, QString::number(uid));
    form.addQueryItem(u"mobile_app"_s, u"web"_s);
    form.addQueryItem(u"hour"_s, QString::number(hours));
    this->postModeration(
        u"https://api.live.bilibili.com/xlive/web-ucenter/v1/banned/"
        u"AddSilentUser"_s,
        form, [](const QJsonObject &) {
            // The chat server sends ROOM_BLOCK_MSG, which shows it
        });
}

void BilibiliChannel::unmuteUser(qint64 uid)
{
    if (!this->canModerate())
    {
        this->addSystemMessage(
            u"Only this room's streamer and moderators can unmute chatters."_s);
        return;
    }
    // Unmuting takes the mute's record ID, found in the room's mute list
    QUrlQuery form;
    form.addQueryItem(u"room_id"_s, QString::number(this->roomID_));
    form.addQueryItem(u"ps"_s, u"1"_s);
    auto weak = this->weakSelf();
    const auto roomID = this->roomID_;
    this->postModeration(
        u"https://api.live.bilibili.com/xlive/web-ucenter/v1/banned/"
        u"GetSilentUserList"_s,
        form, [weak, uid, roomID](const QJsonObject &data) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            QString recordID;
            QString name;
            for (const auto &value : data["data"_L1].toArray())
            {
                const auto entry = value.toObject();
                if (entry["tuid"_L1].toVariant().toLongLong() == uid)
                {
                    recordID = entry["id"_L1].toVariant().toString();
                    name = entry["tname"_L1].toString();
                    break;
                }
            }
            if (recordID.isEmpty())
            {
                self->addSystemMessage(
                    u"That chatter isn't on the first page of this room's "
                    u"mute list."_s);
                return;
            }
            QUrlQuery remove;
            remove.addQueryItem(u"roomid"_s, QString::number(roomID));
            remove.addQueryItem(u"id"_s, recordID);
            self->postModeration(
                u"https://api.live.bilibili.com/banned_service/v1/Silent/"
                u"del_room_block_user"_s,
                remove, [weak, name](const QJsonObject &) {
                    if (auto self = weak.lock())
                    {
                        MessageBuilder builder(
                            systemMessage,
                            u"%1 was unmuted."_s.arg(
                                name.isEmpty() ? u"The chatter"_s : name));
                        builder->flags.set(MessageFlag::ModerationAction);
                        builder->platform = MessagePlatform::Bilibili;
                        self->addMessage(builder.release(),
                                         MessageContext::Original);
                    }
                });
        });
}

const BilibiliChannel::StreamInfo &BilibiliChannel::streamInfo() const
{
    return this->streamInfo_;
}

void BilibiliChannel::refreshStreamInfo()
{
    if (this->roomID_ == 0)
    {
        return;
    }
    const auto now = QDateTime::currentMSecsSinceEpoch();
    if (now - this->lastInfoRefresh_ < 30000)
    {
        return;
    }
    this->lastInfoRefresh_ = now;
    if (!this->infoTimer_.isActive())
    {
        this->infoTimer_.start();
    }
    auto weak = this->weakSelf();
    bilibiliRequest(
        QUrl(u"https://api.live.bilibili.com/room/v1/Room/get_info?room_id="_s +
             QString::number(this->roomID_)))
        .onSuccess([weak](const NetworkResult &result) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            const auto data = result.parseJson()["data"_L1].toObject();
            if (data.isEmpty())
            {
                return;
            }
            auto &info = self->streamInfo_;
            info.title = data["title"_L1].toString();
            info.area = data["area_name"_L1].toString();
            info.viewers = data["online"_L1].toVariant().toLongLong();
            info.thumbnailUrl = data["keyframe"_L1].toString();
            if (info.thumbnailUrl.isEmpty())
            {
                info.thumbnailUrl = data["user_cover"_L1].toString();
            }
            if (info.thumbnailUrl.startsWith(u"http://"_s))
            {
                info.thumbnailUrl = u"https://"_s + info.thumbnailUrl.sliced(7);
            }
            // Bilibili gives times in China's time zone
            auto since = QDateTime::fromString(data["live_time"_L1].toString(),
                                               u"yyyy-MM-dd HH:mm:ss"_s);
            info.liveSince =
                since.isValid()
                    ? QDateTime(since.date(), since.time(),
                                QTimeZone(8 * 3600))
                    : QDateTime{};
            const bool live = data["live_status"_L1].toInt() == 1;
            if (live != self->live_)
            {
                self->live_ = live;
                self->liveStatusChanged.invoke();
            }
            self->streamDataChanged.invoke();
        })
        .execute();
}

bool BilibiliChannel::isLive() const
{
    return this->live_;
}

bool BilibiliChannel::isWritable() const
{
    return true;
}

bool BilibiliChannel::canSendMessage() const
{
    return true;
}

bool BilibiliChannel::canReconnect() const
{
    return true;
}

void BilibiliChannel::reconnect()
{
    this->loginRefusedForChat_ = false;
    this->loginChatAttempt_ = 0;
    this->loginFailureDetail_.clear();
    this->generation_++;
    this->heartbeat_.stop();
    this->socket_.close();
    this->connected_ = false;
    this->failures_ = 0;
    this->retryTimer_.stop();
    this->start();
}

void BilibiliChannel::notice(const QString &text)
{
    if (text != this->lastNotice_)
    {
        this->lastNotice_ = text;
        this->addSystemMessage(text);
    }
}

void BilibiliChannel::retry(const QString &error)
{
    this->connected_ = false;
    this->heartbeat_.stop();
    if (!error.isEmpty())
    {
        this->notice(error);
    }
    this->failures_ = std::min(this->failures_ + 1, 6);
    const auto delay = std::min(120000, 2000 * (1 << this->failures_));
    this->retryTimer_.start(delay +
                            QRandomGenerator::global()->bounded(2000));
}

std::shared_ptr<const EmoteMap> BilibiliChannel::bilibiliEmotes() const
{
    return this->emotes_;
}

std::shared_ptr<const EmoteMap> BilibiliChannel::bilibiliStickers() const
{
    return this->stickers_;
}

void BilibiliChannel::rememberEmote(const QString &code, const EmotePtr &emote)
{
    if (!emote || this->emotes_->contains(EmoteName{code}))
    {
        return;
    }
    auto copy = std::make_shared<EmoteMap>(*this->emotes_);
    copy->emplace(EmoteName{code}, emote);
    this->emotes_ = std::move(copy);
    this->bilibiliEmotesChanged.invoke();
}

void BilibiliChannel::loadEmoteList()
{
    if (this->roomID_ == 0)
    {
        return;
    }
    // The emoji packs the live site shows in its emoji menu. Only ones typed
    // as a [code] are listed: stickers need a different way of sending.
    auto weak = this->weakSelf();
    bilibiliRequest(
        QUrl(
            u"https://api.live.bilibili.com/xlive/web-ucenter/v2/emoticon/GetEmoticons?platform=pc&room_id="_s +
            QString::number(this->roomID_)))
        .onSuccess([weak](const NetworkResult &result) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            const auto json = result.parseJson();
            if (json["code"_L1].toInt() != 0)
            {
                return;
            }
            auto copy = std::make_shared<EmoteMap>(*self->emotes_);
            auto stickers = std::make_shared<EmoteMap>(*self->stickers_);
            bool added = false;
            const auto packs = json["data"_L1]["data"_L1].toArray();
            for (const auto &packValue : packs)
            {
                const auto pack = packValue.toObject();
                for (const auto &value : pack["emoticons"_L1].toArray())
                {
                    const auto item = value.toObject();
                    const auto code = item["emoji"_L1].toString();
                    if (item["perm"_L1].toInt(1) != 1)
                    {
                        continue;
                    }
                    if (!code.startsWith(u'[') || !code.endsWith(u']'))
                    {
                        // A sticker: sent on its own by its ID
                        const auto unique =
                            item["emoticon_unique"_L1].toString();
                        if (unique.isEmpty() ||
                            stickers->contains(EmoteName{unique}))
                        {
                            continue;
                        }
                        const auto height =
                            std::clamp(item["height"_L1].toInt(56), 28, 80);
                        auto sticker = bilibiliEmote(
                            unique, item["url"_L1].toString(), height);
                        if (sticker)
                        {
                            // Show the sticker's own name on hover
                            auto named = std::make_shared<Emote>(*sticker);
                            named->tooltip =
                                Tooltip{(code.isEmpty() ? unique : code)
                                            .toHtmlEscaped() +
                                        u"<br>Bilibili sticker"_s};
                            stickers->emplace(EmoteName{unique}, named);
                            added = true;
                        }
                        continue;
                    }
                    if (copy->contains(EmoteName{code}))
                    {
                        continue;
                    }
                    if (auto emote =
                            bilibiliEmote(code, item["url"_L1].toString(), 24))
                    {
                        copy->emplace(EmoteName{code}, emote);
                        added = true;
                    }
                }
            }
            if (added)
            {
                self->emotes_ = std::move(copy);
                self->stickers_ = std::move(stickers);
                self->bilibiliEmotesChanged.invoke();
            }
        })
        .execute();
}

void BilibiliChannel::start()
{
    const auto generation = ++this->generation_;
    auto weak = this->weakSelf();
    const auto room = this->getName();
    if (normalizeRoom(room).isEmpty())
    {
        this->notice(u"\"%1\" isn't a Bilibili room. Use the room number from a live.bilibili.com link."_s.arg(room));
        return;
    }

    whenLoginLoaded([weak, generation, room] {
        auto self = weak.lock();
        if (!self || self->generation_ != generation)
        {
            return;
        }
        bilibiliRequest(
            QUrl(u"https://api.live.bilibili.com/room/v1/Room/room_init?id="_s +
                 room))
            .onSuccess([weak, generation](const NetworkResult &result) {
                auto self = weak.lock();
                if (!self || self->generation_ != generation)
                {
                    return;
                }
                const auto json = result.parseJson();
                if (json["code"_L1].toInt() != 0)
                {
                    self->notice(
                        u"Bilibili room %1 wasn't found."_s.arg(self->getName()));
                    return;
                }
                const auto data = json["data"_L1].toObject();
                self->roomID_ = data["room_id"_L1].toVariant().toLongLong();
                self->anchorUid_ = data["uid"_L1].toVariant().toLongLong();
                const bool live = data["live_status"_L1].toInt() == 1;
                if (live != self->live_)
                {
                    self->live_ = live;
                    self->liveStatusChanged.invoke();
                }

                self->lastInfoRefresh_ = 0;
                self->refreshStreamInfo();
                self->loadEmoteList();

                // The streamer's name for the tab
                bilibiliRequest(
                    QUrl(u"https://api.live.bilibili.com/live_user/v1/Master/info?uid="_s +
                         QString::number(self->anchorUid_)))
                    .onSuccess([weak](const NetworkResult &result) {
                        auto self = weak.lock();
                        if (!self)
                        {
                            return;
                        }
                        const auto name = result.parseJson()["data"_L1]
                                                            ["info"_L1]
                                                            ["uname"_L1]
                                                                .toString();
                        if (!name.isEmpty() && name != self->displayName_)
                        {
                            self->displayName_ = name;
                            self->displayNameChanged.invoke();
                        }
                    })
                    .execute();

                ensureBuvid([weak, generation] {
                    ensureMixinKey([weak, generation] {
                        auto self = weak.lock();
                        if (!self || self->generation_ != generation)
                        {
                            return;
                        }
                        self->requestDanmuInfo(
                            generation, BilibiliChannel::isLoggedIn() &&
                                            !self->loginRefusedForChat_);
                    });
                });
            })
            .onError([weak, generation](const NetworkResult &result) {
                auto self = weak.lock();
                if (!self || self->generation_ != generation)
                {
                    return;
                }
                self->retry(u"Couldn't reach Bilibili (%1). Retrying…"_s.arg(
                    result.formatError()));
            })
            .execute();
    });
}

void BilibiliChannel::requestDanmuInfo(quint64 generation, bool withLogin)
{
    if (withLogin && login().verified == 0)
    {
        this->notice(u"Bilibili says your saved login cookie isn't logged in "
                     u"(it may have expired, or part of it is missing). Copy "
                     u"it again into Settings > Chillerino > Bilibili. "
                     u"Showing chat without it for now."_s);
        withLogin = false;
    }
    const auto url = signedUrl(
        u"https://api.live.bilibili.com/xlive/web-room/v1/index/getDanmuInfo"_s,
        {{u"id"_s, QString::number(this->roomID_)},
         {u"type"_s, u"0"_s},
         {u"web_location"_s, u"444.8"_s}});
    auto weak = this->weakSelf();
    auto failed = [weak, generation, withLogin](const QString &why) {
        auto self = weak.lock();
        if (!self || self->generation_ != generation)
        {
            return;
        }
        if (withLogin)
        {
            // Read chat without the login rather than not at all
            self->notice(u"Bilibili didn't accept your login for chat (%1). "
                         u"Showing chat without it; names may be hidden."_s
                             .arg(why));
            self->requestDanmuInfo(generation, false);
            return;
        }
        self->retry(u"Couldn't get into Bilibili chat (%1). Retrying…"_s.arg(
            why));
    };
    bilibiliRequest(url, NetworkRequestType::Get, withLogin)
        .header("Referer",
                u"https://live.bilibili.com/%1"_s.arg(this->getName()))
        .onSuccess([weak, generation, withLogin,
                    failed](const NetworkResult &result) {
            auto self = weak.lock();
            if (!self || self->generation_ != generation)
            {
                return;
            }
            const auto json = result.parseJson();
            const auto data = json["data"_L1].toObject();
            const auto hosts = data["host_list"_L1].toArray();
            if (json["code"_L1].toInt() != 0 || hosts.isEmpty() ||
                data["token"_L1].toString().isEmpty())
            {
                failed(u"code %1 %2"_s.arg(json["code"_L1].toInt())
                           .arg(json["message"_L1].toString())
                           .trimmed());
                return;
            }
            const auto host = hosts.at(0).toObject();
            self->connectChat(self->roomID_, data["token"_L1].toString(),
                              host["host"_L1].toString(),
                              host["wss_port"_L1].toInt(443), withLogin);
        })
        .onError([failed](const NetworkResult &result) {
            failed(result.formatError());
        })
        .execute();
}

void BilibiliChannel::connectChat(qint64 roomID, const QString &token,
                                  const QString &host, int port,
                                  bool withLogin)
{
    const auto generation = ++this->generation_;
    this->socket_.close();
    this->roomID_ = roomID;
    this->pendingToken_ = token;
    this->chatUsesLogin_ = withLogin;
    this->socketWasOpened_ = false;
    this->lastSocketError_.clear();

    WebSocketOptions options;
    options.url = QUrl(u"wss://%1:%2/sub"_s.arg(host).arg(port));
    options.headers = {
        {"User-Agent", USER_AGENT},
        {"Origin", "https://live.bilibili.com"},
    };
    // Bilibili's own site sends its cookies to the chat server, but whether
    // that helps or hurts varies, so the first logged in try sends them and
    // the second doesn't
    if (withLogin && this->loginChatAttempt_ == 0)
    {
        options.headers.emplace_back("Cookie", requestCookie().toStdString());
    }
    options.maxMessageBytes = 4 * 1024 * 1024;
    this->socket_ = sockets().createSocket(
        std::move(options),
        std::make_unique<Listener>(this->weakSelf(), generation));
}

void BilibiliChannel::socketOpened(quint64 generation)
{
    if (generation != this->generation_)
    {
        return;
    }
    this->socketWasOpened_ = true;
    QJsonObject auth{
        {u"uid"_s,
         this->chatUsesLogin_ ? BilibiliChannel::loggedInUid() : qint64(0)},
        {u"roomid"_s, this->roomID_},
        {u"protover"_s, PROTOCOL_VERSION},
        {u"buvid"_s, login().buvid},
        {u"platform"_s, u"web"_s},
        {u"type"_s, 2},
    };
    if (!this->pendingToken_.isEmpty())
    {
        auth[u"key"_s] = this->pendingToken_;
    }
    this->socket_.sendBinary(
        packet(OP_AUTH, QJsonDocument(auth).toJson(QJsonDocument::Compact)));
}

void BilibiliChannel::socketFailed(quint64 generation, const QString &reason)
{
    if (generation == this->generation_)
    {
        this->lastSocketError_ = reason;
    }
}

void BilibiliChannel::socketClosed(quint64 generation)
{
    if (generation != this->generation_)
    {
        return;
    }
    const bool wasConnected = this->connected_;
    const auto detail = (this->socketWasOpened_ ? u"opened, then "_s
                                                : u"never opened: "_s) +
                        (this->lastSocketError_.isEmpty()
                             ? u"closed"_s
                             : this->lastSocketError_);
    if (!wasConnected && this->chatUsesLogin_)
    {
        if (!this->loginFailureDetail_.isEmpty())
        {
            this->loginFailureDetail_ += u"; "_s;
        }
        this->loginFailureDetail_ +=
            u"try %1: %2"_s.arg(this->loginChatAttempt_ + 1).arg(detail);
    }
    if (!wasConnected && this->chatUsesLogin_ && this->loginChatAttempt_ == 0)
    {
        // Try the login once more, a slightly different way
        this->loginChatAttempt_ = 1;
        this->failures_ = 0;
        this->retryTimer_.start(500);
        return;
    }
    if (!wasConnected && this->chatUsesLogin_)
    {
        // Bilibili hung up before letting us in: try without the login
        this->loginRefusedForChat_ = true;
        this->notice(u"Bilibili's chat server wouldn't take your login (%1). "
                     u"Showing chat without it; names may be hidden. "
                     u"Sending messages still uses your login."_s.arg(
                         this->loginFailureDetail_.isEmpty()
                             ? u"no reason given"_s
                             : this->loginFailureDetail_));
        this->failures_ = 0;
        this->retryTimer_.start(1000);
        return;
    }
    this->retry(wasConnected
                    ? u"Disconnected from Bilibili. Reconnecting…"_s
                    : u"Couldn't connect to Bilibili chat. Retrying…"_s);
}

void BilibiliChannel::receiveFrame(quint64 generation, const QByteArray &data)
{
    if (generation != this->generation_)
    {
        return;
    }
    this->handlePackets(data, 0);
}

void BilibiliChannel::handlePackets(const QByteArray &data, int depth)
{
    if (depth > 3)
    {
        return;
    }
    qsizetype offset = 0;
    while (offset + 16 <= data.size())
    {
        const auto *raw =
            reinterpret_cast<const uchar *>(data.constData() + offset);
        const auto length = qFromBigEndian<quint32>(raw);
        const auto headerLength = qFromBigEndian<quint16>(raw + 4);
        const auto version = qFromBigEndian<quint16>(raw + 6);
        const auto operation = qFromBigEndian<quint32>(raw + 8);
        if (length < headerLength || headerLength < 16 ||
            offset + static_cast<qsizetype>(length) > data.size())
        {
            return;
        }
        const auto body =
            data.mid(offset + headerLength, length - headerLength);
        offset += length;

        if (operation == OP_AUTH_REPLY)
        {
            const auto reply = QJsonDocument::fromJson(body).object();
            if (reply["code"_L1].toInt(0) != 0)
            {
                this->retry(u"Bilibili refused the chat connection."_s);
                return;
            }
            this->connected_ = true;
            this->failures_ = 0;
            this->heartbeat_.start();
            this->socket_.sendBinary(packet(OP_HEARTBEAT, "[object Object]"));
            QString text;
            if (BilibiliChannel::isLoggedIn())
            {
                text = u"Connected to Bilibili room %1."_s.arg(this->getName());
            }
            else
            {
                text = u"Connected to Bilibili room %1. Log in under Settings > Chillerino to see full names and chat."_s
                           .arg(this->getName());
            }
            if (!this->everConnected_ || this->lastNotice_ != text)
            {
                this->everConnected_ = true;
                this->lastNotice_.clear();
                this->notice(text);
            }
            continue;
        }
        if (operation != OP_MESSAGE)
        {
            continue;
        }
        if (version == 2)
        {
            this->handlePackets(inflate(body), depth + 1);
            continue;
        }
        if (version == 3)
        {
#ifdef CHILLERINO_WITH_BROTLI
            this->handlePackets(brotliDecode(body), depth + 1);
#endif
            continue;
        }
        const auto doc = QJsonDocument::fromJson(body);
        if (doc.isObject())
        {
            this->handleCommand(doc.object());
        }
    }
}

void BilibiliChannel::handleCommand(const QJsonObject &command)
{
    auto cmd = command["cmd"_L1].toString();
    if (const auto colon = cmd.indexOf(u':'); colon > 0)
    {
        cmd.truncate(colon);
    }
    const auto data = command["data"_L1].toObject();

    if (cmd == u"DANMU_MSG")
    {
        this->addDanmaku(command);
    }
    else if (cmd == u"SUPER_CHAT_MESSAGE")
    {
        const auto user = data["user_info"_L1].toObject();
        auto message = this->addUserMessage(
            data["uid"_L1].toVariant().toLongLong(),
            user["uname"_L1].toString(),
            u"Super Chat ¥%1"_s.arg(data["price"_L1].toVariant().toString()),
            data["message"_L1].toString(), {}, SUPER_CHAT_COLOR, true);
        activityfeed::addPlatformEvent(*this, message,
                                       activityfeed::EventType::Paid,
                                       data["price"_L1].toVariant().toDouble());
    }
    else if (cmd == u"SEND_GIFT")
    {
        // Free gifts would flood chat; show paid ones
        if (data["coin_type"_L1].toString() != u"gold")
        {
            return;
        }
        const auto count = data["num"_L1].toInt(1);
        const auto gift = data["giftName"_L1].toString();
        auto message = this->addUserMessage(
            data["uid"_L1].toVariant().toLongLong(),
            data["uname"_L1].toString(),
            count > 1 ? u"sent %1 × %2"_s.arg(gift).arg(count)
                      : u"sent %1"_s.arg(gift),
            {}, {}, GIFT_COLOR, true);
        // total_coin is in thousandths of a yuan
        activityfeed::addPlatformEvent(
            *this, message, activityfeed::EventType::Paid,
            data["total_coin"_L1].toVariant().toDouble() / 1000.0);
    }
    else if (cmd == u"GUARD_BUY")
    {
        const auto level = data["guard_level"_L1].toInt();
        auto name = guardName(level);
        if (name.isEmpty())
        {
            name = data["gift_name"_L1].toString();
        }
        auto message = this->addUserMessage(
            data["uid"_L1].toVariant().toLongLong(),
            data["username"_L1].toString(), u"became a %1"_s.arg(name), {}, {},
            GIFT_COLOR, true);
        activityfeed::addPlatformEvent(*this, message,
                                       activityfeed::EventType::Sub);
    }
    // Chillerino: follows and shares go to the activity feed, like TikTok's
    else if (cmd == u"INTERACT_WORD")
    {
        const auto type = data["msg_type"_L1].toInt();
        const auto uid = data["uid"_L1].toVariant().toLongLong();
        const auto name = data["uname"_L1].toString();
        if (type == 2 || type == 4 || type == 5)
        {
            this->addFeedEvent(uid, name, u"followed"_s, 0);
        }
        else if (type == 3)
        {
            this->addFeedEvent(uid, name, u"shared the stream"_s, 1);
        }
    }
    else if (cmd == u"WATCHED_CHANGE" || cmd == u"ONLINE_RANK_COUNT")
    {
        const auto viewers =
            cmd == u"WATCHED_CHANGE"
                ? data["num"_L1].toVariant().toLongLong()
                : data["online_count"_L1].toVariant().toLongLong();
        // WATCHED_CHANGE counts everyone who watched; prefer who's online
        if (viewers > 0 &&
            (cmd == u"ONLINE_RANK_COUNT" || this->streamInfo_.viewers < 0))
        {
            if (this->streamInfo_.viewers != viewers)
            {
                this->streamInfo_.viewers = viewers;
                this->streamDataChanged.invoke();
            }
        }
    }
    else if (cmd == u"ROOM_BLOCK_MSG")
    {
        auto uid = command["uid"_L1].toVariant().toLongLong();
        auto name = command["uname"_L1].toString();
        if (uid == 0)
        {
            uid = data["uid"_L1].toVariant().toLongLong();
            name = data["uname"_L1].toString();
        }
        const auto by = data["operator"_L1].toInt() == 1 ? u"the streamer"_s
                                                         : u"a moderator"_s;
        MessageBuilder builder(systemMessage,
                               u"%1 was muted in this room by %2."_s.arg(
                                   name.isEmpty() ? u"A chatter"_s : name, by));
        builder->flags.set(MessageFlag::ModerationAction);
        builder->platform = MessagePlatform::Bilibili;
        builder->timeoutUser = name;
        this->addMessage(builder.release(), MessageContext::Original);

        // Grey out what they said
        const auto uidText = QString::number(uid);
        const auto messages = this->getMessageSnapshot();
        for (size_t i = 0; i < messages.size(); ++i)
        {
            const auto &message = messages[i];
            if (uid != 0 && message->userID == uidText &&
                !message->flags.has(MessageFlag::Disabled))
            {
                message->flags.set(MessageFlag::Disabled);
                this->replaceMessage(i, message, message);
            }
        }
    }
    else if (cmd == u"ROOM_SILENT_ON")
    {
        const auto type = data["type"_L1].toString();
        const auto level = data["level"_L1].toInt();
        QString who = u"everyone except moderators"_s;
        if (type == u"level")
        {
            who = u"users below level %1"_s.arg(level);
        }
        else if (type == u"medal")
        {
            who = u"users without a level %1 fan medal"_s.arg(level);
        }
        MessageBuilder builder(systemMessage,
                               u"Silent mode is on: %1 can't chat."_s.arg(who));
        builder->flags.set(MessageFlag::ModerationAction);
        builder->platform = MessagePlatform::Bilibili;
        this->addMessage(builder.release(), MessageContext::Original);
    }
    else if (cmd == u"ROOM_SILENT_OFF")
    {
        MessageBuilder builder(systemMessage, u"Silent mode is off."_s);
        builder->flags.set(MessageFlag::ModerationAction);
        builder->platform = MessagePlatform::Bilibili;
        this->addMessage(builder.release(), MessageContext::Original);
    }
    else if (cmd == u"ROOM_ADMIN_ENTRANCE" || cmd == u"room_admin_entrance" ||
             cmd == u"ROOM_ADMIN_REVOKE")
    {
        const auto uid = command["uid"_L1].toVariant().toLongLong();
        if (uid != 0 && uid == BilibiliChannel::loggedInUid())
        {
            this->selfIsMod_ = cmd != u"ROOM_ADMIN_REVOKE";
        }
        auto text = command["msg"_L1].toString();
        if (text.isEmpty())
        {
            text = cmd == u"ROOM_ADMIN_REVOKE"
                       ? u"A moderator was removed."_s
                       : u"A new moderator was added."_s;
        }
        MessageBuilder builder(systemMessage, text);
        builder->flags.set(MessageFlag::ModerationAction);
        builder->platform = MessagePlatform::Bilibili;
        this->addMessage(builder.release(), MessageContext::Original);
    }
    else if (cmd == u"LIVE")
    {
        if (!this->live_)
        {
            this->live_ = true;
            this->liveStatusChanged.invoke();
            this->addSystemMessage(u"%1 is live."_s.arg(this->displayName_));
        }
    }
    else if (cmd == u"PREPARING")
    {
        if (this->live_)
        {
            this->live_ = false;
            this->liveStatusChanged.invoke();
            this->addSystemMessage(
                u"%1 is now offline."_s.arg(this->displayName_));
        }
    }
    else if (cmd == u"ROOM_CHANGE")
    {
        const auto title = data["title"_L1].toString();
        if (!title.isEmpty())
        {
            this->addSystemMessage(u"Title: %1"_s.arg(title));
        }
    }
    else if (cmd == u"WARNING" || cmd == u"CUT_OFF")
    {
        const auto message = command["msg"_L1].toString();
        this->addSystemMessage(u"Bilibili: %1"_s.arg(
            message.isEmpty() ? u"the stream was cut off"_s : message));
    }
}

void BilibiliChannel::addDanmaku(const QJsonObject &command)
{
    const auto info = command["info"_L1].toArray();
    if (info.size() < 3)
    {
        return;
    }
    const auto meta = info.at(0).toArray();
    const auto text = info.at(1).toString();
    const auto user = info.at(2).toArray();
    qint64 uid = user.at(0).toVariant().toLongLong();
    QString name = user.at(1).toString();
    const bool isMod = user.at(2).toInt() == 1;
    if (uid != 0 && uid == BilibiliChannel::loggedInUid())
    {
        this->selfIsMod_ = isMod;
    }

    // Newer servers put the full user here
    const auto extraUser = meta.at(15).toObject()["user"_L1].toObject();
    if (!extraUser.isEmpty())
    {
        const auto fullName =
            extraUser["base"_L1].toObject()["name"_L1].toString();
        if (!fullName.isEmpty())
        {
            name = fullName;
        }
        if (uid == 0)
        {
            uid = extraUser["uid"_L1].toVariant().toLongLong();
        }
    }

    // Name colour Bilibili gives some users, their picture, and a stable
    // per-user value for colouring names Bilibili hides
    const auto base = extraUser["base"_L1].toObject();
    this->pendingNameColor_ = base["name_color_str"_L1].toString();
    if (this->pendingNameColor_.isEmpty())
    {
        this->pendingNameColor_ = user.at(7).toString();
    }
    this->pendingFace_ = base["face"_L1].toString();
    this->pendingUserHash_ =
        QJsonDocument::fromJson(
            meta.at(15).toObject()["extra"_L1].toString().toUtf8())
            .object()["user_hash"_L1]
            .toVariant()
            .toString();

    QStringList badges;
    QStringList roles;
    this->pendingBadges_.clear();
    if (uid != 0 && uid == this->anchorUid_)
    {
        roles << u"Streamer"_s;
    }
    else if (isMod)
    {
        roles << u"Room moderator"_s;
    }
    if (uid != 0 && uid == this->anchorUid_)
    {
        this->pendingBadges_.emplace_back(
            localBadge(u"anchor"_s, u"Streamer (主播)"_s, 34),
            MessageElementFlag::BadgeChannelAuthority);
    }
    else if (isMod)
    {
        this->pendingBadges_.emplace_back(
            localBadge(u"admin"_s, u"Room moderator (房管)"_s, 18),
            MessageElementFlag::BadgeChannelAuthority);
    }
    const auto userMedal = extraUser["medal"_L1].toObject();
    auto guardLevel = info.at(7).toInt();
    if (guardLevel == 0)
    {
        guardLevel = userMedal["guard_level"_L1].toInt();
    }
    if (guardLevel >= 1 && guardLevel <= 3)
    {
        if (auto badge =
                guardBadge(guardLevel, userMedal["guard_icon"_L1].toString()))
        {
            this->pendingBadges_.emplace_back(
                badge, MessageElementFlag::BadgeSubscription);
        }
    }
    const auto medal = info.at(3).toArray();
    if (medal.size() >= 2 && !medal.at(1).toString().isEmpty())
    {
        badges.push_back(u"%1 %2"_s.arg(medal.at(1).toString())
                             .arg(medal.at(0).toInt()));
    }
    else if (!userMedal["name"_L1].toString().isEmpty())
    {
        badges.push_back(u"%1 %2"_s.arg(userMedal["name"_L1].toString())
                             .arg(userMedal["level"_L1].toInt()));
    }

    // Emotes: stickers replace the whole message, emots are inline
    QHash<QString, EmotePtr> emotes;
    const auto sticker = meta.at(13).toObject();
    if (meta.at(12).toInt() == 1 && !sticker.isEmpty())
    {
        if (auto emote = bilibiliEmote(text, sticker["url"_L1].toString(), 48))
        {
            emotes.insert(text, emote);
        }
    }
    const auto extra =
        QJsonDocument::fromJson(meta.at(15).toObject()["extra"_L1]
                                    .toString()
                                    .toUtf8())
            .object();
    const auto emots = extra["emots"_L1].toObject();
    for (auto it = emots.begin(); it != emots.end(); ++it)
    {
        const auto emote = it.value().toObject();
        if (auto found =
                bilibiliEmote(it.key(), emote["url"_L1].toString(), 24))
        {
            emotes.insert(it.key(), found);
            this->rememberEmote(it.key(), found);
        }
    }

    {
        const auto guardTitle = guardName(guardLevel);
        if (!guardTitle.isEmpty())
        {
            roles << guardTitle;
        }
        if (!badges.isEmpty())
        {
            roles << u"Fan medal: "_s + badges.join(u", "_s);
        }
        this->pendingRoles_ = roles.join(u" · "_s);
    }
    this->addUserMessage(uid, name, badges.join(u" · "_s), text, emotes, {},
                         false);
}

MessagePtr BilibiliChannel::addUserMessage(
    qint64 uid, const QString &rawName, const QString &label,
    const QString &text, const QHash<QString, EmotePtr> &emotes,
    const std::shared_ptr<QColor> &highlight, bool event)
{
    const auto name = rawName.isEmpty() ? u"Bilibili user"_s : rawName;
    const auto uidText = QString::number(uid);

    MessageBuilder builder;
    builder->platform = MessagePlatform::Bilibili;
    builder->channelName = this->getName();
    builder->id = QString::number(QDateTime::currentMSecsSinceEpoch()) + u'-' +
                  uidText + u'-' +
                  QString::number(QRandomGenerator::global()->generate());
    builder->userID = uidText;
    builder->displayName = name;
    builder->loginName = name;
    // Bilibili's own name colour when it gives one, otherwise one per user
    // (hidden names have no user ID, so their hash or name picks it)
    const QColor nameColor(this->pendingNameColor_);
    const auto colorKey =
        uid != 0 ? uidText
                 : (this->pendingUserHash_.isEmpty() ? name
                                                     : this->pendingUserHash_);
    builder->usernameColor =
        nameColor.isValid() ? nameColor : getRandomColor(colorKey);
    const auto userKey = uid != 0 ? uidText : u"name:"_s + name;
    if (!event || uid != 0)
    {
        auto &known = this->users_[userKey];
        known.uid = uid;
        known.name = name;
        if (!this->pendingFace_.isEmpty())
        {
            known.face = this->pendingFace_;
        }
        if (!event)
        {
            known.roles = this->pendingRoles_;
        }
        if (this->users_.size() > 5000)
        {
            this->users_.clear();
        }
    }
    this->pendingNameColor_.clear();
    this->pendingFace_.clear();
    this->pendingUserHash_.clear();
    this->pendingRoles_.clear();
    builder->serverReceivedTime = QDateTime::currentDateTime();
    builder->parseTime = QTime::currentTime();
    builder->messageText = text;
    builder->searchText = name + u' ' + uidText + u": "_s + label + u' ' + text;
    builder->flags.set(MessageFlag::InvalidReplyTarget);

    builder
        .emplace<ChannelNameElement>(u'#' + this->displayName_)
        ->setLink({Link::JumpToChannel, u":bilibili:"_s + this->getName()});
    builder.emplace<TimestampElement>(builder->serverReceivedTime.time());
    for (const auto &[badge, flag] : this->pendingBadges_)
    {
        builder.emplace<BadgeElement>(badge, flag);
    }
    this->pendingBadges_.clear();
    if (!event && !label.isEmpty())
    {
        builder.emplace<TextElement>(u'[' + label + u']',
                                     MessageElementFlag::BadgeVanity,
                                     MessageColor::System,
                                     FontStyle::ChatMediumSmall);
    }
    auto *username = builder.emplace<TextElement>(
        event ? name : name + u':',
        MessageElementFlags{MessageElementFlag::Username},
        MessageColor(builder->usernameColor), FontStyle::ChatMediumBold);
    // Opens their usercard (middle click opens their Bilibili page)
    username->setLink({Link::UserInfo, userKey});
    if (event)
    {
        builder.emplace<TextElement>(label, MessageElementFlag::Text,
                                     MessageColor::Text,
                                     FontStyle::ChatMediumBold);
        if (!text.isEmpty())
        {
            builder.emplace<TextElement>(u"—"_s, MessageElementFlag::Text,
                                         MessageColor::System);
        }
    }

    // Text with [emote] codes swapped for images
    const QStringView view(text);
    qsizetype position = 0;
    auto flushText = [&](qsizetype end) {
        if (end > position)
        {
            for (const auto word :
                 view.sliced(position, end - position)
                     .tokenize(u' ', Qt::SkipEmptyParts))
            {
                builder.addWordFromUserMessage(word);
            }
        }
    };
    if (auto whole = emotes.constFind(text);
        whole != emotes.cend() && !text.isEmpty())
    {
        builder.emplace<EmoteElement>(*whole, MessageElementFlag::Emote);
        position = text.size();
    }
    else
    {
        for (qsizetype open = view.indexOf(u'['); open >= 0;)
        {
            const auto close = view.indexOf(u']', open + 1);
            if (close < 0)
            {
                break;
            }
            const auto code = view.sliced(open, close - open + 1).toString();
            if (auto found = emotes.constFind(code); found != emotes.cend())
            {
                flushText(open);
                builder.emplace<EmoteElement>(*found,
                                              MessageElementFlag::Emote);
                position = close + 1;
                open = view.indexOf(u'[', position);
            }
            else
            {
                open = view.indexOf(u'[', open + 1);
            }
        }
    }
    flushText(text.size());

    HighlightAlert alert;
    if (!getSettings()->isBlacklistedUser(name))
    {
        MessageParseArgs args;
        auto [highlighted, result] = getApp()->getHighlights()->check(
            args, {}, name, text, builder->flags, MessagePlatform::Bilibili,
            uidText, this->getName());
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
    if (highlight && !builder->flags.has(MessageFlag::Highlighted))
    {
        builder->flags.set(MessageFlag::Highlighted);
        builder->highlightColor = highlight;
    }

    MessagePtr message = builder.release();
    this->addMessage(message, MessageContext::Original);
    if (message->flags.has(MessageFlag::ShowInMentions))
    {
        getApp()->getTwitch()->getMentionsChannel()->addMessage(
            message, MessageContext::Repost);
    }
    MessageBuilder::triggerHighlights(this, message, alert);
    return message;
}

void BilibiliChannel::sendMessage(const QString &rawMessage)
{
    const auto message = rawMessage.trimmed();
    if (message.isEmpty())
    {
        return;
    }
    if (!BilibiliChannel::isLoggedIn())
    {
        this->addSystemMessage(
            u"To chat on Bilibili, paste your Bilibili login cookie under Settings > Chillerino > Bilibili."_s);
        return;
    }
    if (this->roomID_ == 0)
    {
        this->addSystemMessage(u"Still connecting to Bilibili, try again in a moment."_s);
        return;
    }
    if (this->lastSend_.isValid() && this->lastSend_.elapsed() < 1000)
    {
        this->addSystemMessage(
            u"Bilibili allows about one message a second. Slow down a bit."_s);
        return;
    }
    this->lastSend_.start();

    QUrlQuery form;
    form.addQueryItem(u"bubble"_s, u"0"_s);
    form.addQueryItem(u"msg"_s, message);
    // Chillerino: a sticker picked from the emote menu is sent as a sticker
    if (this->stickers_->contains(EmoteName{message}))
    {
        form.addQueryItem(u"dm_type"_s, u"1"_s);
    }
    form.addQueryItem(u"color"_s, u"16777215"_s);
    form.addQueryItem(u"mode"_s, u"1"_s);
    form.addQueryItem(u"fontsize"_s, u"25"_s);
    form.addQueryItem(u"rnd"_s,
                      QString::number(QDateTime::currentSecsSinceEpoch()));
    form.addQueryItem(u"roomid"_s, QString::number(this->roomID_));
    form.addQueryItem(u"csrf"_s, login().csrf);
    form.addQueryItem(u"csrf_token"_s, login().csrf);
    auto body = form.query(QUrl::FullyEncoded).toUtf8();
    // QUrlQuery leaves '+' alone, which form decoding would read as a space
    body.replace("+", "%2B");

    auto weak = this->weakSelf();
    bilibiliRequest(QUrl(u"https://api.live.bilibili.com/msg/send"_s),
                    NetworkRequestType::Post)
        .header("Content-Type", "application/x-www-form-urlencoded")
        .payload(body)
        .onSuccess([weak](const NetworkResult &result) {
            auto self = weak.lock();
            if (!self)
            {
                return;
            }
            const auto json = result.parseJson();
            const auto code = json["code"_L1].toInt();
            if (code == 0)
            {
                // The chat server echoes it back. Bilibili sometimes
                // swallows a message silently; it says so in "msg".
                const auto note = json["msg"_L1].toString();
                if (note == u"f" || note == u"k")
                {
                    self->addSystemMessage(
                        u"Bilibili blocked that message (filtered words)."_s);
                }
                return;
            }
            auto reason = json["message"_L1].toString();
            if (reason.isEmpty())
            {
                reason = json["msg"_L1].toString();
            }
            if (code == -101)
            {
                reason = u"your login expired. Paste a new cookie under Settings > Chillerino > Bilibili"_s;
            }
            self->addSystemMessage(u"Bilibili didn't send that: %1 (%2)"_s.arg(
                reason.isEmpty() ? u"unknown error"_s : reason)
                                       .arg(code));
        })
        .onError([weak](const NetworkResult &result) {
            if (auto self = weak.lock())
            {
                self->addSystemMessage(
                    u"Couldn't send to Bilibili: %1"_s.arg(result.formatError()));
            }
        })
        .execute();
}

}  // namespace chatterino
