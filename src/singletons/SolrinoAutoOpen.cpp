#include "singletons/SolrinoAutoOpen.hpp"
#include "singletons/SolrinoInstance.hpp"

#include "Application.hpp"
#include "common/Channel.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "singletons/Settings.hpp"
#include "singletons/WindowManager.hpp"
#include "widgets/Notebook.hpp"
#include "widgets/splits/Split.hpp"
#include "widgets/splits/SplitContainer.hpp"
#include "widgets/Window.hpp"

#include <QCheckBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHash>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QRegularExpression>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include <algorithm>
#include <utility>

namespace chatterino {

namespace {

constexpr int CHECK_EVERY_MS = 60 * 1000;
constexpr int FIRST_CHECK_MS = 15 * 1000;
// Twitch looks up at most 100 channels at once
constexpr int MAX_CHANNELS = 100;

/// Channels that were live at the last check, so a tab only opens once per
/// stream, and not again if it's closed
QSet<QString> &wasLive()
{
    static QSet<QString> live;
    return live;
}

/// False until the first check after Solrino starts has come back. Channels
/// already live then get a tab, but not a browser tab: otherwise every start
/// of Solrino would open the browser for every live channel.
bool &checkedOnce()
{
    static bool checked = false;
    return checked;
}

/// How many checks in a row a channel has been offline since it was live.
/// A tab only closes after two, so a stream that drops for a moment doesn't
/// lose its tab.
QHash<QString, int> &offlineChecks()
{
    static QHash<QString, int> checks;
    return checks;
}

bool closesWhenOffline(const QString &login)
{
    for (const auto &name : getSettings()->solrinoAutoCloseChannels.getValue())
    {
        if (name.trimmed().compare(login, Qt::CaseInsensitive) == 0)
        {
            return true;
        }
    }
    return false;
}

/// Closes tabs in the main window that only show this channel. Tabs that
/// also show other channels are left alone.
void closeTabs(const QString &login)
{
    auto &notebook = getApp()->getWindows()->getMainWindow().getNotebook();
    for (int i = notebook.getPageCount() - 1; i >= 0; --i)
    {
        auto *page = dynamic_cast<SplitContainer *>(notebook.getPageAt(i));
        if (page == nullptr)
        {
            continue;
        }
        const auto splits = page->getSplits();
        const bool onlyThisChannel =
            !splits.empty() &&
            std::ranges::all_of(splits, [&login](Split *split) {
                const auto channel = split->getChannel();
                return channel != nullptr &&
                       channel->getType() == Channel::Type::Twitch &&
                       channel->getName().compare(login,
                                                  Qt::CaseInsensitive) == 0;
            });
        if (onlyThisChannel && notebook.getPageCount() > 1)
        {
            notebook.removePage(page);
        }
    }
}

QStringList chosenChannels()
{
    QStringList channels;
    for (const auto &name : getSettings()->solrinoAutoOpenChannels.getValue())
    {
        const auto login = name.trimmed().toLower();
        if (!login.isEmpty() && !channels.contains(login))
        {
            channels.push_back(login);
        }
    }
    return channels.mid(0, MAX_CHANNELS);
}

bool isOpen(const QString &login)
{
    // In the main window or any popped-out one
    return getApp()->getWindows()->isTwitchChannelOpen(login);
}

void openTab(const QString &login)
{
    auto &notebook = getApp()->getWindows()->getMainWindow().getNotebook();
    const bool jump = getSettings()->solrinoAutoOpenSwitch;
    auto *page = notebook.addPage(jump);
    if (page == nullptr)
    {
        return;
    }
    auto *split = page->appendNewSplit(false);
    if (split == nullptr)
    {
        return;
    }
    split->setChannel(getApp()->getTwitch()->getOrAddChannel(login));
    if (jump)
    {
        notebook.select(page);
    }
}

void check()
{
    const auto channels = chosenChannels();
    if (channels.isEmpty())
    {
        wasLive().clear();
        return;
    }
    getHelix()->fetchStreams(
        {}, channels,
        [](const std::vector<HelixStream> &streams) {
            QSet<QString> live;
            for (const auto &stream : streams)
            {
                live.insert(stream.userLogin.toLower());
            }
            for (const auto &login : live)
            {
                // Just went live (or was live when Solrino opened)
                if (wasLive().contains(login))
                {
                    continue;
                }
                if (!isOpen(login))
                {
                    openTab(login);
                }
                if (getSettings()->solrinoAutoOpenBrowser && checkedOnce() &&
                    !solrino::isSecondInstance())
                {
                    // The system's default browser, whatever it is
                    QDesktopServices::openUrl(
                        QUrl(QStringLiteral("https://www.twitch.tv/") + login));
                }
            }
            for (const auto &login : std::as_const(live))
            {
                offlineChecks().remove(login);
            }
            // Went offline: close its tab if asked to, after two checks
            for (const auto &login : wasLive())
            {
                if (live.contains(login))
                {
                    continue;
                }
                if (++offlineChecks()[login] >= 2)
                {
                    offlineChecks().remove(login);
                    if (closesWhenOffline(login))
                    {
                        closeTabs(login);
                    }
                    continue;
                }
                // Still counts as live until the second check
                live.insert(login);
            }
            wasLive() = live;
            checkedOnce() = true;
        },
        [] {
            // Try again next time
        },
        [] {});
}

}  // namespace

void startSolrinoAutoOpen()
{
    auto *timer = new QTimer(qApp);
    QObject::connect(timer, &QTimer::timeout, qApp, [] {
        check();
    });
    timer->start(CHECK_EVERY_MS);
    QTimer::singleShot(FIRST_CHECK_MS, qApp, [] {
        check();
    });
}

void showSolrinoAutoOpenDialog(QWidget *parent)
{
    auto *dialog = new QDialog(parent);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(QStringLiteral("Open tabs when they go live"));
    dialog->resize(380, 460);
    auto *layout = new QVBoxLayout(dialog);

    auto *intro = new QLabel(QStringLiteral(
        "When one of these Twitch channels goes live, Chillerino opens a tab for "
        "it, so you never miss a stream. If the tab is already open, nothing "
        "changes. Checked every minute while Chillerino is open.\n\n"
        "Tick a channel to also close its tab when the stream ends."));
    intro->setWordWrap(true);
    layout->addWidget(intro);

    auto *addRow = new QHBoxLayout();
    auto *input = new QLineEdit();
    input->setPlaceholderText(QStringLiteral("Twitch name, like xqc"));
    auto *add = new QPushButton(QStringLiteral("Add"));
    addRow->addWidget(input, 1);
    addRow->addWidget(add);
    layout->addLayout(addRow);

    auto *list = new QListWidget();
    list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    const auto addItem = [list](const QString &login, bool closeWhenOffline) {
        auto *item = new QListWidgetItem(login, list);
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(closeWhenOffline ? Qt::Checked : Qt::Unchecked);
        item->setToolTip(QStringLiteral(
            "Ticked: close this channel's tab when it goes offline"));
    };
    for (const auto &login : chosenChannels())
    {
        addItem(login, closesWhenOffline(login));
    }
    layout->addWidget(list, 1);

    auto *remove = new QPushButton(QStringLiteral("Remove selected"));
    layout->addWidget(remove);

    auto *jump = new QCheckBox(QStringLiteral("Switch to the tab when it opens"));
    jump->setChecked(getSettings()->solrinoAutoOpenSwitch);
    layout->addWidget(jump);

    auto *browser = new QCheckBox(
        QStringLiteral("Also open the stream in my browser"));
    browser->setChecked(getSettings()->solrinoAutoOpenBrowser);
    layout->addWidget(browser);

    auto *buttons =
        new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addWidget(buttons);

    const auto addName = [input, list, addItem] {
        // Takes "name", "@name" or a twitch.tv link
        auto name = input->text().trimmed().toLower();
        name.remove(QRegularExpression(
            QStringLiteral("^(https?://)?(www\\.)?twitch\\.tv/")));
        name.remove(QLatin1Char('@'));
        name = name.section(QLatin1Char('/'), 0, 0);
        static const QRegularExpression valid(
            QStringLiteral("^[a-z0-9_]{1,25}$"));
        if (!valid.match(name).hasMatch() ||
            !list->findItems(name, Qt::MatchFixedString).isEmpty() ||
            list->count() >= MAX_CHANNELS)
        {
            return;
        }
        addItem(name, false);
        input->clear();
    };
    QObject::connect(add, &QPushButton::clicked, dialog, addName);
    QObject::connect(input, &QLineEdit::returnPressed, dialog, addName);
    QObject::connect(remove, &QPushButton::clicked, dialog, [list] {
        qDeleteAll(list->selectedItems());
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog,
                     &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, dialog,
                     [dialog, list, jump, browser] {
                         QStringList channels;
                         QStringList closing;
                         for (int i = 0; i < list->count(); ++i)
                         {
                             const auto *item = list->item(i);
                             channels.push_back(item->text());
                             if (item->checkState() == Qt::Checked)
                             {
                                 closing.push_back(item->text());
                             }
                         }
                         getSettings()->solrinoAutoOpenChannels = channels;
                         getSettings()->solrinoAutoCloseChannels = closing;
                         getSettings()->solrinoAutoOpenSwitch =
                             jump->isChecked();
                         getSettings()->solrinoAutoOpenBrowser =
                             browser->isChecked();
                         getSettings()->requestSave();
                         dialog->accept();
                         // Check the new list soon, not in a minute
                         QTimer::singleShot(1000, qApp, [] {
                             check();
                         });
                     });
    dialog->show();
}

}  // namespace chatterino
