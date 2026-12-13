#include "widgets/StreamPlayer.hpp"

#include "Application.hpp"
#include "common/Channel.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "controllers/commands/CommandContext.hpp"
#include "providers/bilibili/BilibiliChannel.hpp"
#include "providers/kick/KickApi.hpp"
#include "providers/kick/KickChatServer.hpp"
#include "providers/moltorino/MoltorinoAuth.hpp"
#include "providers/tiktok/TikTokChannel.hpp"
#include "providers/tiktok/TikTokChatServer.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "providers/youtube/YouTubeChannel.hpp"
#include "providers/youtube/YouTubeChatServer.hpp"
#include "singletons/Settings.hpp"
#include "util/Twitch.hpp"
#include "widgets/helper/LowLatencyHlsProxy.hpp"
#include "widgets/splits/Split.hpp"

#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QHash>
#include <QHBoxLayout>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLibrary>
#include <QPointer>
#include <QPushButton>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSlider>
#include <QSplitter>
#include <QStandardPaths>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

#ifdef Q_OS_WIN
#    include <Windows.h>
#endif

namespace {

using namespace Qt::Literals::StringLiterals;

// ---------------------------------------------------------------------------
// The parts of libmpv's C API the player uses. libmpv is loaded when the
// first player opens, so Chillerino still starts (without a player) if the
// DLL is missing.

enum MpvFormat : int {
    MPV_FORMAT_STRING = 1,
    MPV_FORMAT_FLAG = 3,
    MPV_FORMAT_INT64 = 4,
    MPV_FORMAT_DOUBLE = 5,
};

enum MpvEventId : int {
    MPV_EVENT_NONE = 0,
    MPV_EVENT_SHUTDOWN = 1,
    MPV_EVENT_END_FILE = 7,
    MPV_EVENT_FILE_LOADED = 8,
};

enum MpvEndFileReason : int {
    MPV_END_FILE_REASON_EOF = 0,
    MPV_END_FILE_REASON_STOP = 2,
    MPV_END_FILE_REASON_QUIT = 3,
    MPV_END_FILE_REASON_ERROR = 4,
};

struct MpvEvent {
    int eventId;
    int error;
    std::uint64_t replyUserdata;
    void *data;
};

struct MpvEventEndFile {
    int reason;
    int error;
};

struct MpvApi {
    bool loaded = false;
    QString error;

