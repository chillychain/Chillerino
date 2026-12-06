#pragma once

#include "messages/MessageBuilder.hpp"

#include <optional>

namespace chatterino {

class Channel;
struct Message;

/// Chillerino: highlights whose rule is a filter (like author.live or
/// author.new_account) instead of words. Settings > Highlights > Filters.
///
/// Runs on a message just before it's added to its channel. Returns what to
/// alert with when a filter highlight matched.
struct FilterHighlightResult {
    HighlightAlert alert;
    bool showInMentions = false;
};
std::optional<FilterHighlightResult> applyFilterHighlights(Channel *channel,
                                                           Message &message);

/// Whether a filter's text is valid; fills `error` when it isn't
bool isValidHighlightFilter(const QString &text, QString *error = nullptr);

}  // namespace chatterino
