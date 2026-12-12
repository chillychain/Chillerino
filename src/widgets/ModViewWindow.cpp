#include "widgets/ModViewWindow.hpp"

#include "Application.hpp"
#include "common/ChannelChatters.hpp"
#include "common/enums/MessageContext.hpp"
#include "controllers/commands/CommandController.hpp"
#include "messages/Message.hpp"
#include "providers/kick/KickChannel.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "providers/youtube/YouTubeChannel.hpp"
#include "singletons/Paths.hpp"
#include "singletons/Settings.hpp"
#include "singletons/Theme.hpp"
#include "util/CombinePath.hpp"
#include "util/Helpers.hpp"
#include "widgets/dialogs/ChannelEventsPopup.hpp"
#include "widgets/dialogs/KickRewardQueuePanel.hpp"
#include "widgets/dialogs/PollDialog.hpp"
#include "widgets/dialogs/PredictionDialog.hpp"
#include "widgets/dialogs/RewardRequestQueueDialog.hpp"
#include "widgets/dialogs/UnbanRequestsDialog.hpp"
#include "widgets/dialogs/UserInfoPopup.hpp"
#include "widgets/dialogs/YouTubePollDialog.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/splits/Split.hpp"
#include "widgets/StreamPlayer.hpp"

#include <QAbstractItemView>
#include <QAction>
#include <QCloseEvent>
#include <QCompleter>
#include <QCursor>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDockWidget>
#include <QEvent>
#include <QFile>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMenuBar>
#include <QPushButton>
#include <QSaveFile>
#include <QScrollArea>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace chatterino {

using namespace Qt::Literals::StringLiterals;

namespace {

/// Bump when the panels change, so old saved layouts don't hide new panels
constexpr int LAYOUT_VERSION = 1;

std::vector<QPointer<ModViewWindow>> &openWindows()
{
    static std::vector<QPointer<ModViewWindow>> windows;
    return windows;
}

QString layoutFilePath()
{
    return combinePath(getApp()->getPaths().settingsDirectory,
                       u"modview.json"_s);
}

QJsonObject readLayouts()
{
    QFile file(layoutFilePath());
    if (!file.open(QIODevice::ReadOnly))
    {
        return {};
    }
    return QJsonDocument::fromJson(file.readAll()).object();
}

void writeLayouts(const QJsonObject &layouts)
{
    QSaveFile file(layoutFilePath());
    if (!file.open(QIODevice::WriteOnly))
    {
        return;
    }
    file.write(QJsonDocument(layouts).toJson(QJsonDocument::Compact));
    file.commit();
}

/// Embedded dialogs would close themselves on Escape
class EscapeBlocker : public QObject
{
public:
    using QObject::QObject;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override
    {
        if (event->type() == QEvent::KeyPress &&
            static_cast<QKeyEvent *>(event)->key() == Qt::Key_Escape)
        {
            return true;
        }
        return QObject::eventFilter(watched, event);
    }
};

QWidget *notice(const QString &text, QWidget *parent)
{
    auto *label = new QLabel(text, parent);
    label->setAlignment(Qt::AlignCenter);
    label->setWordWrap(true);
    label->setMargin(12);
    return label;
}

QString platformName(Channel::Type type)
{
    switch (type)
    {
        case Channel::Type::Twitch:
            return u"twitch"_s;
        case Channel::Type::Kick:
            return u"kick"_s;
        case Channel::Type::YouTube:
            return u"youtube"_s;
        case Channel::Type::TikTok:
            return u"tiktok"_s;
        case Channel::Type::Bilibili:
            return u"bilibili"_s;
        default:
            return u"other"_s;
    }
}

/// A small text prompt that suggests chatters' names: the whole text for a
/// name field, or the word being typed after an @
QString askWithChatterNames(QWidget *parent, const ChannelPtr &channel,
                            const QString &title, const QString &label)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(title);
    auto *layout = new QVBoxLayout(&dialog);
    layout->addWidget(new QLabel(label, &dialog));
    auto *input = new QLineEdit(&dialog);
    input->setMinimumWidth(320);
    layout->addWidget(input);
    auto *buttons = new QDialogButtonBox(
        QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog,
                     &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog,
                     &QDialog::reject);

