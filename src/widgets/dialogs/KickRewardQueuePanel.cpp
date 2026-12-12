#include "widgets/dialogs/KickRewardQueuePanel.hpp"

#include "providers/kick/KickApi.hpp"
#include "providers/kick/KickChannel.hpp"

#include <QHBoxLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QTimer>
#include <QVBoxLayout>

using namespace Qt::Literals::StringLiterals;

namespace {

QString kickRewardError(const QString &error)
{
    if (error.contains(u"401"_s) || error.contains(u"403"_s) ||
        error.contains(u"Unauthorized"_s, Qt::CaseInsensitive) ||
        error.contains(u"scope"_s, Qt::CaseInsensitive))
    {
        return u"Kick needs permission for rewards. Log into your Kick "
               u"account again in Chillerino's settings, then press Refresh."_s;
    }
    return error;
}

}  // namespace

namespace chatterino {

KickRewardQueuePanel::KickRewardQueuePanel(std::weak_ptr<Channel> channel,
                                           QWidget *parent)
    : QWidget(parent)
    , channel_(std::move(channel))
{
    auto *layout = new QVBoxLayout(this);

    auto *buttons = new QHBoxLayout;
    layout->addLayout(buttons);
    auto *refresh = new QPushButton(u"Refresh"_s, this);
    auto *acceptAll = new QPushButton(u"Accept all"_s, this);
    auto *rejectAll = new QPushButton(u"Reject all"_s, this);
    buttons->addWidget(refresh);
    buttons->addWidget(acceptAll);
    buttons->addWidget(rejectAll);
    buttons->addStretch(1);
    QObject::connect(refresh, &QPushButton::clicked, this, [this] {
        this->refresh();
    });
    QObject::connect(acceptAll, &QPushButton::clicked, this, [this] {
        this->manage(true, this->shownIDs_);
    });
    QObject::connect(rejectAll, &QPushButton::clicked, this, [this] {
        this->manage(false, this->shownIDs_);
    });

    this->status_ = new QLabel(this);
    this->status_->setWordWrap(true);
    layout->addWidget(this->status_);

    auto *scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto *content = new QWidget(scroll);
    this->list_ = new QVBoxLayout(content);
    this->list_->addStretch(1);
    scroll->setWidget(content);
    layout->addWidget(scroll, 1);

    this->timer_ = new QTimer(this);
    this->timer_->setInterval(15000);
    QObject::connect(this->timer_, &QTimer::timeout, this, [this] {
        this->refresh();
    });
}

void KickRewardQueuePanel::showEvent(QShowEvent *event)
{
    QWidget::showEvent(event);
    this->refresh();
    this->timer_->start();
}

void KickRewardQueuePanel::hideEvent(QHideEvent *event)
{
    QWidget::hideEvent(event);
    this->timer_->stop();
}

void KickRewardQueuePanel::setStatus(const QString &text)
{
    this->status_->setText(text);
    this->status_->setVisible(!text.isEmpty());
}

void KickRewardQueuePanel::refresh()
{
    auto channel =
        std::dynamic_pointer_cast<KickChannel>(this->channel_.lock());
    if (!channel)
    {
        return;
    }
    if (!channel->isBroadcaster())
    {
        this->setStatus(u"Kick only shows reward requests to the streamer, "
                        u"on their own channel."_s);
        return;
    }

    const int generation = ++this->generation_;
    QPointer<KickRewardQueuePanel> self(this);
    getKickApi()->getPendingRedemptions([self, generation](const auto &result) {
        if (!self || self->generation_ != generation)
        {
            return;
        }
        if (!result)
        {
            self->setStatus(u"Couldn't load reward requests: "_s +
                            kickRewardError(result.error()));
            return;
        }

        // Clear the old rows, keeping the stretch at the end
        while (self->list_->count() > 1)
        {
            auto *item = self->list_->takeAt(0);
            if (auto *widget = item->widget())
            {
                widget->deleteLater();
            }
            delete item;
        }
        self->shownIDs_.clear();

        std::vector<KickRedemption> flat;
        for (const auto &item : *result)
        {
            if (!item.grouped.empty())
            {
                flat.insert(flat.end(), item.grouped.begin(),
                            item.grouped.end());
            }
            else if (!item.id.isEmpty())
            {
                flat.push_back(item);
            }
        }

        for (const auto &redemption : flat)
        {
            auto *row = new QWidget;
            auto *rowLayout = new QHBoxLayout(row);
            rowLayout->setContentsMargins(0, 2, 0, 2);
            const auto who = !redemption.userName.isEmpty()
                                 ? redemption.userName
                                 : (redemption.userID != 0
                                        ? u"User #%1"_s.arg(redemption.userID)
                                        : u"Someone"_s);
            auto text = u"<b>%1</b> redeemed %2"_s.arg(
                who.toHtmlEscaped(),
                redemption.rewardTitle.isEmpty()
                    ? u"a reward"_s
                    : redemption.rewardTitle.toHtmlEscaped());
            if (!redemption.userInput.isEmpty())
            {
                text += u"<br>"_s + redemption.userInput.toHtmlEscaped();
            }
            auto *label = new QLabel(text, row);
            label->setWordWrap(true);
            label->setTextFormat(Qt::RichText);
            rowLayout->addWidget(label, 1);
            auto *accept = new QPushButton(u"Accept"_s, row);
            auto *reject = new QPushButton(u"Reject"_s, row);
            rowLayout->addWidget(accept);
            rowLayout->addWidget(reject);
            const auto id = redemption.id;
            QObject::connect(accept, &QPushButton::clicked, row, [self, id] {
                if (self)
                {
                    self->manage(true, {id});
                }
            });
            QObject::connect(reject, &QPushButton::clicked, row, [self, id] {
                if (self)
                {
                    self->manage(false, {id});
                }
            });
            self->list_->insertWidget(self->list_->count() - 1, row);
            self->shownIDs_.append(id);
        }

        self->setStatus(flat.empty() ? u"No reward requests waiting."_s
                                     : QString{});
    });
}

void KickRewardQueuePanel::manage(bool accept, const QStringList &ids)
{
    if (ids.isEmpty())
    {
        return;
    }
    QPointer<KickRewardQueuePanel> self(this);
    // Kick takes up to 25 at a time
    for (qsizetype start = 0; start < ids.size(); start += 25)
    {
        const auto batch = ids.mid(start, 25);
        const bool last = start + 25 >= ids.size();
        getKickApi()->manageRedemptions(
            accept, batch, [self, last](const auto &result) {
                if (!self)
                {
                    return;
                }
                if (!result)
                {
                    self->setStatus(u"Couldn't update the request: "_s +
                                    kickRewardError(result.error()));
                    return;
                }
                if (last)
                {
                    self->refresh();
                }
            });
    }
}

}  // namespace chatterino
