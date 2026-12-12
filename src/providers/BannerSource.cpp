#include "providers/BannerSource.hpp"

#include <algorithm>
#include <limits>

namespace chatterino {

BannerSource::BannerSource()
{
    for (auto *timer :
         {&this->pinExpiry_, &this->pollExpiry_, &this->predictionExpiry_})
    {
        timer->setSingleShot(true);
    }
    QObject::connect(&this->pinExpiry_, &QTimer::timeout, [this] {
        this->clearBannerPin();
    });
    QObject::connect(&this->pollExpiry_, &QTimer::timeout, [this] {
        this->clearBannerPoll();
    });
    QObject::connect(&this->predictionExpiry_, &QTimer::timeout, [this] {
        this->clearBannerPrediction();
    });
}

BannerSource::~BannerSource() = default;

const BannerSource::State &BannerSource::bannerState() const
{
    return this->bannerState_;
}

void BannerSource::schedule(QTimer &timer, const QDateTime &at)
{
    timer.stop();
    if (!at.isValid())
    {
        return;
    }
    const auto remaining = QDateTime::currentDateTimeUtc().msecsTo(at);
    // QTimer takes an int; a longer wait fires early and is harmless since
    // every update reschedules
    timer.start(static_cast<int>(
        std::clamp<qint64>(remaining, 0, std::numeric_limits<int>::max())));
}

void BannerSource::setBannerPin(TwitchChannel::PinnedMessage pin,
                                MessagePtr message)
{
    if (pin.endsAt)
    {
        schedule(this->pinExpiry_, *pin.endsAt);
    }
    else
    {
        this->pinExpiry_.stop();
    }
    this->bannerState_.pin = std::move(pin);
    this->bannerState_.pinMessage = std::move(message);
    this->bannerStateChanged.invoke();
}

void BannerSource::clearBannerPin()
{
    this->pinExpiry_.stop();
    if (!this->bannerState_.pin && !this->bannerState_.pinMessage)
    {
        return;
    }
    this->bannerState_.pin.reset();
    this->bannerState_.pinMessage.reset();
    this->bannerStateChanged.invoke();
}

void BannerSource::setBannerPoll(TwitchChannel::PollEvent poll,
                                 QDateTime hideAt)
{
    schedule(this->pollExpiry_, hideAt);
    this->bannerState_.poll = std::move(poll);
    this->bannerStateChanged.invoke();
}

void BannerSource::clearBannerPoll()
{
    this->pollExpiry_.stop();
    if (!this->bannerState_.poll)
    {
        return;
    }
    this->bannerState_.poll.reset();
    this->bannerStateChanged.invoke();
}

void BannerSource::setBannerPrediction(
    TwitchChannel::PredictionEvent prediction, QDateTime hideAt)
{
    schedule(this->predictionExpiry_, hideAt);
    this->bannerState_.prediction = std::move(prediction);
    this->bannerStateChanged.invoke();
}

void BannerSource::clearBannerPrediction()
{
    this->predictionExpiry_.stop();
    if (!this->bannerState_.prediction)
    {
        return;
    }
    this->bannerState_.prediction.reset();
    this->bannerStateChanged.invoke();
}

}  // namespace chatterino