    QStringList names;
    if (auto *chatters = dynamic_cast<ChannelChatters *>(channel.get()))
    {
        for (const auto &[lower, display] : chatters->accessChatters()->all())
        {
            names.append(display.isEmpty() ? lower : display);
        }
    }
    names.sort(Qt::CaseInsensitive);
    auto *completer = new QCompleter(names, &dialog);
    completer->setCaseSensitivity(Qt::CaseInsensitive);
    completer->setFilterMode(Qt::MatchStartsWith);
    completer->setWidget(input);

    // The word before the cursor, and whether it starts with @
    auto currentWord = [input](int &start) {
        const auto text = input->text();
        const int cursor = input->cursorPosition();
        start = cursor;
        while (start > 0 && !text.at(start - 1).isSpace())
        {
            --start;
        }
        return text.mid(start, cursor - start);
    };
    QObject::connect(input, &QLineEdit::textEdited, &dialog,
                     [input, completer, currentWord](const QString &) {
                         int start = 0;
                         auto word = currentWord(start);
                         const bool wholeField =
                             !input->text().trimmed().contains(u' ');
                         if (word.startsWith(u'@'))
                         {
                             word = word.mid(1);
                         }
                         else if (!wholeField)
                         {
                             completer->popup()->hide();
                             return;
                         }
                         if (word.isEmpty())
                         {
                             completer->popup()->hide();
                             return;
                         }
                         completer->setCompletionPrefix(word);
                         if (completer->completionCount() > 0)
                         {
                             completer->complete();
                         }
                         else
                         {
                             completer->popup()->hide();
                         }
                     });
    QObject::connect(
        completer, qOverload<const QString &>(&QCompleter::activated), &dialog,
        [input, currentWord](const QString &name) {
            int start = 0;
            const auto word = currentWord(start);
            auto text = input->text();
            const auto replacement =
                (word.startsWith(u'@') ? u"@"_s : QString()) + name + u' ';
            text.replace(start, word.size(), replacement);
            input->setText(text);
            input->setCursorPosition(start + replacement.size());
        });

    if (dialog.exec() != QDialog::Accepted)
    {
        return {};
    }
    return input->text().trimmed();
}

/// The chat box lets Tab go on to its window after completing a word. In a
/// normal Chillerino window nothing comes of it, but here Qt would move the
/// focus to the next button, ending the completion. Panels and the window
/// don't do that.
class ModViewDock : public QDockWidget
{
public:
    using QDockWidget::QDockWidget;

protected:
    bool focusNextPrevChild(bool /*next*/) override
    {
        return false;
    }
};

bool messageInvolves(const Message &message, const QString &login)
{
    return message.loginName.compare(login, Qt::CaseInsensitive) == 0 ||
           message.displayName.compare(login, Qt::CaseInsensitive) == 0 ||
           message.modActionTarget.compare(login, Qt::CaseInsensitive) == 0;
}

}  // namespace

bool ModViewWindow::supportsChannel(const ChannelPtr &channel)
{
    return ChannelEventsPopup::supportsChannel(channel);
}

void ModViewWindow::showFor(const ChannelPtr &channel)
{
    if (!supportsChannel(channel))
    {
        return;
    }
    auto &windows = openWindows();
    std::erase_if(windows, [](const auto &window) {
        return window.isNull();
    });
    for (const auto &window : windows)
    {
        if (window->channel_ == channel)
        {
            window->showNormal();
            window->raise();
            window->activateWindow();
            return;
        }
    }

    auto *window = new ModViewWindow(channel);
    windows.emplace_back(window);
    window->show();
    window->raise();
    window->activateWindow();
}

