// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/commands/builtin/twitch/LowTrust.hpp"

#include "Application.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/commands/builtin/youtube/ModerationActions.hpp"
#include "controllers/commands/Command.hpp"
#include "controllers/commands/CommandContext.hpp"
#include "controllers/commands/CommandController.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "util/Twitch.hpp"

#include <QRegularExpression>
#include <QStringBuilder>

namespace {

using namespace chatterino;
using namespace Qt::Literals::StringLiterals;

/// Chillerino: the username after the command. Copes with names pasted with
/// odd spaces or invisible characters, and with a leading @.
QString targetName(const CommandContext &ctx)
{
    auto text = ctx.rawText;
    // Twitch's "send the same message again" marker and other invisible bits
    text.remove(QString::fromUtf16(u"\U000E0000"));
    static const QRegularExpression invisible(
        QStringLiteral("[\\x{200B}-\\x{200D}\\x{2060}\\x{FEFF}]"));
    text.remove(invisible);
    static const QRegularExpression spaces(QStringLiteral("[\\s\\x{00A0}]+"));
    const auto parts = text.split(spaces, Qt::SkipEmptyParts);
    if (parts.size() < 2)
    {
        return {};
    }
    auto name = parts.at(1);
    stripChannelName(name);
    while (name.startsWith(u'@'))
    {
        name.remove(0, 1);
    }
    return name;
}

/// The usage message, plus why the name may be missing: a custom command
/// with the same name runs first and can drop what's typed after it
QString usageWithHint(const QString &usage, const QString &command)
{
    for (const auto &custom : getApp()->getCommands()->items)
    {
        if (custom.name.compare(command, Qt::CaseInsensitive) == 0 ||
            custom.name.compare(command.mid(1), Qt::CaseInsensitive) == 0)
        {
            return usage % u" (You have a custom command called "_s %
                   custom.name %
                   u" in Settings > Commands, which runs instead of this "
                   u"one. Rename or remove it to use the built-in command.)"_s;
        }
    }
    return usage;
}

void runCommand(const CommandContext &ctx, const QString &command,
                const QString &usage, LowTrustAction action)
{
    if (ctx.twitchChannel == nullptr)
    {
        const QString error =
            "The " % command % " command only works in Twitch channels";
        if (ctx.channel != nullptr)
        {
            ctx.channel->addSystemMessage(error);
        }
        else
        {
            qCWarning(chatterinoCommands) << "Error parsing command:" << error;
        }
        return;
    }

    auto target = targetName(ctx);
    if (target.isEmpty() && ctx.words.size() >= 2)
    {
        target = ctx.words.at(1);
        stripChannelName(target);
    }
    if (target.isEmpty())
    {
        ctx.channel->addSystemMessage(usageWithHint(usage, command));
        return;
    }

    setLowTrust(ctx.channel, ctx.twitchChannel, target, action);
}

}  // namespace

namespace chatterino {

void setLowTrust(const std::shared_ptr<Channel> &channel,
                 TwitchChannel *twitchChannel, const QString &login,
                 LowTrustAction action)
{
    if (channel == nullptr || twitchChannel == nullptr)
    {
        return;
    }
    auto currentUser = getApp()->getAccounts()->twitch.getCurrent();
    if (currentUser->isAnon())
    {
        channel->addSystemMessage(
            u"You must be logged in to change someone's low trust status."_s);
        return;
    }
    const auto roomId = twitchChannel->roomId();
    const auto modId = currentUser->getUserId();
    std::weak_ptr<Channel> weak = channel;

    getHelix()->getUserByName(
        login,
        [weak, roomId, modId, action](const HelixUser &user) {
            const auto report = [weak](const QString &text) {
                if (auto chan = weak.lock())
                {
                    chan->addSystemMessage(text);
                }
            };
            const auto failed = [report](const QString &error) {
                report(u"Couldn't change low trust status: "_s % error);
            };
            if (action == LowTrustAction::Remove)
            {
                getHelix()->removeSuspiciousUser(
                    roomId, modId, user.id,
                    [report, name = user.displayName] {
                        report(u"Removed low trust from "_s % name % u"."_s);
                    },
                    failed);
                return;
            }
            const bool restrict = action == LowTrustAction::Restrict;
            getHelix()->addSuspiciousUser(
                roomId, modId, user.id, restrict,
                [report, restrict, name = user.displayName] {
                    report(restrict
                               ? u"Restricted "_s % name %
                                     u". Only mods can see their messages."_s
                               : u"Monitored "_s % name %
                                     u". Their messages show a \"Monitored\" "
                                     u"label to mods."_s);
                },
                failed);
        },
        [weak, login] {
            if (auto chan = weak.lock())
            {
                chan->addSystemMessage(u"Couldn't find the Twitch user "_s %
                                       login % u"."_s);
            }
        });
}

}  // namespace chatterino

namespace chatterino::commands {

QString monitorUser(const CommandContext &ctx)
{
    const auto command = QStringLiteral("/monitor");
    const auto usage = QStringLiteral(
        R"(Usage: "/monitor <username>" - Mark a user as monitored.)");

    if (ctx.youtubeChannel != nullptr)
    {
        return doYouTubeMonitor(ctx, true);
    }
    runCommand(ctx, command, usage, LowTrustAction::Monitor);

    return "";
}

QString restrictUser(const CommandContext &ctx)
{
    const auto command = QStringLiteral("/restrict");
    const auto usage = QStringLiteral(
        R"(Usage: "/restrict <username>" - Mark a user as restricted.)");

    runCommand(ctx, command, usage, LowTrustAction::Restrict);

    return "";
}

QString unmonitorUser(const CommandContext &ctx)
{
    const auto command = QStringLiteral("/unmonitor");
    const auto usage = QStringLiteral(
        R"(Usage: "/unmonitor <username>" - Remove a user from suspicious treatment.)");

    if (ctx.youtubeChannel != nullptr)
    {
        return doYouTubeMonitor(ctx, false);
    }
    runCommand(ctx, command, usage, LowTrustAction::Remove);

    return "";
}

QString unrestrictUser(const CommandContext &ctx)
{
    const auto command = QStringLiteral("/unrestrict");
    const auto usage = QStringLiteral(
        R"(Usage: "/unrestrict <username>" - Remove a user from suspicious treatment.)");

    runCommand(ctx, command, usage, LowTrustAction::Remove);

    return "";
}

}  // namespace chatterino::commands
