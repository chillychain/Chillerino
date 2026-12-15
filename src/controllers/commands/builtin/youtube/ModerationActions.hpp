#pragma once

class QString;

namespace chatterino {

struct CommandContext;

}

namespace chatterino::commands {

QString doYouTubeBan(const CommandContext &ctx);

QString doYouTubeTimeout(const CommandContext &ctx);

QString doYouTubeUnban(const CommandContext &ctx);

QString doYouTubeDelete(const CommandContext &ctx);

/// Chillerino: /mod and /unmod, /poll and /endpoll on YouTube
QString doYouTubeMod(const CommandContext &ctx, bool moderator);
QString doYouTubePoll(const CommandContext &ctx);
QString doYouTubeEndPoll(const CommandContext &ctx);

/// Chillerino: /monitor and /unmonitor on YouTube, kept on this computer
QString doYouTubeMonitor(const CommandContext &ctx, bool monitored);
}  // namespace chatterino::commands