ModViewWindow::ModViewWindow(ChannelPtr channel)
    : QMainWindow(nullptr, Qt::Window)
    , channel_(std::move(channel))
{
    this->setAttribute(Qt::WA_DeleteOnClose);
    this->setObjectName(u"ChillerinoModView"_s);
    const auto name = this->channel_->getLocalizedName().isEmpty()
                          ? this->channel_->getName()
                          : this->channel_->getLocalizedName();
    this->setWindowTitle(u"Mod View - "_s + name);
    this->resize(1400, 860);

    this->setDockNestingEnabled(true);
    this->setDockOptions(
        QMainWindow::AnimatedDocks | QMainWindow::AllowNestedDocks |
        QMainWindow::AllowTabbedDocks | QMainWindow::GroupedDragging);
    this->setTabPosition(Qt::AllDockWidgetAreas, QTabWidget::North);

    // Every panel is a dock, so the middle stays empty
    auto *placeholder = new QWidget(this);
    placeholder->setMaximumSize(0, 0);
    this->setCentralWidget(placeholder);
    placeholder->hide();

    this->buildPanels();
    this->applyDefaultLayout();
    this->defaultState_ = this->saveState(LAYOUT_VERSION);
    this->restoreLayout();

    // Menu: show/hide panels, reset the layout
    auto *panels = this->menuBar()->addMenu(u"Panels"_s);
    std::vector<QDockWidget *> sorted;
    for (const auto &[id, dock] : this->docks_)
    {
        sorted.push_back(dock);
    }
    std::sort(sorted.begin(), sorted.end(), [](auto *a, auto *b) {
        return a->windowTitle() < b->windowTitle();
    });
    for (auto *dock : sorted)
    {
        panels->addAction(dock->toggleViewAction());
    }
    panels->addSeparator();
    panels->addAction(u"Show all panels"_s, this, [this] {
        for (const auto &[id, dock] : this->docks_)
        {
            dock->show();
        }
    });
    auto *layoutMenu = this->menuBar()->addMenu(u"Layout"_s);
    layoutMenu->addAction(u"Reset layout"_s, this, [this] {
        this->resetLayout();
    });
    layoutMenu->addAction(u"Lock panels"_s)->setCheckable(true);
    QObject::connect(
        layoutMenu->actions().last(), &QAction::toggled, this,
        [this](bool locked) {
            for (const auto &[id, dock] : this->docks_)
            {
                auto features = dock->features();
                features.setFlag(QDockWidget::DockWidgetMovable, !locked);
                if (id != u"player")
                {
                    features.setFlag(QDockWidget::DockWidgetFloatable, !locked);
                }
                dock->setFeatures(features);
            }
        });

    this->applyTheme();
    this->signalHolder_.managedConnect(getTheme()->updated, [this] {
        this->applyTheme();
    });
}

ModViewWindow::~ModViewWindow() = default;

bool ModViewWindow::focusNextPrevChild(bool /*next*/)
{
    return false;
}

void ModViewWindow::closeEvent(QCloseEvent *event)
{
    this->saveLayout();
    QMainWindow::closeEvent(event);
}

QString ModViewWindow::layoutKey() const
{
    return platformName(this->channel_->getType()) + u':' +
           this->channel_->getName().toLower();
}

QDockWidget *ModViewWindow::addPanel(const QString &id, const QString &title,
                                     QWidget *content, bool floatable)
{
    auto *dock = new ModViewDock(title, this);
    dock->setObjectName(u"modview_"_s + id);
    QDockWidget::DockWidgetFeatures features =
        QDockWidget::DockWidgetClosable | QDockWidget::DockWidgetMovable;
    if (floatable)
    {
        features |= QDockWidget::DockWidgetFloatable;
    }
    dock->setFeatures(features);
    content->setParent(dock, Qt::Widget);
    // Panels can be made as narrow or short as wanted, even if their header
    // or buttons would like more room (what doesn't fit is cut off)
    content->setMinimumSize(0, 0);
    content->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    dock->setWidget(content);
    this->addDockWidget(Qt::LeftDockWidgetArea, dock);
    this->docks_[id] = dock;
    return dock;
}

