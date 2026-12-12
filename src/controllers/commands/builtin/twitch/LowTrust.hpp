// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#pragma once

#include <memory>

class QString;

namespace chatterino {

struct CommandContext;
class Channel;
class TwitchChannel;

enum class LowTrustAction { Monitor, Restrict, Remove };

/// Chillerino: monitors, restricts or removes low trust from a user in a
/// Twitch channel, reporting the result in chat. Used by the commands and
/// the usercard's "Low trust" menu.
void setLowTrust(const std::shared_ptr<Channel> &channel,
                 TwitchChannel *twitchChannel, const QString &login,
                 LowTrustAction action);

}  // namespace chatterino

namespace chatterino::commands {

QString monitorUser(const CommandContext &ctx);

QString restrictUser(const CommandContext &ctx);

QString unmonitorUser(const CommandContext &ctx);

QString unrestrictUser(const CommandContext &ctx);

}  // namespace chatterino::commands
