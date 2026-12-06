#include "widgets/dialogs/ClipBrowser.hpp"

#include "Application.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/commands/CommandContext.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "singletons/WindowManager.hpp"
#include "util/Twitch.hpp"
#include "widgets/Window.hpp"

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QLocale>
#include <QPixmap>
#include <QPushButton>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>

#include <algorithm>

namespace {

using namespace Qt::Literals::StringLiterals;

constexpr int PAGE_SIZE = 100;
constexpr int MAX_CLIPS = 1000;
constexpr int THUMB_WIDTH = 128;
constexpr int THUMB_HEIGHT = 72;

QString formatDuration(double seconds)
{
    const int total = qRound(seconds);
    if (total < 60)
    {
        return QString::number(total) + u"s"_s;
    }
    return u"%1:%2"_s.arg(total / 60).arg(total % 60, 2, 10, QChar('0'));
}

}  // namespace

namespace chatterino {

void ClipBrowser::showFor(const QString &login, const QString &userID,
                          ChannelPtr channel, QWidget *parent)
{
    auto *browser = new ClipBrowser(login, userID, std::move(channel), parent);
    browser->setAttribute(Qt::WA_DeleteOnClose);
    browser->show();
    browser->raise();
    browser->activateWindow();
}

ClipBrowser::ClipBrowser(QString login, QString userID, ChannelPtr channel,
                         QWidget *parent)
    : QDialog(parent)
    , login_(std::move(login))
    , userID_(std::move(userID))
    , channel_(channel)
{
    this->setWindowTitle(u"Clips - "_s + this->login_);
    this->resize(560, 640);

    auto *layout = new QVBoxLayout(this);

    auto *filters = new QHBoxLayout;
    this->search_ = new QLineEdit(this);
    this->search_->setPlaceholderText(u"Search titles and clippers"_s);
    this->search_->setClearButtonEnabled(true);
    filters->addWidget(this->search_, 1);

    this->period_ = new QComboBox(this);
    this->period_->addItem(u"Last 24 hours"_s, 1);
    this->period_->addItem(u"Last 7 days"_s, 7);
    this->period_->addItem(u"Last 30 days"_s, 30);
    this->period_->addItem(u"Last year"_s, 365);
    this->period_->addItem(u"All time"_s, 0);
    this->period_->setCurrentIndex(1);
    filters->addWidget(this->period_);

    this->sort_ = new QComboBox(this);
    this->sort_->addItem(u"Most viewed"_s);
    this->sort_->addItem(u"Newest"_s);
    filters->addWidget(this->sort_);
    layout->addLayout(filters);

    this->list_ = new QListWidget(this);
    this->list_->setIconSize(QSize(THUMB_WIDTH, THUMB_HEIGHT));
    this->list_->setUniformItemSizes(true);
    this->list_->setWordWrap(true);
    layout->addWidget(this->list_, 1);

    this->status_ = new QLabel(this);
    this->status_->setWordWrap(true);
    layout->addWidget(this->status_);

    auto *buttons = new QHBoxLayout;
    this->more_ = new QPushButton(u"Load more"_s, this);
    buttons->addWidget(this->more_);
    buttons->addStretch(1);
    this->open_ = new QPushButton(u"Open"_s, this);
    this->open_->setToolTip(u"Open the clip in your browser"_s);
    this->copy_ = new QPushButton(u"Copy link"_s, this);
    this->post_ = new QPushButton(u"Post in chat"_s, this);
    this->post_->setToolTip(u"Send the clip's link in this chat"_s);
    buttons->addWidget(this->open_);
    buttons->addWidget(this->copy_);
    buttons->addWidget(this->post_);
    layout->addLayout(buttons);

    QObject::connect(this->search_, &QLineEdit::textChanged, this, [this] {
        this->refreshList();
    });
    QObject::connect(this->period_, &QComboBox::currentIndexChanged, this,
                     [this] {
                         this->reload();
                     });
    QObject::connect(this->sort_, &QComboBox::currentIndexChanged, this,
                     [this] {
                         this->refreshList();
                     });
    QObject::connect(this->more_, &QPushButton::clicked, this, [this] {
        this->loadPage();
    });
    const auto openSelected = [this] {
        if (const auto *clip = this->selectedClip())
        {
            QDesktopServices::openUrl(QUrl(clip->url));
        }
    };
    QObject::connect(this->open_, &QPushButton::clicked, this, openSelected);
    QObject::connect(this->list_, &QListWidget::itemActivated, this,
                     openSelected);
    QObject::connect(this->copy_, &QPushButton::clicked, this, [this] {
        if (const auto *clip = this->selectedClip())
        {
            QApplication::clipboard()->setText(clip->url);
            this->status_->setText(u"Copied the link."_s);
        }
    });
    QObject::connect(this->post_, &QPushButton::clicked, this, [this] {
        const auto *clip = this->selectedClip();
        auto channel = this->channel_.lock();
        if (clip != nullptr && channel != nullptr)
        {
            channel->sendMessage(clip->url);
            this->status_->setText(u"Posted the link in chat."_s);
        }
    });
    QObject::connect(this->list_, &QListWidget::currentRowChanged, this,
                     [this] {
                         const bool selected = this->selectedClip() != nullptr;
                         this->open_->setEnabled(selected);
                         this->copy_->setEnabled(selected);
                         this->post_->setEnabled(selected &&
                                                 !this->channel_.expired());
                     });
    this->open_->setEnabled(false);
    this->copy_->setEnabled(false);
    this->post_->setEnabled(false);

    this->reload();
}

void ClipBrowser::reload()
{
    ++this->generation_;
    this->loading_ = false;
    this->clips_.clear();
    this->cursor_.clear();
    this->list_->clear();
    this->loadPage();
}

void ClipBrowser::loadPage()
{
    if (this->loading_ || this->clips_.size() >= MAX_CLIPS ||
        (!this->clips_.isEmpty() && this->cursor_.isEmpty()))
    {
        return;
    }

    const auto account = getApp()->getAccounts()->twitch.getCurrent();
    if (account->isAnon())
    {
        this->status_->setText(
            u"Log in to a Twitch account to browse clips."_s);
        return;
    }

    QUrlQuery query{
        {u"broadcaster_id"_s, this->userID_},
        {u"first"_s, QString::number(PAGE_SIZE)},
    };
    const int days = this->period_->currentData().toInt();
    if (days > 0)
    {
        const auto now = QDateTime::currentDateTimeUtc();
        query.addQueryItem(u"started_at"_s,
                           now.addDays(-days).toString(Qt::ISODate));
        query.addQueryItem(u"ended_at"_s, now.toString(Qt::ISODate));
    }
    if (!this->cursor_.isEmpty())
    {
        query.addQueryItem(u"after"_s, this->cursor_);
    }
    QUrl url(u"https://api.twitch.tv/helix/clips"_s);
    url.setQuery(query);

    this->loading_ = true;
    this->more_->setEnabled(false);
    this->status_->setText(u"Loading clips..."_s);
    const auto generation = this->generation_;

    NetworkRequest(url)
        .caller(this)
        .timeout(20000)
        .header("Client-ID", account->getOAuthClient())
        .header("Authorization", u"Bearer "_s + account->getOAuthToken())
        .onSuccess([this, generation](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            this->loading_ = false;
            const auto root = result.parseJson();
            for (const auto &value : root.value("data").toArray())
            {
                const auto obj = value.toObject();
                this->clips_.push_back(Clip{
                    .id = obj.value("id").toString(),
                    .url = obj.value("url").toString(),
                    .title = obj.value("title").toString().trimmed(),
                    .creator = obj.value("creator_name").toString(),
                    .thumbnailUrl = obj.value("thumbnail_url").toString(),
                    .createdAt = obj.value("created_at").toString(),
                    .views = obj.value("view_count").toInt(),
                    .duration = obj.value("duration").toDouble(),
                    .featured = obj.value("is_featured").toBool(),
                });
            }
            this->cursor_ = root.value("pagination")
                                .toObject()
                                .value("cursor")
                                .toString();
            this->refreshList();
        })
        .onError([this, generation](const NetworkResult &result) {
            if (generation != this->generation_)
            {
                return;
            }
            this->loading_ = false;
            this->more_->setEnabled(true);
            const auto message =
                result.parseJson().value("message").toString();
            this->status_->setText(
                u"Couldn't load clips: "_s +
                (message.isEmpty() ? result.formatError() : message));
        })
        .execute();
}

void ClipBrowser::refreshList()
{
    const auto search = this->search_->text().trimmed();
    QVector<int> shown;
    for (int i = 0; i < this->clips_.size(); ++i)
    {
        const auto &clip = this->clips_.at(i);
        if (search.isEmpty() ||
            clip.title.contains(search, Qt::CaseInsensitive) ||
            clip.creator.contains(search, Qt::CaseInsensitive))
        {
            shown.push_back(i);
        }
    }
    if (this->sort_->currentIndex() == 1)
    {
        std::ranges::stable_sort(shown, [this](int a, int b) {
            return this->clips_.at(a).createdAt > this->clips_.at(b).createdAt;
        });
    }

    const auto previous = this->selectedClip();
    const auto previousID = previous ? previous->id : QString{};
    this->list_->clear();
    const QLocale locale;
    for (const auto index : shown)
    {
        const auto &clip = this->clips_.at(index);
        const auto created =
            QDateTime::fromString(clip.createdAt, Qt::ISODate).toLocalTime();
        auto *item = new QListWidgetItem(this->list_);
        item->setText(clip.title + u"\n"_s + clip.creator + u" · "_s +
                      locale.toString(clip.views) + u" views · "_s +
                      formatDuration(clip.duration) + u" · "_s +
                      locale.toString(created.date(), QLocale::ShortFormat) +
                      (clip.featured ? u" · Featured"_s : QString{}));
        item->setToolTip(clip.title.toHtmlEscaped());
        item->setData(Qt::UserRole, index);
        item->setSizeHint(QSize(0, THUMB_HEIGHT + 8));
        if (auto it = this->thumbnails_.constFind(clip.thumbnailUrl);
            it != this->thumbnails_.cend())
        {
            item->setIcon(QIcon(*it));
        }
        else
        {
            this->loadThumbnail(index);
        }
        if (clip.id == previousID)
        {
            this->list_->setCurrentItem(item);
        }
    }

    const bool more = !this->cursor_.isEmpty() && this->clips_.size() < MAX_CLIPS;
    this->more_->setEnabled(more && !this->loading_);
    if (this->clips_.isEmpty())
    {
        this->status_->setText(u"No clips in this time range."_s);
    }
    else if (!search.isEmpty())
    {
        this->status_->setText(
            u"%1 of %2 loaded clips match.%3"_s.arg(shown.size())
                .arg(this->clips_.size())
                .arg(more ? u" Load more to search further."_s : QString{}));
    }
    else
    {
        this->status_->setText(
            u"%1 clips%2"_s.arg(this->clips_.size())
                .arg(more ? u" (more available)"_s : QString{}));
    }
}

void ClipBrowser::loadThumbnail(int index)
{
    const auto url = this->clips_.at(index).thumbnailUrl;
    if (url.isEmpty() || this->thumbnails_.contains(url))
    {
        return;
    }
    // Placeholder so it's only requested once
    this->thumbnails_.insert(url, QPixmap());
    NetworkRequest(url)
        .caller(this)
        .timeout(15000)
        .onSuccess([this, url](const NetworkResult &result) {
            QPixmap pixmap;
            if (!pixmap.loadFromData(result.getData()))
            {
                return;
            }
            pixmap = pixmap.scaled(THUMB_WIDTH, THUMB_HEIGHT,
                                   Qt::KeepAspectRatio,
                                   Qt::SmoothTransformation);
            this->thumbnails_.insert(url, pixmap);
            for (int row = 0; row < this->list_->count(); ++row)
            {
                auto *item = this->list_->item(row);
                const auto clipIndex = item->data(Qt::UserRole).toInt();
                if (clipIndex >= 0 && clipIndex < this->clips_.size() &&
                    this->clips_.at(clipIndex).thumbnailUrl == url)
                {
                    item->setIcon(QIcon(pixmap));
                }
            }
        })
        .execute();
}

const ClipBrowser::Clip *ClipBrowser::selectedClip() const
{
    const auto *item = this->list_->currentItem();
    if (item == nullptr)
    {
        return nullptr;
    }
    const auto index = item->data(Qt::UserRole).toInt();
    if (index < 0 || index >= this->clips_.size())
    {
        return nullptr;
    }
    return &this->clips_.at(index);
}

namespace commands {

QString openClipBrowser(const CommandContext &ctx)
{
    auto *parent = &getApp()->getWindows()->getMainWindow();
    auto channel = ctx.channel;

    if (ctx.words.size() >= 2)
    {
        auto name = ctx.words.at(1);
        stripChannelName(name);
        while (name.startsWith(u'@'))
        {
            name.remove(0, 1);
        }
        getHelix()->getUserByName(
            name,
            [channel, parent](const HelixUser &user) {
                ClipBrowser::showFor(user.login, user.id, channel, parent);
            },
            [channel, name] {
                if (channel)
                {
                    channel->addSystemMessage(
                        u"Couldn't find the Twitch channel "_s + name + u"."_s);
                }
            });
        return {};
    }

    if (ctx.twitchChannel == nullptr || ctx.twitchChannel->roomId().isEmpty())
    {
        if (channel)
        {
            channel->addSystemMessage(
                u"Usage: /clips [channel] - Browse and search a Twitch "
                u"channel's clips. Without a name, uses this chat's channel."_s);
        }
        return {};
    }

    ClipBrowser::showFor(ctx.twitchChannel->getName(),
                         ctx.twitchChannel->roomId(), channel, parent);
    return {};
}

}  // namespace commands

}  // namespace chatterino