void ModViewWindow::buildPanels()
{
    auto twitch = std::dynamic_pointer_cast<TwitchChannel>(this->channel_);

    // Chat
    this->chat_ = new Split(this);
    this->chat_->setChannel(this->channel_);
    if (twitch && twitch->hasModRights())
    {
        this->chat_->setModerationMode(true);
    }
    this->addPanel(u"chat"_s, u"Chat"_s, this->chat_);

    // Activity feed and mod actions
    this->addPanel(
        u"activity"_s, u"Activity Feed"_s,
        ChannelEventsPopup::createPanel(ChannelEventsKind::Activity,
                                        this->channel_, this->chat_, this));
    this->addPanel(
        u"modActions"_s, u"Mod Actions"_s,
        ChannelEventsPopup::createPanel(ChannelEventsKind::ModActions,
                                        this->channel_, this->chat_, this));

    // Stream player (its video can't move between windows, so it stays
    // docked in this one)
    if (auto *player =
            StreamPlayerWindow::createEmbedded(*this->channel_, this))
    {
        this->addPanel(u"player"_s, u"Stream"_s, player, false);
    }

    this->addPanel(u"userLookup"_s, u"User Lookup"_s, this->createUserLookup());

    if (!twitch)
    {
        this->buildOtherPlatformPanels();
        return;
    }

    this->addPanel(u"quickActions"_s, u"Quick Actions"_s,
                   this->createQuickActions());

    // AutoMod queue
    auto *automod = new Split(this);
    automod->setChannel(getApp()->getTwitch()->getAutomodChannel());
    automod->setAutoModChannelFilter(twitch->getName());
    this->addPanel(u"automod"_s, u"AutoMod Queue"_s, automod);

    auto *escapeBlocker = new EscapeBlocker(this);
    const auto roomId = twitch->roomId();
    std::weak_ptr<Channel> output = this->channel_;

    // Unban and reward requests
    if (roomId.isEmpty())
    {
        this->addPanel(u"unbanRequests"_s, u"Unban Requests"_s,
                       notice(u"The channel is still joining. Reopen Mod View "
                              u"in a moment to see unban requests."_s,
                              this));
        this->addPanel(u"rewardRequests"_s, u"Reward Requests"_s,
                       notice(u"The channel is still joining. Reopen Mod View "
                              u"in a moment to see reward requests."_s,
                              this));
    }
    else
    {
        auto embedDialog = [&](QWidget *dialog) {
            dialog->setAttribute(Qt::WA_DeleteOnClose, false);
            dialog->setWindowFlags(Qt::Widget);
            dialog->setMinimumSize(0, 0);
            dialog->installEventFilter(escapeBlocker);
            return dialog;
        };
        this->addPanel(u"unbanRequests"_s, u"Unban Requests"_s,
                       embedDialog(new UnbanRequestsDialog(
                           roomId, twitch->getName(), output, this)));
        this->addPanel(u"rewardRequests"_s, u"Reward Requests"_s,
                       embedDialog(new RewardRequestQueueDialog(
                           roomId, twitch->getName(), output, this)));
    }

    // Polls and predictions: the popups' content, run by hidden popups
    auto embedPopup = [&](DraggablePopup *popup) -> QWidget * {
        auto *content = popup->takeContentForEmbedding();
        if (content == nullptr)
        {
            popup->deleteLater();
            return notice(u"Not available here."_s, this);
        }
        // The popup is deleted along with its content
        popup->setParent(content, popup->windowFlags());
        popup->hide();
        return content;
    };
    this->addPanel(u"poll"_s, u"Poll"_s,
                   embedPopup(new PollDialog(twitch.get(), nullptr)));
    this->addPanel(u"prediction"_s, u"Prediction"_s,
                   embedPopup(new PredictionDialog(twitch.get(), nullptr)));
}