    void *(*create)() = nullptr;
    int (*initialize)(void *) = nullptr;
    void (*terminateDestroy)(void *) = nullptr;
    int (*setOptionString)(void *, const char *, const char *) = nullptr;
    int (*commandFn)(void *, const char **) = nullptr;
    int (*setProperty)(void *, const char *, int, void *) = nullptr;
    int (*getProperty)(void *, const char *, int, void *) = nullptr;
    MpvEvent *(*waitEvent)(void *, double) = nullptr;
    void (*freeFn)(void *) = nullptr;
};

MpvApi &mpv()
{
    static MpvApi api = [] {
        MpvApi a;
        const auto dir = QCoreApplication::applicationDirPath();
        QLibrary *library = nullptr;
        for (const auto &name : {u"libmpv-2"_s, u"mpv-2"_s, u"mpv-1"_s})
        {
            auto *candidate = new QLibrary(QDir(dir).filePath(name));
            if (candidate->load())
            {
                library = candidate;
                break;
            }
            delete candidate;
        }
        if (library == nullptr)
        {
            a.error = u"The stream player needs libmpv-2.dll next to "
                      u"Chillerino.exe. It comes with the builds on your "
                      u"release page."_s;
            return a;
        }
        const auto resolve = [library](const char *symbol) {
            return library->resolve(symbol);
        };
        a.create = reinterpret_cast<decltype(a.create)>(resolve("mpv_create"));
        a.initialize =
            reinterpret_cast<decltype(a.initialize)>(resolve("mpv_initialize"));
        a.terminateDestroy = reinterpret_cast<decltype(a.terminateDestroy)>(
            resolve("mpv_terminate_destroy"));
        a.setOptionString = reinterpret_cast<decltype(a.setOptionString)>(
            resolve("mpv_set_option_string"));
        a.commandFn =
            reinterpret_cast<decltype(a.commandFn)>(resolve("mpv_command"));
        a.setProperty = reinterpret_cast<decltype(a.setProperty)>(
            resolve("mpv_set_property"));
        a.getProperty = reinterpret_cast<decltype(a.getProperty)>(
            resolve("mpv_get_property"));
        a.waitEvent =
            reinterpret_cast<decltype(a.waitEvent)>(resolve("mpv_wait_event"));
        a.freeFn = reinterpret_cast<decltype(a.freeFn)>(resolve("mpv_free"));
        a.loaded = a.create && a.initialize && a.terminateDestroy &&
                   a.setOptionString && a.commandFn && a.setProperty &&
                   a.getProperty && a.waitEvent;
        if (!a.loaded)
        {
            a.error = u"libmpv-2.dll is too old or damaged."_s;
        }
        return a;
    }();
    return api;
}

// ---------------------------------------------------------------------------

constexpr auto WEB_CLIENT_ID = "kimne78kx3ncx6brgo4mv6wki5h1ko";
constexpr int TICK_MS = 250;
constexpr int RETRY_MS = 20000;

QHash<QString, QPointer<chatterino::StreamPlayerWindow>> &openPlayers()
{
    static QHash<QString, QPointer<chatterino::StreamPlayerWindow>> players;
    return players;
}

/// yt-dlp next to Chillerino.exe, or on the PATH
QString ytdlpPath()
{
    const auto local =
        QDir(QCoreApplication::applicationDirPath()).filePath(u"yt-dlp.exe"_s);
    if (QFileInfo::exists(local))
    {
        return local;
    }
    return QStandardPaths::findExecutable(u"yt-dlp"_s);
}

double settingNumber(const QString &value, double fallback)
{
    bool ok = false;
    const auto number = value.toDouble(&ok);
    return ok ? number : fallback;
}

QString attribute(const QString &line, const QString &name)
{
    const QRegularExpression pattern(QRegularExpression::escape(name) +
                                     uR"re(=(?:"([^"]*)"|([^,]*)))re"_s);
    const auto match = pattern.match(line);
    if (!match.hasMatch())
    {
        return {};
    }
    return match.captured(1).isEmpty() ? match.captured(2) : match.captured(1);
}

}  // namespace

namespace chatterino {

void StreamPlayerWindow::showFor(const QString &login)
{
    StreamPlayerWindow::showFor(StreamPlatform::Twitch, login);
}

void StreamPlayerWindow::showFor(StreamPlatform platform, const QString &source)
{
    // YouTube handles and video IDs care about capitals
    const auto name = platform == StreamPlatform::YouTube
                          ? source.trimmed()
                          : source.trimmed().toLower();
    const auto key = QString::number(static_cast<int>(platform)) + u':' + name;
    if (auto existing = openPlayers().value(key))
    {
        existing->showNormal();
        existing->raise();
        existing->activateWindow();
        return;
    }
    auto *player = new StreamPlayerWindow(platform, name);
    player->key_ = key;
    openPlayers().insert(key, player);
    player->show();
    player->applyAlwaysOnTop();
    player->createPlayer();
}

bool StreamPlayerWindow::showForChannel(const Channel &channel)
{
    switch (channel.getType())
    {
        case Channel::Type::Twitch:
            StreamPlayerWindow::showFor(StreamPlatform::Twitch,
                                        channel.getName());
            return true;
        case Channel::Type::Kick:
            StreamPlayerWindow::showFor(StreamPlatform::Kick,
                                        channel.getName());
            return true;
        case Channel::Type::YouTube:
            StreamPlayerWindow::showFor(StreamPlatform::YouTube,
                                        channel.getName());
            return true;
        case Channel::Type::TikTok:
            StreamPlayerWindow::showFor(StreamPlatform::TikTok,
                                        channel.getName());
            return true;
        case Channel::Type::Bilibili:
            StreamPlayerWindow::showFor(StreamPlatform::Bilibili,
                                        channel.getName());
            return true;
        default:
            return false;
    }
}

StreamPlayerWindow *StreamPlayerWindow::createEmbedded(const Channel &channel,
                                                       QWidget *parent)
{
    std::optional<StreamPlatform> platform;
    switch (channel.getType())
    {
        case Channel::Type::Twitch:
            platform = StreamPlatform::Twitch;
            break;
        case Channel::Type::Kick:
            platform = StreamPlatform::Kick;
            break;
        case Channel::Type::YouTube:
            platform = StreamPlatform::YouTube;
            break;
        case Channel::Type::TikTok:
            platform = StreamPlatform::TikTok;
            break;
        case Channel::Type::Bilibili:
            platform = StreamPlatform::Bilibili;
            break;
        default:
            return nullptr;
    }
    const auto name = *platform == StreamPlatform::YouTube
                          ? channel.getName().trimmed()
                          : channel.getName().trimmed().toLower();
    auto *player = new StreamPlayerWindow(*platform, name, parent);
    QPointer<StreamPlayerWindow> weak = player;
    // The video needs its own native window, which exists once it's shown
    QTimer::singleShot(0, player, [weak] {
        if (weak)
        {
            weak->createPlayer();
        }
    });
    return player;
}

StreamPlayerWindow::StreamPlayerWindow(StreamPlatform platform, QString login,
                                       QWidget *embedParent)
    : QWidget(embedParent, embedParent != nullptr ? Qt::Widget : Qt::Window)
    , embedded_(embedParent != nullptr)
    , platform_(platform)
    , login_(std::move(login))
{
    if (!this->embedded_)
    {
        this->setAttribute(Qt::WA_DeleteOnClose);
        this->resize(854, 520);
        this->setMinimumSize(320, 220);
    }
    else
    {
        this->setMinimumSize(160, 110);
    }
    this->setWindowTitle(this->login_ + u" - Chillerino player"_s);

    auto *layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    this->video_ = new QWidget(this);
    this->video_->setAttribute(Qt::WA_NativeWindow);
    this->video_->setAttribute(Qt::WA_DontCreateNativeAncestors);
    this->video_->setAttribute(Qt::WA_OpaquePaintEvent);
    this->video_->setStyleSheet(u"background: black;"_s);
    this->video_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    // Video, with the chat beside it when that's turned on
    this->splitter_ = new QSplitter(Qt::Horizontal, this);
    this->splitter_->setChildrenCollapsible(false);
    this->splitter_->addWidget(this->video_);
    this->splitter_->setStretchFactor(0, 1);
    layout->addWidget(this->splitter_, 1);

    this->status_ = new QLabel(this);
    this->status_->setAlignment(Qt::AlignCenter);
    this->status_->setWordWrap(true);
    this->status_->setContentsMargins(8, 4, 8, 4);
    layout->addWidget(this->status_);

    auto *bar = new QHBoxLayout;
    bar->setContentsMargins(6, 4, 6, 4);
    this->pause_ = new QPushButton(u"Pause"_s, this);
    this->mute_ = new QPushButton(u"Mute"_s, this);
    this->mute_->setCheckable(true);
    this->volume_ = new QSlider(Qt::Horizontal, this);
    this->volume_->setRange(0, 100);
    this->volume_->setValue(getSettings()->streamPlayerVolume);
    this->volume_->setMaximumWidth(110);
    this->volume_->setToolTip(u"Volume"_s);
    this->volumeLabel_ = new QLabel(this);
    this->volumeLabel_->setText(QString::number(this->volume_->value()) + u'%');
    this->volumeLabel_->setMinimumWidth(
        this->volumeLabel_->fontMetrics().horizontalAdvance(u"100%"_s) + 4);
    this->volumeLabel_->setToolTip(u"Volume"_s);
    this->quality_ = new QComboBox(this);
    this->quality_->setToolTip(u"Quality"_s);
    this->live_ = new QPushButton(u"Go live"_s, this);
    this->live_->setToolTip(u"Skip ahead to the newest part of the stream"_s);
    this->stats_ = new QLabel(this);
    this->onTop_ = new QCheckBox(u"On top"_s, this);
    this->onTop_->setChecked(getSettings()->streamPlayerAlwaysOnTop);
    this->onTop_->setToolTip(u"Keep this window above other windows"_s);
    this->fullscreen_ = new QPushButton(u"Fullscreen"_s, this);
    this->fullscreen_->setToolTip(u"Fullscreen (F, Esc to leave)"_s);
    bar->addWidget(this->pause_);
    bar->addWidget(this->mute_);
    bar->addWidget(this->volume_);
    bar->addWidget(this->volumeLabel_);
    bar->addWidget(this->quality_);
    bar->addWidget(this->live_);
    bar->addWidget(this->stats_, 1);
    this->captions_ = new QPushButton(u"CC"_s, this);
    this->captions_->setCheckable(true);
    this->captions_->setChecked(getSettings()->streamPlayerCaptions);
    this->captions_->setEnabled(false);
    this->captions_->setToolTip(u"Captions (only when the stream has them)"_s);
    this->chat_ = new QPushButton(u"Chat"_s, this);
    this->chat_->setCheckable(true);
    this->chat_->setToolTip(u"Show the stream's chat beside the video"_s);
    this->screenshot_ = new QPushButton(u"Screenshot"_s, this);
    this->screenshot_->setToolTip(
        u"Save the current frame to Pictures\\Chillerino and copy it to the "
        u"clipboard (S)"_s);
    QObject::connect(this->screenshot_, &QPushButton::clicked, this, [this] {
        this->takeScreenshot();
    });
    bar->addWidget(this->screenshot_);
    bar->addWidget(this->captions_);
    bar->addWidget(this->chat_);
    bar->addWidget(this->onTop_);
    bar->addWidget(this->fullscreen_);
    QObject::connect(this->captions_, &QPushButton::toggled, this,
                     [this](bool on) {
                         getSettings()->streamPlayerCaptions = on;
                         this->applyCaptions();
                     });
    QObject::connect(this->chat_, &QPushButton::toggled, this, [this](bool on) {
        getSettings()->streamPlayerShowChat = on;
        this->setChatVisible(on);
    });
    QObject::connect(this->splitter_, &QSplitter::splitterMoved, this, [this] {
        if (this->chatView_ && this->chatView_->isVisible())
        {
            getSettings()->streamPlayerChatWidth = this->chatView_->width();
        }
    });
    layout->addLayout(bar);

    QObject::connect(this->pause_, &QPushButton::clicked, this, [this] {
        const bool paused = this->pause_->text() == u"Pause"_s;
        this->setFlag("pause", paused);
        this->pause_->setText(paused ? u"Play"_s : u"Pause"_s);
    });
    QObject::connect(this->mute_, &QPushButton::toggled, this,
                     [this](bool muted) {
                         this->setFlag("mute", muted);
                         this->mute_->setText(muted ? u"Unmute"_s : u"Mute"_s);
                     });
    QObject::connect(
        this->volume_, &QSlider::valueChanged, this, [this](int value) {
            this->setDouble("volume", value);
            getSettings()->streamPlayerVolume = value;
            this->volumeLabel_->setText(QString::number(value) + u'%');
        });
    QObject::connect(this->quality_, &QComboBox::activated, this,
                     [this](int index) {
                         this->playVariant(index);
                     });
    QObject::connect(this->live_, &QPushButton::clicked, this, [this] {
        const auto buffered = this->getDouble("demuxer-cache-duration", 0);
        const auto target =
            settingNumber(getSettings()->streamPlayerTargetBuffer, 1.5);
        if (buffered > target)
        {
            this->command(
                {u"seek"_s, QString::number(buffered - target), u"relative"_s});
        }
        this->setFlag("pause", false);
        this->pause_->setText(u"Pause"_s);
    });
    QObject::connect(this->onTop_, &QCheckBox::toggled, this, [this](bool on) {
        getSettings()->streamPlayerAlwaysOnTop = on;
        this->applyAlwaysOnTop();
    });
    QObject::connect(this->fullscreen_, &QPushButton::clicked, this, [this] {
        this->isFullScreen() ? this->showNormal() : this->showFullScreen();
    });
    if (this->embedded_)
    {
        // In a Mod View panel: the panel is the window, and chat is its own
        // panel
        this->onTop_->hide();
        this->fullscreen_->hide();
        this->chat_->hide();
    }

    this->ticker_.setInterval(TICK_MS);
    QObject::connect(&this->ticker_, &QTimer::timeout, this, [this] {
        this->tick();
    });
    this->retry_.setSingleShot(true);
    QObject::connect(&this->retry_, &QTimer::timeout, this, [this] {
        this->startStream();
    });
}

StreamPlayerWindow::~StreamPlayerWindow()
{
    if (this->chatView_)
    {
        QObject::disconnect(this->chatView_, nullptr, this, nullptr);
    }
    openPlayers().remove(this->key_);
    if (this->mpv_ != nullptr)
    {
        mpv().terminateDestroy(this->mpv_);
        this->mpv_ = nullptr;
    }
}

void StreamPlayerWindow::closeEvent(QCloseEvent *event)
{
    this->ticker_.stop();
    this->retry_.stop();
    QWidget::closeEvent(event);
}

void StreamPlayerWindow::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_F && !this->embedded_)
    {
        this->isFullScreen() ? this->showNormal() : this->showFullScreen();
        return;
    }
    if (event->key() == Qt::Key_Escape && this->isFullScreen())
    {
        this->showNormal();
        return;
    }
    if (event->key() == Qt::Key_Space)
    {
        this->pause_->click();
        return;
    }
    if (event->key() == Qt::Key_M)
    {
        this->mute_->toggle();
        return;
    }
    if (event->key() == Qt::Key_S)
    {
        this->takeScreenshot();
        return;
    }
    QWidget::keyPressEvent(event);
}

