#include "widgets/dialogs/YouTubePollDialog.hpp"

#include "providers/youtube/YouTubeChannel.hpp"

#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QVBoxLayout>

using namespace Qt::Literals::StringLiterals;

namespace chatterino {

YouTubePollPanel::YouTubePollPanel(std::weak_ptr<Channel> channel,
                                   QWidget *parent)
    : QWidget(parent)
    , channel_(std::move(channel))
{
    auto *layout = new QVBoxLayout(this);
    auto *form = new QFormLayout;
    layout->addLayout(form);

    this->question_ = new QLineEdit(this);
    this->question_->setMaxLength(100);
    this->question_->setPlaceholderText(u"Ask a question"_s);
    form->addRow(u"Question"_s, this->question_);
    QObject::connect(this->question_, &QLineEdit::textChanged, this, [this] {
        this->updateStartButton();
    });

    for (int i = 0; i < 4; ++i)
    {
        auto *option = new QLineEdit(this);
        option->setMaxLength(35);
        option->setPlaceholderText(i < 2 ? u"Required"_s : u"Optional"_s);
        form->addRow(u"Option %1"_s.arg(i + 1), option);
        QObject::connect(option, &QLineEdit::textChanged, this, [this] {
            this->updateStartButton();
        });
        this->options_.push_back(option);
    }

    auto *buttons = new QHBoxLayout;
    layout->addLayout(buttons);
    auto *start = new QPushButton(u"Start poll"_s, this);
    auto *end = new QPushButton(u"End poll"_s, this);
    buttons->addWidget(start);
    buttons->addWidget(end);
    buttons->addStretch(1);
    this->startButton_ = start;
    QObject::connect(start, &QPushButton::clicked, this, [this] {
        this->start();
    });
    QObject::connect(end, &QPushButton::clicked, this, [this] {
        if (auto channel = this->channel())
        {
            channel->endPoll();
            this->status_->setText(u"Ending the poll..."_s);
        }
    });

    this->status_ = new QLabel(
        u"Only the channel owner can run polls on YouTube. Results show in "
        u"the banner above chat."_s,
        this);
    this->status_->setWordWrap(true);
    layout->addWidget(this->status_);
    layout->addStretch(1);

    this->updateStartButton();
}

std::shared_ptr<YouTubeChannel> YouTubePollPanel::channel() const
{
    return std::dynamic_pointer_cast<YouTubeChannel>(this->channel_.lock());
}

void YouTubePollPanel::updateStartButton()
{
    int filled = 0;
    for (auto *option : this->options_)
    {
        filled += option->text().trimmed().isEmpty() ? 0 : 1;
    }
    this->startButton_->setEnabled(
        !this->question_->text().trimmed().isEmpty() && filled >= 2);
}

void YouTubePollPanel::start()
{
    auto channel = this->channel();
    if (!channel)
    {
        return;
    }
    QStringList options;
    for (auto *option : this->options_)
    {
        if (!option->text().trimmed().isEmpty())
        {
            options.append(option->text().trimmed());
        }
    }
    channel->startPoll(this->question_->text().trimmed(), options);
    this->status_->setText(u"Starting the poll..."_s);
}

YouTubePollDialog::YouTubePollDialog(std::weak_ptr<Channel> channel,
                                     QWidget *parent)
    : QDialog(parent)
{
    this->setAttribute(Qt::WA_DeleteOnClose);
    this->setWindowTitle(u"YouTube poll"_s);
    auto *layout = new QVBoxLayout(this);
    layout->addWidget(new YouTubePollPanel(std::move(channel), this));
    auto *close = new QDialogButtonBox(QDialogButtonBox::Close, this);
    QObject::connect(close, &QDialogButtonBox::rejected, this, &QDialog::close);
    layout->addWidget(close);
    this->resize(380, 300);
}

void YouTubePollDialog::showDialog(YouTubeChannel *channel, QWidget *parent)
{
    if (channel == nullptr)
    {
        return;
    }
    auto *dialog = new YouTubePollDialog(channel->weakFromThis(), parent);
    dialog->setWindowFlag(Qt::Window);
    dialog->show();
    dialog->raise();
    dialog->activateWindow();
}

}  // namespace chatterino