void ModViewWindow::buildOtherPlatformPanels()
{
    // Chillerino: what YouTube lets apps do
    if (std::dynamic_pointer_cast<YouTubeChannel>(this->channel_))
    {
        this->addPanel(u"poll"_s, u"Poll"_s,
                       new YouTubePollPanel(this->channel_, this));
    }
    // Kick only shows reward requests to the streamer
    if (auto kick = std::dynamic_pointer_cast<KickChannel>(this->channel_);
        kick && kick->isBroadcaster())
    {
        this->addPanel(u"rewardRequests"_s, u"Reward Requests"_s,
                       new KickRewardQueuePanel(this->channel_, this));
    }
}

void ModViewWindow::applyDefaultLayout()
{
    auto dock = [this](const QString &id) -> QDockWidget * {
        auto it = this->docks_.find(id);
        return it == this->docks_.end() ? nullptr : it->second;
    };
    for (const auto &[id, d] : this->docks_)
    {
        d->setFloating(false);
        d->show();
    }

    // Three columns, like Twitch: stream and mod actions | chat | activity
    // and the queues
    auto *chat = dock(u"chat"_s);
    auto *left = dock(u"player"_s) ? dock(u"player"_s) : dock(u"modActions"_s);
    auto *activity = dock(u"activity"_s);
    this->addDockWidget(Qt::LeftDockWidgetArea, left);
    this->splitDockWidget(left, chat, Qt::Horizontal);
    this->splitDockWidget(chat, activity, Qt::Horizontal);

    QDockWidget *leftBottom = left;
    if (left != dock(u"modActions"_s))
    {
        this->splitDockWidget(left, dock(u"modActions"_s), Qt::Vertical);
        leftBottom = dock(u"modActions"_s);
    }
    if (auto *quick = dock(u"quickActions"_s))
    {
        this->splitDockWidget(leftBottom, quick, Qt::Vertical);
    }

    // Right column: activity on top, queues in the middle, poll /
    // prediction / lookup at the bottom
    QDockWidget *queues = dock(u"automod"_s);
    if (queues != nullptr)
    {
        this->splitDockWidget(activity, queues, Qt::Vertical);
        for (const auto &id : {u"unbanRequests"_s, u"rewardRequests"_s})
        {
            if (auto *d = dock(id))
            {
                this->tabifyDockWidget(queues, d);
            }
        }
        queues->raise();
    }
    auto *bottom = dock(u"poll"_s);
    if (bottom != nullptr)
    {
        this->splitDockWidget(queues ? queues : activity, bottom, Qt::Vertical);
        if (auto *d = dock(u"prediction"_s))
        {
            this->tabifyDockWidget(bottom, d);
        }
        this->tabifyDockWidget(bottom, dock(u"userLookup"_s));
        bottom->raise();
    }
    else
    {
        this->splitDockWidget(activity, dock(u"userLookup"_s), Qt::Vertical);
    }

    this->resizeDocks({left, chat, activity}, {440, 460, 420}, Qt::Horizontal);
    if (left != dock(u"modActions"_s))
    {
        this->resizeDocks({left, dock(u"modActions"_s)}, {300, 420},
                          Qt::Vertical);
    }
}

bool ModViewWindow::restoreLayout()
{
    const auto layouts = readLayouts();
    auto entry = layouts.value(this->layoutKey()).toObject();
    if (entry.isEmpty())
    {
        // A channel opened for the first time gets the last layout used
        entry =
            layouts.value(u"last:"_s + platformName(this->channel_->getType()))
                .toObject();
    }
    if (entry.isEmpty())
    {
        return false;
    }
    this->restoreGeometry(QByteArray::fromBase64(
        entry.value(u"geometry"_s).toString().toLatin1()));
    return this->restoreState(
        QByteArray::fromBase64(entry.value(u"state"_s).toString().toLatin1()),
        LAYOUT_VERSION);
}

void ModViewWindow::saveLayout()
{
    QJsonObject entry{
        {u"geometry"_s, QString::fromLatin1(this->saveGeometry().toBase64())},
        {u"state"_s,
         QString::fromLatin1(this->saveState(LAYOUT_VERSION).toBase64())},
    };
    auto layouts = readLayouts();
    layouts.insert(this->layoutKey(), entry);
    layouts.insert(u"last:"_s + platformName(this->channel_->getType()), entry);
    writeLayouts(layouts);
}