void StreamPlayerWindow::createPlayer()
{
    auto &api = mpv();
    if (!api.loaded)
    {
        this->setStatus(api.error);
        return;
    }

    this->mpv_ = api.create();
    if (this->mpv_ == nullptr)
    {
        this->setStatus(u"The video player couldn't start."_s);
        return;
    }

    const auto set = [this, &api](const char *name, const QString &value) {
        api.setOptionString(this->mpv_, name, value.toUtf8().constData());
    };
    // Draw into our window
    set("wid", QString::number(static_cast<qint64>(this->video_->winId())));
    set("terminal", u"no"_s);
    set("msg-level", u"all=no"_s);
    if (const auto ytdlp = ytdlpPath(); !ytdlp.isEmpty())
    {
        set("ytdl", u"yes"_s);
        set("script-opts", u"ytdl_hook-ytdl_path="_s + ytdlp);
    }
    else
    {
        set("ytdl", u"no"_s);
    }
    set("idle", u"yes"_s);
    set("input-default-bindings", u"no"_s);
    set("input-vo-keyboard", u"no"_s);
    set("input-cursor", u"no"_s);
    set("cursor-autohide", u"no"_s);
    set("osc", u"no"_s);
    set("hwdec", u"auto-safe"_s);
    set("keep-open", u"no"_s);
    set("cache", u"yes"_s);
    set("demuxer-max-bytes", u"64MiB"_s);
    set("audio-pitch-correction", u"yes"_s);
    // Twitch and others carry captions inside the video (CEA-608)
    set("sub-create-cc-track", u"yes"_s);
    set("sub-visibility",
        getSettings()->streamPlayerCaptions ? u"yes"_s : u"no"_s);
    set("user-agent", u"Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                      u"AppleWebKit/537.36 (KHTML, like Gecko) "
                      u"Chrome/126.0.0.0 Safari/537.36"_s);
    set("volume",
        QString::number(getSettings()->streamPlayerVolume.getValue()));
    const bool lowLatencyMode = getSettings()->streamPlayerLowLatencyMode;
    QStringList lavfOptions;
    if (getSettings()->streamPlayerLowLatencyStart)
    {
        // Start near the newest part of the stream, not a few parts back.
        // With prefetch, the last two listed parts are still being made, so
        // start at the last finished one: it downloads straight away and
        // gives a cushion, then the reducer trims the delay down.
        const bool prefetch = getSettings()->streamPlayerPrefetch &&
                              (this->platform_ == StreamPlatform::Twitch ||
                               this->platform_ == StreamPlatform::Kick);
        lavfOptions.append(prefetch ? u"live_start_index=-3"_s
                                    : u"live_start_index=-1"_s);
    }
    if (lowLatencyMode)
    {
        // Quicker start-up only. The rest of mpv's low-latency profile (tiny
        // audio buffer, no frame queue, unbuffered reading) made playback
        // choppy, and the cushion below matters more for smoothness.
        set("demuxer-lavf-analyzeduration", u"0.5"_s);
    }
    if (!lavfOptions.isEmpty())
    {
        set("demuxer-lavf-o", lavfOptions.join(u','));
    }
    if (getSettings()->streamPlayerSmoothMotion)
    {
        // Time frames to the monitor's refresh rate and stretch the sound a
        // touch instead, so playback is even and speeding up to catch up
        // doesn't make motion jerky
        set("video-sync", u"display-resample"_s);
        set("interpolation", u"no"_s);
    }
    // After stopping to load, wait for a second of video before playing on,
    // so it doesn't play frame by frame as video trickles in
    set("cache-pause-initial", u"yes"_s);
    set("cache-pause-wait", u"1"_s);

    if (api.initialize(this->mpv_) < 0)
    {
        api.terminateDestroy(this->mpv_);
        this->mpv_ = nullptr;
        this->setStatus(u"The video player couldn't start."_s);
        return;
    }

    this->ticker_.start();
    if (getSettings()->streamPlayerShowChat && !this->embedded_)
    {
        this->chat_->setChecked(true);
    }
    this->startStream();
}

void StreamPlayerWindow::startStream()
{
    if (this->mpv_ == nullptr)
    {
        return;
    }
    switch (this->platform_)
    {
        case StreamPlatform::Kick:
            this->resolveKick();
            return;
        case StreamPlatform::YouTube:
            this->resolveYouTube();
            return;
        case StreamPlatform::TikTok:
            this->resolveTikTok();
            return;
        case StreamPlatform::Bilibili:
            this->resolveBilibili();
            return;
        case StreamPlatform::Twitch:
            break;
    }
    this->setHeaders({});

    const auto generation = ++this->generation_;
    this->setStatus(u"Connecting to "_s + this->login_ + u"..."_s);

    QJsonObject variables{
        {"login", this->login_}, {"isLive", true},       {"isVod", false},
        {"vodID", ""},           {"playerType", "site"},
    };
    const QJsonObject payload{
        {"operationName", "PlaybackAccessToken_Template"},
        {"query",
         "query PlaybackAccessToken_Template($login: String!, $isLive: "
         "Boolean!, $vodID: ID!, $isVod: Boolean!, $playerType: String!) { "
         "streamPlaybackAccessToken(channelName: $login, params: {platform: "
         "\"web\", playerBackend: \"mediaplayer\", playerType: $playerType}) "
         "@include(if: $isLive) { value signature __typename } "
         "videoPlaybackAccessToken(id: $vodID, params: {platform: \"web\", "
         "playerBackend: \"mediaplayer\", playerType: $playerType}) "
         "@include(if: $isVod) { value signature __typename } }"},
        {"variables", variables},
    };

    // With a Twitch device login (Settings > Chillerino), Turbo and
    // subscriptions apply as they would on the site
    const auto auth = MoltorinoAuth::resolveSelectedUserToken(nullptr);
    auto request =
        NetworkRequest(u"https://gql.twitch.tv/gql"_s, NetworkRequestType::Post)
            .caller(this)
            .timeout(15000)
            .json(payload);
    if (auth.hasToken() && !auth.clientId.isEmpty())
    {
        request = std::move(request)
                      .header("Client-Id", auth.clientId)
                      .header("Authorization", u"OAuth "_s + auth.token);
    }
    else
    {
        request = std::move(request).header("Client-Id", WEB_CLIENT_ID);
    }

    std::move(request)
        .onSuccess([this, generation](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            const auto token = result.parseJson()
                                   .value("data")
                                   .toObject()
                                   .value("streamPlaybackAccessToken")
                                   .toObject();
            const auto value = token.value("value").toString();
            const auto signature = token.value("signature").toString();
            if (value.isEmpty() || signature.isEmpty())
            {
                this->retryLater(u"Twitch didn't allow playing "_s +
                                 this->login_ + u". Trying again soon."_s);
                return;
            }
            this->loadPlaylist(value, signature);
        })
        .onError([this, generation](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            this->retryLater(u"Couldn't reach Twitch ("_s +
                             result.formatError() + u"). Trying again soon."_s);
        })
        .execute();
}

