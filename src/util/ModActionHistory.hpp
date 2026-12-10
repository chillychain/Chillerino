#pragma once

#include "common/Channel.hpp"
#include "messages/Message.hpp"

#include <vector>

namespace chatterino::modhistory {

/// Chillerino: mod actions are saved per channel (the last few hundred), so
/// the Mod Actions window can show ones from before Chillerino joined.

/// Whether a message is a mod action worth saving
bool isModAction(const Message &message);

/// Saves a mod action for this channel (Twitch, YouTube, Kick, TikTok)
void record(const Channel &channel, const MessagePtr &message);

/// Saved mod actions for this channel, oldest first
std::vector<MessagePtr> load(const Channel &channel);

}  // namespace chatterino::modhistory
