#pragma once

#include "common/Channel.hpp"

#include <pajlada/signals/signalholder.hpp>
#include <QMainWindow>
#include <QPointer>
#include <QString>

#include <map>
#include <memory>
#include <vector>

class QDockWidget;
class QLineEdit;
class QPushButton;

namespace chatterino {

class ChannelView;
class Split;

/// Chillerino: a Twitch-style Mod View. Chat, the activity feed, mod actions,
/// the AutoMod, unban request and reward request queues, polls, predictions,
/// a user lookup, quick actions and the stream player as panels that can be
/// dragged, docked side by side or as tabs, resized, floated and hidden. The
/// layout is saved for each channel.
class ModViewWindow final : public QMainWindow
{
public:
    /// Opens the Mod View for a channel, or brings it to the front
    static void showFor(const ChannelPtr &channel);
    /// Twitch, YouTube, Kick and TikTok channels
    static bool supportsChannel(const ChannelPtr &channel);

    ~ModViewWindow() override;

protected:
    void closeEvent(QCloseEvent *event) override;
    /// Tab completes words in the chat box instead of moving between
    /// buttons
    bool focusNextPrevChild(bool next) override;

private:
    explicit ModViewWindow(ChannelPtr channel);

    QDockWidget *addPanel(const QString &id, const QString &title,
                          QWidget *content, bool floatable = true);
    void buildPanels();
    void buildOtherPlatformPanels();
    void applyDefaultLayout();
    bool restoreLayout();
    void saveLayout();
    void resetLayout();
    void applyTheme();
    QString layoutKey() const;

    QWidget *createQuickActions();
    QWidget *createUserLookup();
    void lookUpUser(const QString &name);

    ChannelPtr channel_;
    Split *chat_ = nullptr;
    std::map<QString, QDockWidget *> docks_;
    QByteArray defaultState_;

    // User lookup
    QLineEdit *lookupInput_ = nullptr;
    ChannelView *lookupView_ = nullptr;
    ChannelPtr lookupChannel_;
    QString lookupLogin_;

    pajlada::Signals::SignalHolder signalHolder_;
};

}  // namespace chatterino