void StreamPlayerWindow::loadPlaylist(const QString &token,
                                      const QString &signature)
{
    QUrl url(u"https://usher.ttvnw.net/api/channel/hls/"_s + this->login_ +
             u".m3u8"_s);
    url.setQuery(QUrlQuery{
        {u"player"_s, u"twitchweb"_s},
        {u"p"_s, QString::number(QRandomGenerator::global()->bounded(999999))},
        {u"type"_s, u"any"_s},
        {u"allow_source"_s, u"true"_s},
        {u"allow_audio_only"_s, u"true"_s},
        {u"allow_spectre"_s, u"false"_s},
        {u"fast_bread"_s, u"true"_s},
        {u"playlist_include_framerate"_s, u"true"_s},
        {u"supported_codecs"_s, u"h264"_s},
        {u"sig"_s, signature},
        {u"token"_s, token},
    });

    const auto generation = this->generation_;
    NetworkRequest(url)
        .caller(this)
        .timeout(15000)
        .onSuccess([this, generation](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            // Read the list of qualities
            const auto lines = QString::fromUtf8(result.getData())
                                   .split(u'\n', Qt::SkipEmptyParts);
            QHash<QString, QString> groupNames;
            QVector<Variant> variants;
            QString pendingGroup;
            for (const auto &raw : lines)
            {
                const auto line = raw.trimmed();
                if (line.startsWith(u"#EXT-X-MEDIA:"_s))
                {
                    groupNames.insert(attribute(line, u"GROUP-ID"_s),
                                      attribute(line, u"NAME"_s));
                }
                else if (line.startsWith(u"#EXT-X-STREAM-INF:"_s))
                {
                    pendingGroup = attribute(line, u"VIDEO"_s);
                }
                else if (!line.startsWith(u'#') && !pendingGroup.isNull())
                {
                    const auto name =
                        groupNames.value(pendingGroup, pendingGroup);
                    variants.push_back({
                        .name =
                            name == u"audio_only"_s ? u"Audio only"_s : name,
                        .group = pendingGroup,
                        .url = line,
                    });
                    pendingGroup = QString();
                }
            }
            if (variants.isEmpty())
            {
                this->retryLater(this->login_ +
                                 u" isn't live right now. Checking again "
                                 u"every 20 seconds."_s);
                return;
            }
            this->setVariants(std::move(variants));
        })
        .onError([this, generation](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            if (result.status().value_or(0) == 404)
            {
                this->retryLater(this->login_ +
                                 u" isn't live right now. Checking again "
                                 u"every 20 seconds."_s);
                return;
            }
            this->retryLater(u"Couldn't load the stream ("_s +
                             result.formatError() + u"). Trying again soon."_s);
        })
        .execute();
}

void StreamPlayerWindow::setVariants(QVector<Variant> variants)
{
    {
        {
            this->variants_ = std::move(variants);
            this->quality_->clear();
            for (const auto &variant : std::as_const(this->variants_))
            {
                this->quality_->addItem(variant.name);
            }

            // Pick the saved quality, or the closest one below it
            const auto wanted = getSettings()->streamPlayerQuality.getValue();
            int chosen = 0;
            if (wanted == u"audio"_s)
            {
                for (int i = 0; i < this->variants_.size(); ++i)
                {
                    if (this->variants_.at(i).group == u"audio_only"_s)
                    {
                        chosen = i;
                    }
                }
            }
            else if (wanted != u"source"_s)
            {
                const int wantedHeight =
                    wanted.left(wanted.indexOf(u'p')).toInt();
                int bestHeight = -1;
                for (int i = 0; i < this->variants_.size(); ++i)
                {
                    const auto &name = this->variants_.at(i).name;
                    const int height = name.left(name.indexOf(u'p')).toInt();
                    if (height > 0 && height <= wantedHeight &&
                        height > bestHeight)
                    {
                        bestHeight = height;
                        chosen = i;
                    }
                }
            }
            this->playVariant(chosen);
        }
    }
}

void StreamPlayerWindow::setHeaders(const QString &headers)
{
    if (this->mpv_ != nullptr)
    {
        mpv().setOptionString(this->mpv_, "http-header-fields",
                              headers.toUtf8().constData());
    }
}

void StreamPlayerWindow::loadVariants(const QUrl &url)
{
    const auto generation = this->generation_;
    NetworkRequest(url)
        .caller(this)
        .timeout(15000)
        .header("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                              "AppleWebKit/537.36 (KHTML, like Gecko) "
                              "Chrome/131.0.0.0 Safari/537.36")
        .onSuccess([this, generation, url](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            const auto lines = QString::fromUtf8(result.getData())
                                   .split(u'\n', Qt::SkipEmptyParts);
            QHash<QString, QString> groupNames;
            QVector<Variant> variants;
            QString pending;
            bool hasPending = false;
            for (const auto &raw : lines)
            {
                const auto line = raw.trimmed();
                if (line.startsWith(u"#EXT-X-MEDIA:"_s) &&
                    attribute(line, u"TYPE"_s) == u"VIDEO"_s)
                {
                    groupNames.insert(attribute(line, u"GROUP-ID"_s),
                                      attribute(line, u"NAME"_s));
                }
                else if (line.startsWith(u"#EXT-X-STREAM-INF:"_s))
                {
                    hasPending = true;
                    pending = groupNames.value(attribute(line, u"VIDEO"_s));
                    if (pending.isEmpty())
                    {
                        const auto resolution =
                            attribute(line, u"RESOLUTION"_s);
                        const auto height =
                            resolution.section(u'x', 1, 1).toInt();
                        const auto fps = static_cast<int>(std::round(
                            attribute(line, u"FRAME-RATE"_s).toDouble()));
                        if (height > 0)
                        {
                            pending = QString::number(height) + u'p';
                            if (fps > 30)
                            {
                                pending += QString::number(fps);
                            }
                        }
                        else if (attribute(line, u"CODECS"_s)
                                     .startsWith(u"mp4a"_s))
                        {
                            pending = u"Audio only"_s;
                        }
                    }
                }
                else if (!line.startsWith(u'#') && hasPending)
                {
                    hasPending = false;
                    auto name = pending.isEmpty()
                                    ? u"Quality %1"_s.arg(variants.size() + 1)
                                    : pending;
                    variants.push_back({
                        .name = name,
                        .group =
                            name == u"Audio only"_s ? u"audio_only"_s : name,
                        .url = url.resolved(QUrl(line)).toString(),
                    });
                }
            }
            if (variants.isEmpty())
            {
                // Not a list of qualities: play it as it is
                variants.push_back({
                    .name = u"Auto"_s,
                    .group = u"auto"_s,
                    .url = url.toString(),
                });
            }
            // Best first, like Twitch's list
            std::stable_sort(
                variants.begin(), variants.end(),
                [](const Variant &a, const Variant &b) {
                    return a.name.left(a.name.indexOf(u'p')).toInt() >
                           b.name.left(b.name.indexOf(u'p')).toInt();
                });
            // Same height twice (different bitrates): keep the first
            QVector<Variant> unique;
            for (const auto &variant : variants)
            {
                if (std::ranges::none_of(unique, [&](const Variant &v) {
                        return v.name == variant.name;
                    }))
                {
                    unique.push_back(variant);
                }
            }
            this->setVariants(std::move(unique));
        })
        .onError([this, generation](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            this->retryLater(u"Couldn't load the stream ("_s +
                             result.formatError() + u"). Trying again soon."_s);
        })
        .execute();
}

void StreamPlayerWindow::resolveKick()
{
    const auto generation = ++this->generation_;
    this->setHeaders({});
    this->setStatus(u"Connecting to "_s + this->login_ + u" on Kick..."_s);
    KickApi::privateChannelInfo(this->login_, [self = QPointer(this),
                                               generation](const auto &result) {
        if (!self || generation != self->generation_)
        {
            return;
        }
        if (!result)
        {
            self->retryLater(u"Couldn't reach Kick ("_s + result.error() +
                             u"). Trying again soon."_s);
            return;
        }
        if (!result->isLive.value_or(false) || result->playbackUrl.isEmpty())
        {
            self->retryLater(self->login_ +
                             u" isn't live on Kick right now. Checking "
                             u"again every 20 seconds."_s);
            return;
        }
        self->loadVariants(QUrl(result->playbackUrl));
    });
}