void ModViewWindow::resetLayout()
{
    this->restoreState(this->defaultState_, LAYOUT_VERSION);
    for (const auto &[id, dock] : this->docks_)
    {
        dock->setFloating(false);
        dock->show();
    }
}

void ModViewWindow::applyTheme()
{
    const auto *theme = getTheme();
    const auto background = theme->window.background.name();
    const auto text = theme->window.text.name();
    const auto header = theme->splits.header.background.name();
    const auto border = theme->splits.header.border.name();
    const auto accent = theme->tabs.selected.backgrounds.regular.name();
    this->setStyleSheet(
        u"QMainWindow#ChillerinoModView { background: %1; }"
        u"QMainWindow#ChillerinoModView::separator { background: %4; "
        u"width: 4px; height: 4px; }"
        u"QMainWindow#ChillerinoModView::separator:hover { background: %5; }"
        u"QDockWidget { color: %2; }"
        u"QDockWidget::title { background: %3; padding: 4px 6px; "
        u"border-bottom: 1px solid %4; }"
        u"QMenuBar { background: %3; color: %2; border-bottom: 1px solid %4; }"
        u"QMenuBar::item { background: transparent; padding: 3px 10px; }"
        u"QMenuBar::item:selected { background: %4; }"
        u"QTabBar::tab { background: %3; color: %2; padding: 4px 10px; "
        u"border: 1px solid %4; border-bottom: none; }"
        u"QTabBar::tab:selected { background: %1; border-top: 2px solid %5; }"_s
            .arg(background, text, header, border, accent));
}

