#include "controllers/highlights/FilterHighlights.hpp"

#include "common/Channel.hpp"
#include "controllers/filters/FilterRecord.hpp"
#include "controllers/filters/lang/Filter.hpp"
#include "controllers/highlights/HighlightChannelScope.hpp"
#include "controllers/highlights/HighlightPhrase.hpp"
#include "messages/Message.hpp"
#include "singletons/Settings.hpp"

#include <memory>
#include <vector>

namespace chatterino {

namespace {

struct Compiled {
    HighlightPhrase phrase;
    std::shared_ptr<FilterRecord> filter;
};

std::vector<Compiled> &compiled()
{
    static std::vector<Compiled> items;
    static bool dirty = true;
    static bool connected = false;
    if (!connected)
    {
        connected = true;
        // Lives as long as the app; settings outlive every channel
        std::ignore =
            getSettings()->highlightedFilters.delayedItemsChanged.connect([] {
                dirty = true;
            });
    }
    if (dirty)
    {
        dirty = false;
        items.clear();
        for (const auto &phrase : *getSettings()->highlightedFilters.readOnly())
        {
            if (phrase.getPattern().trimmed().isEmpty())
            {
                continue;
            }
            auto filter = std::make_shared<FilterRecord>(
                QStringLiteral("highlight"), phrase.getPattern());
            if (filter->valid())
            {
                items.push_back({phrase, std::move(filter)});
            }
        }
    }
    return items;
}

}  // namespace

bool isValidHighlightFilter(const QString &text, QString *error)
{
    auto result = filters::Filter::fromString(text);
    if (std::holds_alternative<filters::FilterError>(result))
    {
        if (error)
        {
            *error = std::get<filters::FilterError>(result).message;
        }
        return false;
    }
    return true;
}

std::optional<FilterHighlightResult> applyFilterHighlights(Channel *channel,
                                                           Message &message)
{
    const auto &items = compiled();
    if (items.empty() || message.flags.has(MessageFlag::Highlighted) ||
        message.flags.hasAny(
            {MessageFlag::System, MessageFlag::Timeout, MessageFlag::Whisper}))
    {
        return std::nullopt;
    }
    if (getSettings()->isBlacklistedUser(message.loginName))
    {
        return std::nullopt;
    }
    const auto channelName = normalizeHighlightChannelName(channel->getName());
    for (const auto &item : items)
    {
        if (!item.phrase.getChannelScope().appliesToNormalized(message.platform,
                                                               channelName))
        {
            continue;
        }
        if (!item.filter->filter(filters::RunContext(message, channel)))
        {
            continue;
        }
        message.flags.set(MessageFlag::Highlighted);
        message.highlightColor = item.phrase.getColor();
        // Reposted to mentions by the channel, so the flag isn't set here:
        // some chats repost flagged messages themselves after adding them
        FilterHighlightResult result;
        if (message.flags.hasAny({MessageFlag::DoNotTriggerNotification,
                                  MessageFlag::RecentMessage}))
        {
            return result;
        }
        result.showInMentions = item.phrase.showInMentions();
        HighlightAlert alert;
        alert.windowAlert = item.phrase.hasAlert();
        alert.playSound = item.phrase.hasSound();
        if (item.phrase.hasCustomSound())
        {
            alert.customSound = item.phrase.getSoundUrl();
        }
        alert.isPing = item.phrase.showPingPopup(false);
        if (auto color = item.phrase.getColor())
        {
            alert.pingColor = *color;
        }
        result.alert = alert;
        return result;
    }
    return std::nullopt;
}

}  // namespace chatterino