void StreamPlayerWindow::resolveYouTube()
{
    const auto generation = ++this->generation_;
    this->setHeaders({});
    if (!this->source_)
    {
        this->source_ =
            getApp()->getYouTubeChatServer()->getOrCreate(this->login_);
    }
    auto *channel = dynamic_cast<YouTubeChannel *>(this->source_.get());
    const auto videoID = channel ? channel->videoID() : QString{};
    if (videoID.isEmpty())
    {
        this->setStatus(u"Waiting for "_s + this->login_ +
                        u" to be live on YouTube..."_s);
        this->retry_.start(5000);
        return;
    }
    this->setStatus(u"Connecting to YouTube..."_s);

    // The iOS app's client gets a plain HLS link for live streams
    const QJsonObject payload{
        {"videoId", videoID},
        {"context",
         QJsonObject{
             {"client",
              QJsonObject{
                  {"clientName", "IOS"},
                  {"clientVersion", "20.10.4"},
                  {"deviceMake", "Apple"},
                  {"deviceModel", "iPhone16,2"},
                  {"osName", "iPhone"},
                  {"osVersion", "18.3.2.22D82"},
                  {"hl", "en"},
              }},
         }},
    };
    NetworkRequest(
        u"https://www.youtube.com/youtubei/v1/player?prettyPrint=false"_s,
        NetworkRequestType::Post)
        .caller(this)
        .timeout(15000)
        .header("User-Agent", "com.google.ios.youtube/20.10.4 (iPhone16,2; U; "
                              "CPU iOS 18_3_2 like Mac OS X;)")
        .header("X-Youtube-Client-Name", "5")
        .header("X-Youtube-Client-Version", "20.10.4")
        .json(payload)
        .onSuccess([this, generation, videoID](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            const auto json = result.parseJson();
            const auto hls =
                json["streamingData"_L1]["hlsManifestUrl"_L1].toString();
            if (hls.isEmpty())
            {
                const auto reason =
                    json["playabilityStatus"_L1]["reason"_L1].toString();
                this->playYouTubeWithYtdlp(
                    videoID, reason.isEmpty()
                                 ? u"YouTube didn't give a live stream link."_s
                                 : u"YouTube: "_s + reason);
                return;
            }
            this->loadVariants(QUrl(hls));
        })
        .onError([this, generation, videoID](const NetworkResult &result) {
            if (generation == this->generation_)
            {
                this->playYouTubeWithYtdlp(
                    videoID, u"Couldn't get the stream from YouTube ("_s +
                                 result.formatError() + u")."_s);
            }
        })
        .execute();
}

void StreamPlayerWindow::playYouTubeWithYtdlp(const QString &videoID,
                                              const QString &why)
{
    if (ytdlpPath().isEmpty())
    {
        this->retryLater(
            why +
            u" Put yt-dlp.exe (from github.com/yt-dlp/yt-dlp/releases) next "
            u"to Chillerino.exe and reopen the player to use it instead. "
            u"Trying again soon."_s);
        return;
    }
    const auto url = u"ytdl://https://www.youtube.com/watch?v="_s + videoID;
    QVector<Variant> variants;
    const QList<std::pair<QString, QString>> formats{
        {u"Best"_s, u"bestvideo+bestaudio/best"_s},
        {u"1080p"_s,
         u"bestvideo[height<=?1080]+bestaudio/best[height<=?1080]"_s},
        {u"720p"_s, u"bestvideo[height<=?720]+bestaudio/best[height<=?720]"_s},
        {u"480p"_s, u"bestvideo[height<=?480]+bestaudio/best[height<=?480]"_s},
        {u"360p"_s, u"bestvideo[height<=?360]+bestaudio/best[height<=?360]"_s},
        {u"Audio only"_s, u"bestaudio/worst"_s},
    };
    for (const auto &[name, format] : formats)
    {
        variants.push_back({
            .name = name,
            .group = name == u"Audio only"_s ? u"audio_only"_s : name,
            .url = url,
            .ytdlFormat = format,
        });
    }
    this->setVariants(std::move(variants));
}

void StreamPlayerWindow::resolveTikTok()
{
    const auto generation = ++this->generation_;
    this->setHeaders({});
    if (!this->source_)
    {
        this->source_ =
            getApp()->getTikTokChatServer()->getOrCreate(this->login_);
    }
    auto *channel = dynamic_cast<TikTokChannel *>(this->source_.get());
    const auto roomID = channel ? channel->room().id : QString{};
    if (roomID.isEmpty() || !channel->isLive())
    {
        this->setStatus(u"Waiting for @"_s + this->login_ +
                        u" to be live on TikTok..."_s);
        this->retry_.start(5000);
        return;
    }
    this->setStatus(u"Connecting to TikTok..."_s);
    NetworkRequest(
        QUrl(
            u"https://webcast.tiktok.com/webcast/room/info/?aid=1988&room_id="_s +
            roomID))
        .caller(this)
        .timeout(15000)
        .header("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                              "AppleWebKit/537.36 (KHTML, like Gecko) "
                              "Chrome/131.0.0.0 Safari/537.36")
        .onSuccess([this, generation](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            const auto stream =
                result.parseJson()["data"_L1]["stream_url"_L1].toObject();
            QVector<Variant> variants;
            // Every quality TikTok offers, from the player's own data
            const auto sdk =
                QJsonDocument::fromJson(stream["live_core_sdk_data"_L1]
                                              ["pull_data"_L1]["stream_data"_L1]
                                                  .toString()
                                                  .toUtf8())
                    .object()["data"_L1]
                    .toObject();
            static const QStringList order{u"origin"_s, u"uhd"_s, u"hd"_s,
                                           u"sd"_s,     u"ld"_s,  u"ao"_s};
            static const QHash<QString, QString> names{
                {u"origin"_s, u"Source"_s}, {u"uhd"_s, u"1080p"_s},
                {u"hd"_s, u"720p"_s},       {u"sd"_s, u"480p"_s},
                {u"ld"_s, u"360p"_s},       {u"ao"_s, u"Audio only"_s},
            };
            for (const auto &key : order)
            {
                const auto main = sdk[key]["main"_L1].toObject();
                auto link = main["hls"_L1].toString();
                if (link.isEmpty())
                {
                    link = main["flv"_L1].toString();
                }
                if (!link.isEmpty())
                {
                    variants.push_back({
                        .name = names.value(key),
                        .group = key == u"ao"_s ? u"audio_only"_s : key,
                        .url = link,
                    });
                }
            }
            if (variants.isEmpty())
            {
                auto link = stream["hls_pull_url"_L1].toString();
                if (link.isEmpty())
                {
                    const auto flv = stream["flv_pull_url"_L1].toObject();
                    for (const auto &key :
                         {"FULL_HD1"_L1, "HD1"_L1, "SD1"_L1, "SD2"_L1})
                    {
                        if (link.isEmpty())
                        {
                            link = flv[key].toString();
                        }
                    }
                }
                if (!link.isEmpty())
                {
                    variants.push_back(
                        {.name = u"Auto"_s, .group = u"auto"_s, .url = link});
                }
            }
            if (variants.isEmpty())
            {
                this->retryLater(u"TikTok didn't give a stream link. Trying "
                                 u"again soon."_s);
                return;
            }
            this->setVariants(std::move(variants));
        })
        .onError([this, generation](const NetworkResult &result) {
            if (generation == this->generation_)
            {
                this->retryLater(u"Couldn't reach TikTok ("_s +
                                 result.formatError() +
                                 u"). Trying again soon."_s);
            }
        })
        .execute();
}

