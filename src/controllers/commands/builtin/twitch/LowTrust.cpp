// SPDX-FileCopyrightText: 2026 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/commands/builtin/twitch/LowTrust.hpp"

#include "Application.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/commands/CommandContext.hpp"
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

void addSuspiciousTreatment(const CommandContext &ctx, const QString &command,
                            const QString &usage, bool restrict)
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

    const auto target = targetName(ctx);
    if (target.isEmpty())
    {
        ctx.channel->addSystemMessage(usage);
        return;
    }

    auto currentUser = getApp()->getAccounts()->twitch.getCurrent();
    if (currentUser->isAnon())
    {
        ctx.channel->addSystemMessage("You must be logged in to " % command %
                                      " someone!");
        return;
    }

    auto roomId = ctx.twitchChannel->roomId();
    auto modId = currentUser->getUserId();
    getHelix()->getUserByName(
        target,
        [chan{ctx.channel}, roomId, modId, command, restrict](const auto &u) {
            getHelix()->addSuspiciousUser(
                roomId, modId, u.id, restrict,
                [chan, restrict, name = u.displayName] {
                    chan->addSystemMessage(
                        (restrict ? u"Restricted "_s : u"Monitored "_s) %
                        name %
                        (restrict ? u". Only mods can see their messages."_s
                                  : u". Their messages show a \"Monitored\" label to mods."_s));
                },
                [chan, command](const auto &err) {
                    chan->addSystemMessage("Failed to " % command % " user - " %
                                           err);
                });
        },
        [chan = ctx.channel, command] {
            chan->addSystemMessage("Failed to query user to " % command);
        });
}

void removeSuspiciousTreatment(const CommandContext &ctx,
                               const QString &command, const QString &usage)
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

    const auto target = targetName(ctx);
    if (target.isEmpty())
    {
        ctx.channel->addSystemMessage(usage);
        return;
    }

    auto currentUser = getApp()->getAccounts()->twitch.getCurrent();
    if (currentUser->isAnon())
    {
        ctx.channel->addSystemMessage("You must be logged in to " % command %
                                      " someone!");
        return;
    }

    auto roomId = ctx.twitchChannel->roomId();
    auto modId = currentUser->getUserId();
    getHelix()->getUserByName(
        target,
        [chan{ctx.channel}, roomId, modId, command](const auto &user) {
            getHelix()->removeSuspiciousUser(
                roomId, modId, user.id,
                [chan, name = user.displayName] {
                    chan->addSystemMessage(u"Removed low trust from "_s %
                                           name % u"."_s);
                },
                [chan, command](const auto &err) {
                    chan->addSystemMessage("Failed to " % command % " user - " %
                                           err);
                });
        },
        [chan = ctx.channel, command] {
            chan->addSystemMessage("Failed to query user to " % command);
        });
}

}

namespace chatterino::commands {

QString monitorUser(const CommandContext &ctx)
{
    const auto command = QStringLiteral("/monitor");
    const auto usage = QStringLiteral(
        R"(Usage: "/monitor <username>" - Mark a user as monitored.)");

    addSuspiciousTreatment(ctx, command, usage, false);

    return "";
}

QString restrictUser(const CommandContext &ctx)
{
    const auto command = QStringLiteral("/restrict");
    const auto usage = QStringLiteral(
        R"(Usage: "/restrict <username>" - Mark a user as restricted.)");

    addSuspiciousTreatment(ctx, command, usage, true);

    return "";
}

QString unmonitorUser(const CommandContext &ctx)
{
    const auto command = QStringLiteral("/unmonitor");
    const auto usage = QStringLiteral(
        R"(Usage: "/unmonitor <username>" - Remove a user from suspicious treatment.)");

    removeSuspiciousTreatment(ctx, command, usage);

    return "";
}

QString unrestrictUser(const CommandContext &ctx)
{
    const auto command = QStringLiteral("/unrestrict");
    const auto usage = QStringLiteral(
        R"(Usage: "/unrestrict <username>" - Remove a user from suspicious treatment.)");

    removeSuspiciousTreatment(ctx, command, usage);

    return "";
}

}
