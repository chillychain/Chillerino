#pragma once

#include <QElapsedTimer>
#include <QString>
#include <QTimer>
#include <QVector>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QLabel;
class QPushButton;
class QSlider;

namespace chatterino {

struct CommandContext;

/// Chillerino: a window that plays a Twitch stream with libmpv
/// (libmpv-2.dll next to Chillerino.exe), with a latency reducer that speeds
/// playback up slightly while it's behind, like Enhancer's.
class StreamPlayerWindow : public QWidget
{
public:
    /// Opens (or brings forward) the player for a Twitch channel
    static void showFor(const QString &login);

    ~StreamPlayerWindow() override;

protected:
    void closeEvent(QCloseEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    struct Variant {
        QString name;  // like "1080p60 (source)" or "audio_only"
        QString group;
        QString url;
    };

    explicit StreamPlayerWindow(QString login);

    void createPlayer();
    void startStream();
    void loadPlaylist(const QString &token, const QString &signature);
    void playVariant(int index);
    void retryLater(const QString &status);
    void tick();
    void handleEvents();
    void reduceLatency(double buffered);
    void setStatus(const QString &text);
    void applyAlwaysOnTop();
    void command(const QStringList &args);
    void setFlag(const char *name, bool value);
    void setDouble(const char *name, double value);
    double getDouble(const char *name, double fallback) const;

    QString login_;
    void *mpv_ = nullptr;
    QVector<Variant> variants_;
    int currentVariant_ = -1;
    int generation_ = 0;

    // Latency reducer state
    bool catchingUp_ = false;
    double currentSpeed_ = 1.0;
    QElapsedTimer lastJump_;

    QTimer ticker_;
    QTimer retry_;

    QWidget *video_{};
    QLabel *status_{};
    QLabel *stats_{};
    QPushButton *pause_{};
    QPushButton *mute_{};
    QSlider *volume_{};
    QComboBox *quality_{};
    QPushButton *live_{};
    QCheckBox *onTop_{};
    QPushButton *fullscreen_{};
};

namespace commands {

/// /player [channel]: opens the stream player
QString openStreamPlayer(const CommandContext &ctx);

}  // namespace commands

}  // namespace chatterino