void StreamPlayerWindow::resolveBilibili()
{
    const auto generation = ++this->generation_;
    // Bilibili's video servers refuse requests from other sites
    this->setHeaders(u"Referer: https://live.bilibili.com/"_s);
    this->setStatus(u"Connecting to Bilibili room "_s + this->login_ +
                    u"..."_s);
    QUrl url(
        u"https://api.live.bilibili.com/xlive/web-room/v2/index/getRoomPlayInfo"_s);
    url.setQuery(QUrlQuery{
        {u"room_id"_s, this->login_},
        {u"protocol"_s, u"0,1"_s},
        {u"format"_s, u"0,1,2"_s},
        {u"codec"_s, u"0"_s},
        {u"qn"_s, u"10000"_s},
        {u"platform"_s, u"web"_s},
        {u"ptype"_s, u"8"_s},
    });
    NetworkRequest(url)
        .manualCookies()
        .caller(this)
        .timeout(15000)
        .header("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                              "AppleWebKit/537.36 (KHTML, like Gecko) "
                              "Chrome/131.0.0.0 Safari/537.36")
        .header("Referer", "https://live.bilibili.com/")
        .onSuccess([this, generation](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            const auto data = result.parseJson()["data"_L1].toObject();
            if (data["live_status"_L1].toInt() != 1)
            {
                this->retryLater(u"Bilibili room "_s + this->login_ +
                                 u" isn't live right now. Checking again "
                                 u"every 20 seconds."_s);
                return;
            }
            const auto playurl =
                data["playurl_info"_L1]["playurl"_L1].toObject();
            QHash<int, QString> qualityNames;
            for (const auto &item : playurl["g_qn_desc"_L1].toArray())
            {
                qualityNames.insert(item["qn"_L1].toInt(),
                                    item["desc"_L1].toString());
            }
            // FLV first: Bilibili's HLS lists for anonymous viewers often
            // stop after a segment, which ends playback
            QString link;
            QString name;
            for (const auto &protocol : {u"http_stream"_s, u"http_hls"_s})
            {
                for (const auto &stream : playurl["stream"_L1].toArray())
                {
                    if (!link.isEmpty() ||
                        stream["protocol_name"_L1].toString() != protocol)
                    {
                        continue;
                    }
                    for (const auto &format : stream["format"_L1].toArray())
                    {
                        for (const auto &codec : format["codec"_L1].toArray())
                        {
                            const auto infos = codec["url_info"_L1].toArray();
                            if (!link.isEmpty() || infos.isEmpty() ||
                                codec["codec_name"_L1].toString() != u"avc")
                            {
                                continue;
                            }
                            const auto info = infos.at(0).toObject();
                            link = info["host"_L1].toString() +
                                   codec["base_url"_L1].toString() +
                                   info["extra"_L1].toString();
                            name = qualityNames.value(
                                codec["current_qn"_L1].toInt(), u"Source"_s);
                        }
                    }
                }
            }
            if (link.isEmpty())
            {
                this->retryLater(u"Bilibili didn't give a stream link. Trying "
                                 u"again soon."_s);
                return;
            }
            this->setVariants({{.name = name, .group = name, .url = link}});
        })
        .onError([this, generation](const NetworkResult &result) {
            if (generation == this->generation_)
            {
                this->retryLater(u"Couldn't reach Bilibili ("_s +
                                 result.formatError() +
                                 u"). Trying again soon."_s);
            }
        })
        .execute();
}

void StreamPlayerWindow::playVariant(int index)
{
    if (this->mpv_ == nullptr || index < 0 || index >= this->variants_.size())
    {
        return;
    }
    this->currentVariant_ = index;
    this->quality_->setCurrentIndex(index);
    if (const auto &format = this->variants_.at(index).ytdlFormat;
        !format.isEmpty())
    {
        mpv().setOptionString(this->mpv_, "ytdl-format",
                              format.toUtf8().constData());
    }
    this->catchingUp_ = false;
    this->currentSpeed_ = 1.0;
    this->rebuilding_ = false;
    this->setDouble("speed", 1.0);

    // Twitch and Kick: the playlist goes through the low-latency rewriter
    auto url = this->variants_.at(index).url;
    this->usingProxy_ = false;
    if ((this->platform_ == StreamPlatform::Twitch ||
         this->platform_ == StreamPlatform::Kick) &&
        this->variants_.at(index).ytdlFormat.isEmpty() &&
        url.contains(u".m3u8"_s))
    {
        if (this->proxy_ == nullptr)
        {
            this->proxy_ = new LowLatencyHlsProxy(this);
        }
        const auto local = this->proxy_->start(
            QUrl(url), getSettings()->streamPlayerPrefetch.getValue(),
            this->platform_ == StreamPlatform::Twitch &&
                getSettings()->streamPlayerSkipAds.getValue());
        if (!local.isEmpty())
        {
            url = local;
            this->usingProxy_ = true;
        }
    }
    else if (this->proxy_ != nullptr)
    {
        this->proxy_->stop();
    }
    this->command({u"loadfile"_s, url});
    this->setFlag("pause", false);
    this->pause_->setText(u"Pause"_s);
    this->setStatus(u"Loading "_s + this->variants_.at(index).name + u"..."_s);
}

void StreamPlayerWindow::retryLater(const QString &status)
{
    this->setStatus(status);
    this->retry_.start(RETRY_MS);
}

void StreamPlayerWindow::tick()
{
    this->handleEvents();
    if (this->mpv_ == nullptr || this->currentVariant_ < 0)
    {
        return;
    }

    const auto buffered = this->getDouble("demuxer-cache-duration", -1);
    // Notice when playback picks up again after stopping to load, so it can
    // jump back to live instead of staying behind
    const bool stalled = this->getFlag("paused-for-cache");
    if (this->wasStalled_ && !stalled)
    {
        this->stallRecovery_.start();
    }
    this->wasStalled_ = stalled;
    auto delay = buffered >= 0 ? this->currentDelay(buffered) : std::nullopt;

    // Ad breaks: say so, don't speed through them, and jump back to live
    // once they're over
    std::optional<LowLatencyHlsProxy::AdState> ad;
    if (this->usingProxy_ && this->proxy_ != nullptr)
    {
        // Leaving ads out means waiting for live video to come back;
        // otherwise the ad shows when the player gets to it
        ad = this->proxy_->adAt(
            this->proxy_->skipsAds() ? 0.0 : this->lastGoodDelay_);
    }
    const bool inAd = ad.has_value();
    if (!inAd && delay)
    {
        this->lastGoodDelay_ = *delay;
    }
    if (this->wasInAd_ && !inAd)
    {
        this->stallRecovery_.start();
    }
    this->wasInAd_ = inAd;
    if (inAd)
    {
        const int left = std::max(0, int(std::ceil(ad->secondsLeft)));
        const auto clock =
            u"%1:%2"_s.arg(left / 60).arg(left % 60, 2, 10, QChar(u'0'));
        this->setStatus(this->proxy_->skipsAds()
                            ? u"Ad break: the stream comes back in about "_s +
                                  clock
                            : u"Ad break · "_s + clock + u" left"_s);
        this->adStatusShown_ = true;
        // The ad's time stamps would throw the delay off
        delay = std::nullopt;
    }
    else if (this->adStatusShown_)
    {
        this->adStatusShown_ = false;
        this->setStatus({});
    }

    if (buffered >= 0)
    {
        this->reduceLatency(buffered, delay, inAd);
    }

    // Look for captions every couple of seconds
    if (++this->captionCheckTicks_ >= 8)
    {
        this->captionCheckTicks_ = 0;
        this->checkCaptions();
    }

    if (getSettings()->streamPlayerShowStats && buffered >= 0)
    {
        if (delay)
        {
            this->stats_->setText(
                u"Delay %1s · Buffer %2s · %3x%4"_s.arg(*delay, 0, 'f', 1)
                    .arg(buffered, 0, 'f', 1)
                    .arg(this->currentSpeed_, 0, 'f', 2)
                    .arg(this->proxy_ != nullptr &&
                                 this->proxy_->hasPrefetch() &&
                                 getSettings()->streamPlayerPrefetch
                             ? u" · LL"_s
                             : QString()));
            this->stats_->setToolTip(QString::fromUtf8(
                "Delay: roughly how far behind live you are, worked out "
                "from the stream's time stamps. Twitch's 'latency to "
                "broadcaster' also counts the streamer's upload, so it "
                "can be up to a second more.\n"
                "Buffer: seconds of video waiting to be played.\n"
                "Speed: the latency reducer plays slightly faster while "
                "you're behind your target delay.\n"
                "LL: the stream's low-latency parts are being played as "
                "they're made."));
        }
        else
        {
            this->stats_->setText(u"Buffer %1s · %2x"_s.arg(buffered, 0, 'f', 1)
                                      .arg(this->currentSpeed_, 0, 'f', 2));
            this->stats_->setToolTip(
                u"How many seconds of video are waiting to be played, and the "
                u"current playback speed. The latency reducer speeds playback "
                u"up a little while the buffer is above your target."_s);
        }
    }
    else
    {
        this->stats_->clear();
    }
}

