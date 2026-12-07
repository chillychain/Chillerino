#include "widgets/dialogs/BilibiliUserCard.hpp"

#include "common/Channel.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "messages/Message.hpp"
#include "providers/bilibili/BilibiliChannel.hpp"
#include "singletons/Settings.hpp"
#include "util/Helpers.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/splits/Split.hpp"

#include <QApplication>
#include <QClipboard>
#include <QCursor>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QJsonObject>
#include <QLabel>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPointer>
#include <QPushButton>
#include <QUrl>
#include <QVBoxLayout>

namespace chatterino {
using namespace Qt::Literals::StringLiterals;

namespace {

constexpr int AVATAR_SIZE = 64;

QPixmap roundAvatar(const QPixmap &source)
{
    QPixmap out(AVATAR_SIZE, AVATAR_SIZE);
    out.fill(Qt::transparent);
    QPainter painter(&out);
    painter.setRenderHint(QPainter::Antialiasing);
    QPainterPath path;
    path.addEllipse(0, 0, AVATAR_SIZE, AVATAR_SIZE);
    painter.setClipPath(path);
    painter.drawPixmap(0, 0,
                       source.scaled(AVATAR_SIZE, AVATAR_SIZE,
                                     Qt::KeepAspectRatioByExpanding,
                                     Qt::SmoothTransformation));
    return out;
}

}  // namespace

void BilibiliUserCard::showFor(const QString &key, const ChannelPtr &channel,
                               Split *split)
{
    if (key.isEmpty() || !channel)
    {
        return;
    }
    auto *card = new BilibiliUserCard(key, channel, split);
    const auto size = card->size();
    card->showAndMoveTo(QCursor::pos() - QPoint(size.width() / 2, 24),
                        widgets::BoundsChecking::DesiredPosition);
    card->raise();
    card->activateWindow();
}

BilibiliUserCard::BilibiliUserCard(const QString &key, ChannelPtr channel,
                                   Split *split)
    : DraggablePopup(getSettings()->autoCloseUserPopup, split)
    , key_(key)
    , source_(std::move(channel))
{
    this->setAttribute(Qt::WA_DeleteOnClose);
    this->resize(380, 420);

    auto *bilibili = dynamic_cast<BilibiliChannel *>(this->source_.get());
    BilibiliChannel::UserInfo info;
    if (bilibili)
    {
        info = bilibili->userInfo(key).value_or(BilibiliChannel::UserInfo{});
    }
    if (!key.startsWith(u"name:"_s))
    {
        this->uid_ = key.toLongLong();
    }
    this->name_ = info.name.isEmpty()
                      ? (key.startsWith(u"name:"_s) ? key.sliced(5) : key)
                      : info.name;
    this->setWindowTitle(this->name_ + u" - Bilibili usercard"_s);

    auto *container = this->getLayoutContainer();
    auto *layout = new QVBoxLayout(container);
    layout->setContentsMargins(8, 8, 8, 8);

    auto *top = new QHBoxLayout;
    this->avatar_ = new QLabel;
    this->avatar_->setFixedSize(AVATAR_SIZE, AVATAR_SIZE);
    top->addWidget(this->avatar_);

    auto *text = new QVBoxLayout;
    this->nameLabel_ = new QLabel(this->name_);
    auto font = this->nameLabel_->font();
    font.setBold(true);
    font.setPointSizeF(font.pointSizeF() * 1.3);
    this->nameLabel_->setFont(font);
    this->nameLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    text->addWidget(this->nameLabel_);

    this->detailsLabel_ = new QLabel;
    this->detailsLabel_->setWordWrap(true);
    this->detailsLabel_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    QStringList details;
    if (this->uid_ != 0)
    {
        details << u"User ID: "_s + QString::number(this->uid_);
    }
    else
    {
        details << u"Bilibili hides this chatter's ID. Log in to Bilibili in "
                   u"Settings > Chillerino to see it."_s;
    }
    if (!info.roles.isEmpty())
    {
        details << info.roles;
    }
    this->detailsLabel_->setText(details.join(u"\n"_s));
    text->addWidget(this->detailsLabel_);
    text->addStretch(1);
    top->addLayout(text, 1);
    layout->addLayout(top);

    auto *buttons = new QHBoxLayout;
    auto *profile = new QPushButton(u"Bilibili profile"_s);
    profile->setEnabled(this->uid_ != 0);
    QObject::connect(profile, &QPushButton::clicked, this, [this] {
        QDesktopServices::openUrl(QUrl(u"https://space.bilibili.com/"_s +
                                       QString::number(this->uid_)));
    });
    auto *copyName = new QPushButton(u"Copy name"_s);
    QObject::connect(copyName, &QPushButton::clicked, this, [this] {
        QApplication::clipboard()->setText(this->name_);
    });
    buttons->addWidget(profile);
    buttons->addWidget(copyName);
    if (this->uid_ != 0)
    {
        auto *copyID = new QPushButton(u"Copy ID"_s);
        QObject::connect(copyID, &QPushButton::clicked, this, [this] {
            QApplication::clipboard()->setText(QString::number(this->uid_));
        });
        buttons->addWidget(copyID);
    }
    buttons->addStretch(1);
    layout->addLayout(buttons);

    // Their messages in this chat, as they arrive too
    auto mirror = std::make_shared<Channel>(this->source_->getName(),
                                            Channel::Type::None);
    for (const auto &message : this->source_->getMessageSnapshot())
    {
        if (this->isTheirs(message))
        {
            mirror->addMessage(message, MessageContext::Repost);
        }
    }
    if (mirror->getMessageSnapshot().empty())
    {
        mirror->addSystemMessage(u"No messages from "_s + this->name_ +
                                 u" in this chat yet."_s);
    }
    const std::weak_ptr<Channel> weakMirror = mirror;
    this->signalHolder_.managedConnect(
        this->source_->messageAppended,
        [this, weakMirror](MessagePtr &message, std::optional<MessageFlags>) {
            if (!this->isTheirs(message))
            {
                return;
            }
            if (auto shared = weakMirror.lock())
            {
                shared->addMessage(message, MessageContext::Repost);
            }
        });
    this->shown_ = mirror;

    this->view_ = new ChannelView(this, split, ChannelView::Context::UserCard,
                                  getSettings()->scrollbackUsercardLimit);
    this->view_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    this->view_->setSourceChannel(this->source_);
    this->view_->setChannel(this->shown_);
    layout->addWidget(this->view_, 1);

    if (!info.face.isEmpty())
    {
        this->loadAvatar(info.face);
    }
    this->loadProfile();
}

bool BilibiliUserCard::isTheirs(const MessagePtr &message) const
{
    if (!message || message->platform != MessagePlatform::Bilibili ||
        message->flags.has(MessageFlag::System))
    {
        return false;
    }
    if (this->uid_ != 0)
    {
        return message->userID == QString::number(this->uid_);
    }
    return message->loginName == this->name_;
}

void BilibiliUserCard::loadProfile()
{
    if (this->uid_ == 0)
    {
        return;
    }
    QPointer self(this);
    NetworkRequest(
        QUrl(u"https://api.live.bilibili.com/live_user/v1/Master/info?uid="_s +
             QString::number(this->uid_)))
        .manualCookies()
        .caller(this)
        .timeout(15000)
        .header("Referer", "https://live.bilibili.com/")
        .onSuccess([self](const NetworkResult &result) {
            if (!self)
            {
                return;
            }
            const auto data = result.parseJson()["data"_L1].toObject();
            const auto info = data["info"_L1].toObject();
            const auto name = info["uname"_L1].toString();
            if (!name.isEmpty())
            {
                self->name_ = name;
                self->nameLabel_->setText(name);
                self->setWindowTitle(name + u" - Bilibili usercard"_s);
            }
            QStringList extra;
            const auto followers = data["follower_num"_L1].toVariant();
            if (followers.isValid() && !followers.isNull())
            {
                extra << localizeNumbers(followers.toLongLong()) +
                             u" followers"_s;
            }
            const auto room = data["room_id"_L1].toVariant().toLongLong();
            if (room > 0)
            {
                extra << u"Live room "_s + QString::number(room);
            }
            const auto verify =
                info["official_verify"_L1]["desc"_L1].toString();
            if (!verify.isEmpty())
            {
                extra << verify;
            }
            if (!extra.isEmpty())
            {
                self->detailsLabel_->setText(self->detailsLabel_->text() +
                                             u"\n"_s + extra.join(u" · "_s));
            }
            const auto face = info["face"_L1].toString();
            if (!face.isEmpty())
            {
                self->loadAvatar(face);
            }
        })
        .execute();
}

void BilibiliUserCard::loadAvatar(const QString &rawUrl)
{
    auto url = rawUrl;
    if (url.startsWith(u"http://"_s))
    {
        url = u"https://"_s + url.sliced(7);
    }
    if (!url.startsWith(u"https://"_s))
    {
        return;
    }
    // Bilibili's image servers can resize; ask for a small picture
    if (!url.contains(u'@'))
    {
        url += u"@128w_128h.png"_s;
    }
    QPointer self(this);
    NetworkRequest(QUrl(url))
        .caller(this)
        .timeout(15000)
        .maximumResponseSize(5 * 1024 * 1024)
        .header("Referer", "https://live.bilibili.com/")
        .onSuccess([self](const NetworkResult &result) {
            if (!self)
            {
                return;
            }
            QPixmap pixmap;
            if (pixmap.loadFromData(result.getData()) && !pixmap.isNull())
            {
                self->avatar_->setPixmap(roundAvatar(pixmap));
            }
        })
        .execute();
}

}  // namespace chatterino
