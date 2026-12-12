#pragma once

class QString;

namespace chatterino {

struct CommandContext;

}

namespace chatterino::commands {

/// Chillerino: Bilibili mutes (禁言) for /ban, /timeout and /unban. They
/// return false when the channel isn't a Bilibili room
bool doBilibiliBan(const CommandContext &ctx);
bool doBilibiliTimeout(const CommandContext &ctx);
bool doBilibiliUnban(const CommandContext &ctx);

}  // namespace chatterino::commands