void StreamPlayerWindow::checkCaptions()
{
    auto &api = mpv();
    if (this->mpv_ == nullptr || api.freeFn == nullptr)
    {
        return;
    }
    std::int64_t count = 0;
    if (api.getProperty(this->mpv_, "track-list/count", MPV_FORMAT_INT64,
                        &count) < 0)
    {
        return;
    }
    int found = -1;
    for (std::int64_t i = 0; i < count && found < 0; ++i)
    {
        const auto prefix = u"track-list/%1/"_s.arg(i).toUtf8();
        char *type = nullptr;
        if (api.getProperty(this->mpv_, (prefix + "type").constData(),
                            MPV_FORMAT_STRING, &type) < 0 ||
            type == nullptr)
        {
            continue;
        }
        const bool isSub = qstrcmp(type, "sub") == 0;
        api.freeFn(type);
        std::int64_t id = -1;
        if (isSub && api.getProperty(this->mpv_, (prefix + "id").constData(),
                                     MPV_FORMAT_INT64, &id) >= 0)
        {
            found = static_cast<int>(id);
        }
    }
    const bool changed = found != this->captionTrack_;
    this->captionTrack_ = found;
    this->captions_->setEnabled(found >= 0);
    this->captions_->setToolTip(found >= 0 ? u"Captions"_s
                                           : u"This stream has no captions"_s);
    if (changed)
    {
        this->applyCaptions();
    }
}

void StreamPlayerWindow::applyCaptions()
{
    if (this->mpv_ == nullptr)
    {
        return;
    }
    const bool on = this->captions_->isChecked() && this->captionTrack_ >= 0;
    if (on)
    {
        mpv().setOptionString(
            this->mpv_, "sid",
            QByteArray::number(this->captionTrack_).constData());
    }
    this->setFlag("sub-visibility", on);
}

std::shared_ptr<Channel> StreamPlayerWindow::chatChannel()
{
    if (this->chatChannel_)
    {
        return this->chatChannel_;
    }
    switch (this->platform_)
    {
        case StreamPlatform::Twitch:
            this->chatChannel_ =
                getApp()->getTwitch()->getOrAddChannel(this->login_);
            break;
        case StreamPlatform::Kick:
            this->chatChannel_ =
                getApp()->getKickChatServer()->getOrCreate(this->login_);
            break;
        case StreamPlatform::YouTube:
            this->chatChannel_ =
                this->source_ ? this->source_
                              : getApp()->getYouTubeChatServer()->getOrCreate(
                                    this->login_);
            break;
        case StreamPlatform::TikTok:
            this->chatChannel_ =
                this->source_ ? this->source_
                              : getApp()->getTikTokChatServer()->getOrCreate(
                                    this->login_);
            break;
        case StreamPlatform::Bilibili:
            this->chatChannel_ = BilibiliChannel::getOrCreate(this->login_);
            break;
    }
    return this->chatChannel_;
}

void StreamPlayerWindow::setChatVisible(bool visible)
{
    if (visible && this->chatView_ == nullptr)
    {
        auto *split = new Split(this->splitter_);
        split->setChannel(IndirectChannel(this->chatChannel()));
        split->setMinimumWidth(200);
        this->chatView_ = split;
        this->splitter_->addWidget(split);
        // Closing the split from its own menu turns the chat button off
        QObject::connect(split, &QObject::destroyed, this, [this] {
            this->chat_->setChecked(false);
        });
        this->splitter_->setStretchFactor(1, 0);
    }
    if (this->chatView_ == nullptr)
    {
        return;
    }
    this->chatView_->setVisible(visible);
    if (visible)
    {
        const auto chatWidth = std::clamp(
            getSettings()->streamPlayerChatWidth.getValue(), 200, 800);
        const auto total = this->splitter_->width();
        if (total > chatWidth + 200)
        {
            this->splitter_->setSizes({total - chatWidth, chatWidth});
        }
        else
        {
            this->resize(this->width() + chatWidth, this->height());
        }
    }
}

void StreamPlayerWindow::handleEvents()
{
    if (this->mpv_ == nullptr)
    {
        return;
    }
    auto &api = mpv();
    while (true)
    {
        auto *event = api.waitEvent(this->mpv_, 0);
        if (event == nullptr || event->eventId == MPV_EVENT_NONE)
        {
            return;
        }
        switch (event->eventId)
        {
            case MPV_EVENT_FILE_LOADED:
                this->setStatus({});
                break;
            case MPV_EVENT_END_FILE: {
                const auto *endFile =
                    static_cast<const MpvEventEndFile *>(event->data);
                if (endFile != nullptr &&
                    (endFile->reason == MPV_END_FILE_REASON_EOF ||
                     endFile->reason == MPV_END_FILE_REASON_ERROR))
                {
                    // The stream ended, dropped or the link expired
                    this->currentVariant_ = -1;
                    this->retryLater(u"The stream stopped. Reconnecting..."_s);
                    this->retry_.start(3000);
                }
                break;
            }
            case MPV_EVENT_SHUTDOWN:
                return;
            default:
                break;
        }
    }
}

std::optional<double> StreamPlayerWindow::currentDelay(double buffered) const
{
    if (!this->usingProxy_ || this->proxy_ == nullptr)
    {
        return std::nullopt;
    }
    const auto edgeAge = this->proxy_->liveEdgeAge();
    if (!edgeAge)
    {
        return std::nullopt;
    }
    return buffered + *edgeAge;
}

void StreamPlayerWindow::reduceLatency(double buffered,
                                       std::optional<double> delay, bool hold)
{
    auto *settings = getSettings();
    if (hold || !settings->streamPlayerLatencyReducer ||
        this->pause_->text() != u"Pause"_s)
    {
        if (this->currentSpeed_ != 1.0)
        {
            this->currentSpeed_ = 1.0;
            this->setDouble("speed", 1.0);
        }
        this->catchingUp_ = false;
        this->rebuilding_ = false;
        return;
    }

    const auto targetBuffer =
        settingNumber(settings->streamPlayerTargetBuffer, 1.5);
    const auto maxSpeed = std::clamp(
        settingNumber(settings->streamPlayerMaxSpeed, 1.10), 1.01, 2.0);
    const auto jumpBehind = settingNumber(settings->streamPlayerJumpBehind, 10);

    // With time stamps, aim for a delay behind live; otherwise for a buffer
    // size. Either way, only buffered video can be skipped or sped through,
    // and a little is always kept so it doesn't stop to load.
    const bool useDelay = delay.has_value();
    const double goal =
        useDelay ? std::max(0.5, settingNumber(
                                     settings->streamPlayerTargetDelay, 2.0))
                 : targetBuffer;
    const double behind = useDelay ? *delay : buffered;
    // Video kept ready so playback stays smooth: playing right at the live
    // edge with almost nothing buffered makes it choppy
    constexpr double keepBuffered = 1.0;
    const double spare =
        useDelay ? buffered - keepBuffered : buffered - targetBuffer;

    // Too little ready: play a touch slower (the sound stays normal) until
    // the cushion is back
    if (useDelay)
    {
        if (!this->rebuilding_ && buffered < keepBuffered * 0.6)
        {
            this->rebuilding_ = true;
        }
        else if (this->rebuilding_ && buffered >= keepBuffered)
        {
            this->rebuilding_ = false;
        }
    }
    else
    {
        this->rebuilding_ = false;
    }
    if (this->rebuilding_)
    {
        this->catchingUp_ = false;
        this->applySpeed(0.97);
        return;
    }

    // Far behind, or just picked up after stopping to load: skip ahead
    const bool recovering =
        this->stallRecovery_.isValid() && this->stallRecovery_.elapsed() < 4000;
    const bool farBehind = jumpBehind > 0 && behind > jumpBehind;
    const bool afterStall = recovering && behind > goal + 1.0;
    const int cooldown = recovering ? 1500 : 5000;
    if ((farBehind || afterStall) && spare > 0.5 &&
        (!this->lastJump_.isValid() || this->lastJump_.elapsed() > cooldown))
    {
        const double skip = std::min(spare, behind - goal);
        this->command(
            {u"seek"_s, QString::number(skip, 'f', 2), u"relative"_s});
        this->lastJump_.start();
        this->catchingUp_ = false;
        return;
    }

    // Start catching up a little above the goal, stop once it's reached (or
    // the buffer runs low), so the speed doesn't flick on and off
    if (!this->catchingUp_ && behind > goal + 0.5 && spare > 0.3)
    {
        this->catchingUp_ = true;
    }
    else if (this->catchingUp_ && (behind <= goal || spare <= 0))
    {
        this->catchingUp_ = false;
    }

    double speed = 1.0;
    if (this->catchingUp_)
    {
        // A little faster the further behind it is
        speed = std::clamp(1.03 + (behind - goal) * 0.03, 1.02, maxSpeed);
    }
    this->applySpeed(speed);
}

