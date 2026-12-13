#pragma once

#include <QElapsedTimer>
#include <QPointer>
#include <QString>
#include <QTimer>
#include <QUrl>
#include <QVector>
#include <QWidget>

#include <memory>
#include <optional>
#include <utility>
#include <vector>

class QCheckBox;
class QComboBox;
class QLabel;
class QPushButton;
class QSlider;
class QSplitter;

namespace chatterino {

class LowLatencyHlsProxy;

struct CommandContext;
class Channel;

/// Chillerino: where a stream for the player comes from
enum class StreamPlatform { Twitch, Kick, YouTube, TikTok, Bilibili };

/// Chillerino: a window that plays a Twitch, Kick, YouTube, TikTok or
/// Bilibili stream with libmpv
/// (libmpv-2.dll next to Chillerino.exe), with a latency reducer that speeds
/// playback up slightly while it's behind, like Enhancer's.
class StreamPlayerWindow : public QWidget
{
public:
    /// Opens (or brings forward) the player for a Twitch channel
    static void showFor(const QString &login);
    /// Opens the player for any platform. `source` is what the platform's
    /// chat uses: a login, slug, YouTube handle or video, TikTok handle or
    /// Bilibili room.
    static void showFor(StreamPlatform platform, const QString &source);
    /// The player for a chat, or false if it can't play that kind of chat
    static bool showForChannel(const Channel &channel);
    /// Chillerino: a player inside another window (a Mod View panel), or
    /// nullptr if that kind of chat can't be played
    static StreamPlayerWindow *createEmbedded(const Channel &channel,
                                              QWidget *parent);

    ~StreamPlayerWindow() override;

protected:
    void closeEvent(QCloseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    struct Variant {
        QString name;  // like "1080p60 (source)" or "audio_only"
        QString group;
        QString url;
        /// Played through yt-dlp with this format when set
        QString ytdlFormat;
    };

    StreamPlayerWindow(StreamPlatform platform, QString login,
                       QWidget *embedParent = nullptr);
    bool embedded_ = false;

    void createPlayer();
    void startStream();
    void loadPlaylist(const QString &token, const QString &signature);
    void resolveKick();
    void resolveYouTube();
    /// Falls back to yt-dlp (if it's installed) for a YouTube video
    void playYouTubeWithYtdlp(const QString &videoID, const QString &why);
    void resolveTikTok();
    void resolveBilibili();
    /// Reads a master playlist's qualities (or plays it as-is if it's not one)
    void loadVariants(const QUrl &url);
    void setVariants(QVector<Variant> variants);
    void setHeaders(const QString &headers);
    void playVariant(int index);
    void retryLater(const QString &status);
    void tick();
    void handleEvents();
    void reduceLatency(double buffered, std::optional<double> delay,
                       bool hold = false);
    /// Seconds behind live, when the playlist has time stamps
    std::optional<double> currentDelay(double buffered) const;
    void setStatus(const QString &text);
    void checkCaptions();
    void applyCaptions();
    void setChatVisible(bool visible);
    std::shared_ptr<Channel> chatChannel();
    void applyAlwaysOnTop();
    void command(const QStringList &args);
    /// Chillerino: saves the current frame to Pictures/Chillerino and
    /// copies it to the clipboard
    void takeScreenshot();
    void setFlag(const char *name, bool value);
    void setDouble(const char *name, double value);
    double getDouble(const char *name, double fallback) const;
    bool getFlag(const char *name) const;
    /// Moves the playback speed toward this, a little at a time
    void applySpeed(double target);

    StreamPlatform platform_ = StreamPlatform::Twitch;
    QString login_;
    QString key_;
    /// Keeps a chat open while playing from it (YouTube and TikTok need it to
    /// know what's live)
    std::shared_ptr<Channel> source_;
    void *mpv_ = nullptr;
    QVector<Variant> variants_;
    int currentVariant_ = -1;
    int generation_ = 0;

    // Latency reducer state
    bool catchingUp_ = false;
    double currentSpeed_ = 1.0;
    QElapsedTimer lastJump_;
    /// Set when playback resumes after stopping to load
    QElapsedTimer stallRecovery_;
    bool wasStalled_ = false;
    /// Playing slightly slower to build the buffer back up
    bool rebuilding_ = false;
    /// Low-latency playlist rewriter (Twitch and Kick)
    LowLatencyHlsProxy *proxy_ = nullptr;
    bool usingProxy_ = false;
    // Ad breaks
    double lastGoodDelay_ = 2.0;
    bool wasInAd_ = false;
    bool adStatusShown_ = false;

    QTimer ticker_;
    QTimer retry_;

    QWidget *video_{};
    QLabel *status_{};
    QLabel *stats_{};
    QPushButton *pause_{};
    QPushButton *mute_{};
    QSlider *volume_{};
    QLabel *volumeLabel_{};
    QComboBox *quality_{};
    QPushButton *live_{};
    QCheckBox *onTop_{};
    QPushButton *fullscreen_{};
    QPushButton *captions_{};
    QPushButton *chat_{};
    QPushButton *screenshot_{};
    QSplitter *splitter_{};
    /// A full split (header, input, usercards), like one in a tab
    QPointer<QWidget> chatView_;
    std::shared_ptr<Channel> chatChannel_;
    int captionTrack_ = -1;
    int captionCheckTicks_ = 0;
};

namespace commands {

/// /player [channel]: opens the stream player
QString openStreamPlayer(const CommandContext &ctx);

}  // namespace commands

}  // namespace chatterino