QWidget *ModViewWindow::createQuickActions()
{
    auto twitch = std::dynamic_pointer_cast<TwitchChannel>(this->channel_);
    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *panel = new QWidget(scroll);
    auto *grid = new QGridLayout(panel);
    grid->setContentsMargins(6, 6, 6, 6);
    grid->setSpacing(5);
    scroll->setWidget(panel);

    std::weak_ptr<Channel> weak = this->channel_;
    auto run = [weak](const QString &text) {
        if (auto channel = weak.lock())
        {
            channel->sendMessage(
                getApp()->getCommands()->execCommand(text, channel, false));
        }
    };

    int index = 0;
    auto place = [&](QPushButton *button) {
        button->setCursor(Qt::PointingHandCursor);
        button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        grid->addWidget(button, index / 2, index % 2);
        ++index;
    };
    // Chillerino: each kind of action has its own colour
    panel->setObjectName(u"ModViewQuickActions"_s);
    panel->setStyleSheet(
        u"#ModViewQuickActions QPushButton { border-radius: 4px; padding: "
        u"5px 8px; font-weight: 600; color: white; border: 1px solid "
        u"rgba(255,255,255,40); }"
        u"#ModViewQuickActions QPushButton:hover { border: 1px solid white; }"
        u"#ModViewQuickActions QPushButton[quick='mode'] { background: "
        u"#3a3f4b; color: #dfe3ea; }"
        u"#ModViewQuickActions QPushButton[quick='mode']:checked { "
        u"background: #2f7dd1; color: white; }"
        u"#ModViewQuickActions QPushButton[quick='shield'] { background: "
        u"#b3261e; }"
        u"#ModViewQuickActions QPushButton[quick='shieldoff'] { background: "
        u"#6b2a26; }"
        u"#ModViewQuickActions QPushButton[quick='clear'] { background: "
        u"#c26a00; }"
        u"#ModViewQuickActions QPushButton[quick='announce'] { background: "
        u"#7b3fd1; }"
        u"#ModViewQuickActions QPushButton[quick='shoutout'] { background: "
        u"#16875a; }"
        u"#ModViewQuickActions QPushButton[quick='raid'] { background: "
        u"#c2185b; }"
        u"#ModViewQuickActions QPushButton[quick='unraid'] { background: "
        u"#5c4450; }"_s);

    auto action = [&](const QString &label, const QString &tooltip,
                      const QString &kind, std::function<void()> onClick) {
        auto *button = new QPushButton(label, panel);
        button->setProperty("quick", kind);
        button->setToolTip(tooltip);
        QObject::connect(button, &QPushButton::clicked, panel,
                         std::move(onClick));
        place(button);
        return button;
    };
    struct Toggle {
        QPushButton *button;
        std::function<bool(const TwitchChannel::RoomModes &)> isOn;
    };
    auto toggles = std::make_shared<std::vector<Toggle>>();
    auto toggle =
        [&](const QString &label, const QString &tooltip, const QString &on,
            const QString &off,
            std::function<bool(const TwitchChannel::RoomModes &)> isOn) {
            auto *button = new QPushButton(label, panel);
            button->setProperty("quick", u"mode"_s);
            button->setToolTip(tooltip);
            button->setCheckable(true);
            QObject::connect(button, &QPushButton::clicked, panel,
                             [run, button, on, off] {
                                 // The real state comes back from Twitch
                                 run(button->isChecked() ? on : off);
                             });
            place(button);
            toggles->push_back({button, std::move(isOn)});
        };

    toggle(u"Emote only"_s, u"Only emotes can be sent"_s, u"/emoteonly"_s,
           u"/emoteonlyoff"_s, [](const auto &modes) {
               return modes.emoteOnly;
           });
    toggle(u"Subscribers only"_s, u"Only subscribers can chat"_s,
           u"/subscribers"_s, u"/subscribersoff"_s, [](const auto &modes) {
               return modes.submode;
           });
    toggle(u"Followers only"_s, u"Only followers can chat"_s, u"/followers"_s,
           u"/followersoff"_s, [](const auto &modes) {
               return modes.followerOnly != -1;
           });
    toggle(u"Slow mode (30s)"_s, u"One message every 30 seconds"_s,
           u"/slow 30"_s, u"/slowoff"_s, [](const auto &modes) {
               return modes.slowMode > 0;
           });
    toggle(u"Unique chat"_s, u"Messages must be unique (r9k)"_s,
           u"/uniquechat"_s, u"/uniquechatoff"_s, [](const auto &modes) {
               return modes.r9k;
           });
    action(u"Shield mode on"_s, u"Turn on Shield Mode"_s, u"shield"_s, [run] {
        run(u"/shield"_s);
    });
    action(u"Shield mode off"_s, u"Turn off Shield Mode"_s, u"shieldoff"_s,
           [run] {
               run(u"/shieldoff"_s);
           });

    // Asks for text, suggesting names from chat while typing (type @ in
    // longer text)
    auto ask = [panel, weak](const QString &title, const QString &label) {
        return askWithChatterNames(panel, weak.lock(), title, label);
    };
    action(u"Clear chat"_s, u"Clear the chat for everyone"_s, u"clear"_s,
           [run] {
               run(u"/clear"_s);
           });
    action(u"Announcement..."_s, u"Send an announcement"_s, u"announce"_s,
           [run, ask] {
               const auto text =
                   ask(u"Announcement"_s, u"Announcement text:"_s);
               if (!text.isEmpty())
               {
                   run(u"/announce "_s + text);
               }
           });
    action(u"Shoutout..."_s, u"Give a channel a shoutout"_s, u"shoutout"_s,
           [run, ask] {
               auto name = ask(u"Shoutout"_s, u"Channel to shout out:"_s);
               name.remove(u'@');
               if (!name.isEmpty())
               {
                   run(u"/shoutout "_s + name);
               }
           });
    action(u"Raid..."_s, u"Start a raid"_s, u"raid"_s, [run, ask] {
        auto name = ask(u"Raid"_s, u"Channel to raid:"_s);
        name.remove(u'@');
        if (!name.isEmpty())
        {
            run(u"/raid "_s + name);
        }
    });
    action(u"Cancel raid"_s, u"Cancel the raid that's about to go"_s,
           u"unraid"_s, [run] {
               run(u"/unraid"_s);
           });
    grid->setRowStretch(index / 2 + 1, 1);

    auto refresh = [toggles,
                    weakTwitch = std::weak_ptr<TwitchChannel>(twitch)] {
        auto channel = weakTwitch.lock();
        if (!channel)
        {
            return;
        }
        const auto modes = *channel->accessRoomModes();
        for (const auto &t : *toggles)
        {
            t.button->setChecked(t.isOn(modes));
        }
    };
    refresh();
    if (twitch)
    {
        this->signalHolder_.managedConnect(twitch->roomModesChanged, [refresh] {
            refresh();
        });
    }
    return scroll;
}