void StreamPlayerWindow::applySpeed(double target)
{
    // Ease into speed changes, so they're hard to notice
    constexpr double step = 0.01;
    const double next = this->currentSpeed_ +
                        std::clamp(target - this->currentSpeed_, -step, step);
    if (std::abs(next - this->currentSpeed_) >= 0.001)
    {
        this->currentSpeed_ = next;
        this->setDouble("speed", next);
    }
}

void StreamPlayerWindow::takeScreenshot()
{
    if (this->mpv_ == nullptr)
    {
        return;
    }
    auto folder =
        QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (folder.isEmpty())
    {
        folder = QDir::homePath();
    }
    QDir dir(folder);
    if (!dir.mkpath(u"Chillerino"_s) || !dir.cd(u"Chillerino"_s))
    {
        this->setStatus(u"Couldn't make the screenshots folder."_s);
        return;
    }

    // "channel 2026-12-13 12-30-05.png", with anything a file name can't
    // hold taken out
    auto name = this->login_;
    static const QRegularExpression unsafe(u"[^\\w.-]+"_s);
    name.replace(unsafe, u"_"_s);
    if (name.isEmpty())
    {
        name = u"stream"_s;
    }
    auto path = dir.filePath(
        name + u' ' +
        QDateTime::currentDateTime().toString(u"yyyy-MM-dd HH-mm-ss"_s) +
        u".png"_s);
    for (int i = 2; QFileInfo::exists(path); ++i)
    {
        path = dir.filePath(
            name + u' ' +
            QDateTime::currentDateTime().toString(u"yyyy-MM-dd HH-mm-ss"_s) +
            u" ("_s + QString::number(i) + u").png"_s);
    }

    // The video frame alone, without subtitles or anything else on top
    this->command(
        {u"screenshot-to-file"_s, QDir::toNativeSeparators(path), u"video"_s});

    QImage image(path);
    if (image.isNull())
    {
        this->setStatus(
            u"Couldn't take a screenshot. Is the stream playing?"_s);
        QTimer::singleShot(4000, this, [this] {
            if (this->status_->text().startsWith(u"Couldn't take"_s))
            {
                this->setStatus({});
            }
        });
        return;
    }
    QGuiApplication::clipboard()->setImage(image);
    const auto message = u"Screenshot saved to "_s +
                         QDir::toNativeSeparators(path) +
                         u" and copied to the clipboard."_s;
    this->setStatus(message);
    QTimer::singleShot(4000, this, [this, message] {
        if (this->status_->text() == message)
        {
            this->setStatus({});
        }
    });
}

void StreamPlayerWindow::setStatus(const QString &text)
{
    this->status_->setText(text);
    this->status_->setVisible(!text.isEmpty());
}

void StreamPlayerWindow::applyAlwaysOnTop()
{
    if (this->embedded_)
    {
        return;
    }
#ifdef Q_OS_WIN
    // Changed through Windows directly: changing Qt's window flags would
    // rebuild the window and cut off the video
    ::SetWindowPos(reinterpret_cast<HWND>(this->winId()),
                   this->onTop_->isChecked() ? HWND_TOPMOST : HWND_NOTOPMOST, 0,
                   0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
#endif
}

void StreamPlayerWindow::command(const QStringList &args)
{
    if (this->mpv_ == nullptr)
    {
        return;
    }
    std::vector<QByteArray> storage;
    storage.reserve(args.size());
    std::vector<const char *> pointers;
    for (const auto &arg : args)
    {
        storage.push_back(arg.toUtf8());
        pointers.push_back(storage.back().constData());
    }
    pointers.push_back(nullptr);
    mpv().commandFn(this->mpv_, pointers.data());
}

void StreamPlayerWindow::setFlag(const char *name, bool value)
{
    if (this->mpv_ == nullptr)
    {
        return;
    }
    int flag = value ? 1 : 0;
    mpv().setProperty(this->mpv_, name, MPV_FORMAT_FLAG, &flag);
}

void StreamPlayerWindow::setDouble(const char *name, double value)
{
    if (this->mpv_ == nullptr)
    {
        return;
    }
    mpv().setProperty(this->mpv_, name, MPV_FORMAT_DOUBLE, &value);
}

bool StreamPlayerWindow::getFlag(const char *name) const
{
    if (this->mpv_ == nullptr)
    {
        return false;
    }
    int value = 0;
    if (mpv().getProperty(this->mpv_, name, MPV_FORMAT_FLAG, &value) < 0)
    {
        return false;
    }
    return value != 0;
}

double StreamPlayerWindow::getDouble(const char *name, double fallback) const
{
    if (this->mpv_ == nullptr)
    {
        return fallback;
    }
    double value = 0;
    if (mpv().getProperty(this->mpv_, name, MPV_FORMAT_DOUBLE, &value) < 0)
    {
        return fallback;
    }
    return value;
}

namespace commands {

QString openStreamPlayer(const CommandContext &ctx)
{
    QString login;
    if (ctx.words.size() >= 2)
    {
        // Other platforms: a link, or platform:name
        const auto arg = ctx.words.at(1).trimmed();
        static const QRegularExpression kick(
            uR"re(^(?:kick:|(?:https?://)?(?:www\.)?kick\.com/)([A-Za-z0-9_-]+))re"_s,
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression tiktok(
            uR"re(^(?:tiktok:@?|(?:https?://)?(?:www\.)?tiktok\.com/@)([A-Za-z0-9_.]+))re"_s,
            QRegularExpression::CaseInsensitiveOption);
        static const QRegularExpression youtube(
            uR"re(^(?:youtube:|(?=(?:https?://)?(?:www\.|m\.)?(?:youtube\.com|youtu\.be)/))(.+)$)re"_s,
            QRegularExpression::CaseInsensitiveOption);
        if (auto m = kick.match(arg); m.hasMatch())
        {
            StreamPlayerWindow::showFor(StreamPlatform::Kick, m.captured(1));
            return {};
        }
        if (auto m = tiktok.match(arg); m.hasMatch())
        {
            StreamPlayerWindow::showFor(StreamPlatform::TikTok, m.captured(1));
            return {};
        }
        if (auto m = youtube.match(arg); m.hasMatch())
        {
            StreamPlayerWindow::showFor(StreamPlatform::YouTube, m.captured(1));
            return {};
        }
        if (arg.startsWith(u"bilibili:"_s, Qt::CaseInsensitive) ||
            arg.contains(u"live.bilibili.com"_s, Qt::CaseInsensitive))
        {
            const auto room = BilibiliChannel::normalizeRoom(arg);
            if (!room.isEmpty())
            {
                StreamPlayerWindow::showFor(StreamPlatform::Bilibili, room);
                return {};
            }
        }

        login = ctx.words.at(1);
        stripChannelName(login);
        while (login.startsWith(u'@'))
        {
            login.remove(0, 1);
        }
    }
    else if (ctx.twitchChannel != nullptr)
    {
        login = ctx.twitchChannel->getName();
    }
    else if (ctx.channel && StreamPlayerWindow::showForChannel(*ctx.channel))
    {
        return {};
    }

    static const QRegularExpression valid(u"^[a-zA-Z0-9_]{1,25}$"_s);
    if (!valid.match(login).hasMatch())
    {
        if (ctx.channel)
        {
            ctx.channel->addSystemMessage(
                u"Usage: /player [channel] - Watch a stream in Chillerino's "
                u"player. Without a name, plays this chat's channel. For "
                u"other sites use a link or kick:name, youtube:@handle, "
                u"tiktok:name or bilibili:room."_s);
        }
        return {};
    }
    StreamPlayerWindow::showFor(login);
    return {};
}

}  // namespace commands

}  // namespace chatterino
