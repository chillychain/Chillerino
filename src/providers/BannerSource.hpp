#pragma once

#include "providers/twitch/TwitchChannel.hpp"

#include <pajlada/signals/signal.hpp>
#include <QDateTime>
#include <QTimer>

#include <optional>

namespace chatterino {

/// What the banners above chat show, in Twitch's shapes
struct BannerState {
    std::optional<TwitchChannel::PinnedMessage> pin;
    /// The pinned chat message, built by the platform (not for Twitch)
    MessagePtr pinMessage;
    std::optional<TwitchChannel::PollEvent> poll;
    std::optional<TwitchChannel::PredictionEvent> prediction;
};

/// Chillerino: pinned messages, polls and predictions of platforms other than
/// Twitch, kept in Twitch's shapes so the same banners can show them
class BannerSource
{
public:
    using State = BannerState;

    const State &bannerState() const;

    /// Fired whenever the pin, poll or prediction changes
    pajlada::Signals::NoArgSignal bannerStateChanged;

    /// The pin goes away by itself at pin.endsAt, if it's set
    void setBannerPin(TwitchChannel::PinnedMessage pin, MessagePtr message);
    void clearBannerPin();

    /// The poll goes away by itself at hideAt, if it's valid
    void setBannerPoll(TwitchChannel::PollEvent poll, QDateTime hideAt = {});
    void clearBannerPoll();

    /// The prediction goes away by itself at hideAt, if it's valid
    void setBannerPrediction(TwitchChannel::PredictionEvent prediction,
                             QDateTime hideAt = {});
    void clearBannerPrediction();

protected:
    BannerSource();
    virtual ~BannerSource();

private:
    static void schedule(QTimer &timer, const QDateTime &at);

    State bannerState_;
    QTimer pinExpiry_;
    QTimer pollExpiry_;
    QTimer predictionExpiry_;
};

}  // namespace chatterino