QWidget *ModViewWindow::createUserLookup()
{
    auto *panel = new QWidget(this);
    auto *layout = new QVBoxLayout(panel);
    layout->setContentsMargins(6, 6, 6, 6);
    layout->setSpacing(5);

    auto *row = new QHBoxLayout();
    this->lookupInput_ = new QLineEdit(panel);
    this->lookupInput_->setPlaceholderText(u"Username"_s);
    this->lookupInput_->setClearButtonEnabled(true);
    auto *lookUp = new QPushButton(u"Look up"_s, panel);
    lookUp->setToolTip(
        u"Show this user's messages and the mod actions on them"_s);
    auto *card = new QPushButton(u"User card"_s, panel);
    card->setToolTip(u"Open the user's card"_s);
    row->addWidget(this->lookupInput_, 1);
    row->addWidget(lookUp);
    row->addWidget(card);
    layout->addLayout(row);

    this->lookupChannel_ = std::make_shared<Channel>(this->channel_->getName(),
                                                     Channel::Type::Misc);
    this->lookupView_ =
        new ChannelView(panel, this->chat_, ChannelView::Context::None,
                        sanitizeScrollbackLimit(
                            getSettings()->scrollbackSplitLimit.getValue()));
    this->lookupView_->setSourceChannel(this->channel_);
    this->lookupView_->setChannel(this->lookupChannel_);
    layout->addWidget(this->lookupView_, 1);
    this->lookupChannel_->addSystemMessage(
        u"Type a username to see their messages and the mod actions on them "
        u"in this channel."_s);

    auto submit = [this] {
        this->lookUpUser(this->lookupInput_->text());
    };
    QObject::connect(this->lookupInput_, &QLineEdit::returnPressed, panel,
                     submit);
    QObject::connect(lookUp, &QPushButton::clicked, panel, submit);
    QObject::connect(card, &QPushButton::clicked, panel, [this] {
        auto name = this->lookupInput_->text().trimmed();
        name.remove(u'@');
        if (name.isEmpty())
        {
            return;
        }
        auto *popup = new UserInfoPopup(false, this->chat_);
        popup->setData(name, this->channel_);
        popup->moveTo(QCursor::pos(), widgets::BoundsChecking::CursorPosition);
        popup->show();
    });

    // New messages from or about the user show up as they happen
    this->signalHolder_.managedConnect(
        this->channel_->messageAppended,
        [this](MessagePtr &message, std::optional<MessageFlags>) {
            if (!this->lookupLogin_.isEmpty() && message &&
                messageInvolves(*message, this->lookupLogin_))
            {
                this->lookupChannel_->addMessage(message,
                                                 MessageContext::Repost);
            }
        });
    return panel;
}

void ModViewWindow::lookUpUser(const QString &name)
{
    auto login = name.trimmed();
    login.remove(u'@');
    this->lookupChannel_->clearMessages();
    this->lookupLogin_ = login;
    if (login.isEmpty())
    {
        return;
    }
    int found = 0;
    for (const auto &message : this->channel_->getMessageSnapshot())
    {
        if (message && messageInvolves(*message, login))
        {
            this->lookupChannel_->addMessage(message, MessageContext::Repost);
            ++found;
        }
    }
    if (found == 0)
    {
        this->lookupChannel_->addSystemMessage(
            u"Nothing from or about %1 in this session yet. New messages will "
            u"show up here."_s.arg(login));
    }
}

}  // namespace chatterino
