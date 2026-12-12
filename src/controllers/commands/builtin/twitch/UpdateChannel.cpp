// SPDX-FileCopyrightText: 2023 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "controllers/commands/builtin/twitch/UpdateChannel.hpp"

#include "Application.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/commands/CommandContext.hpp"
#include "providers/kick/KickApi.hpp"
#include "providers/kick/KickChannel.hpp"
#include "providers/twitch/ChannelManagement.hpp"
#include "providers/twitch/TwitchChannel.hpp"

namespace {

using namespace chatterino;

/// Chillerino: Kick's API only changes the logged-in streamer's own channel
bool checkKickOwner(const CommandContext &ctx)
{
    if (!ctx.kickChannel->isBroadcaster())
    {
        ctx.channel->addSystemMessage(
            "Kick only lets you change your own channel's title and category.");
        return false;
    }
    return true;
}

QString kickError(const QString &error)
{
    if (error.contains("401") || error.contains("403") ||
        error.contains("Unauthorized", Qt::CaseInsensitive))
    {
        return "Kick refused it. Log into your Kick account again in "
               "Chillerino's settings, then try once more.";
    }
    return error;
}

}  // namespace

namespace chatterino::commands {

QString setTitle(const CommandContext &ctx)
{
    if (ctx.channel == nullptr)
    {
        return "";
    }

    if (ctx.words.size() < 2)
    {
        ctx.channel->addSystemMessage("Usage: /settitle <stream title>");
        return "";
    }

    if (ctx.kickChannel != nullptr)
    {
        if (!checkKickOwner(ctx))
        {
            return "";
        }
        const auto title = ctx.words.mid(1).join(" ").trimmed();
        getKickApi()->updateChannel(
            std::nullopt, title,
            [weak = std::weak_ptr<Channel>(ctx.channel),
             title](const auto &result) {
                auto channel = weak.lock();
                if (!channel)
                {
                    return;
                }
                channel->addSystemMessage(
                    result ? QString("Updated title to %1").arg(title)
                           : "Couldn't update the title: " +
                                 kickError(result.error()));
            });
        return "";
    }

    if (ctx.twitchChannel == nullptr)
    {
        ctx.channel->addSystemMessage(
            "Unable to set title of non-Twitch channel.");
        return "";
    }

    const auto title = ctx.words.mid(1).join(" ").trimmed();
    auto twitchChannel = std::dynamic_pointer_cast<TwitchChannel>(ctx.channel);

    ChannelManagement::updateTitle(
        twitchChannel, title,
        [channel{ctx.channel}, title] {
            channel->addSystemMessage(
                QString("Updated title to %1").arg(title));
        },
        [channel{ctx.channel}](const QString &error) {
            channel->addSystemMessage(error);
        });

    return "";
}

QString setGame(const CommandContext &ctx)
{
    if (ctx.channel == nullptr)
    {
        return "";
    }

    if (ctx.words.size() < 2)
    {
        ctx.channel->addSystemMessage("Usage: /setgame <stream game>");
        return "";
    }

    if (ctx.kickChannel != nullptr)
    {
        if (!checkKickOwner(ctx))
        {
            return "";
        }
        const auto name = ctx.words.mid(1).join(" ").trimmed();
        std::weak_ptr<Channel> weak = ctx.channel;
        getKickApi()->searchCategories(name, [weak, name](const auto &found) {
            auto channel = weak.lock();
            if (!channel)
            {
                return;
            }
            if (!found || found->empty())
            {
                channel->addSystemMessage(
                    found ? QString("No Kick category matches %1").arg(name)
                          : "Couldn't look up the category: " +
                                kickError(found.error()));
                return;
            }
            // An exact name wins, otherwise Kick's best match
            auto pick = found->front();
            for (const auto &category : *found)
            {
                if (category.name.compare(name, Qt::CaseInsensitive) == 0)
                {
                    pick = category;
                    break;
                }
            }
            getKickApi()->updateChannel(
                pick.id, std::nullopt,
                [weak, pickName = pick.name](const auto &result) {
                    if (auto channel = weak.lock())
                    {
                        channel->addSystemMessage(
                            result ? QString("Updated category to %1")
                                         .arg(pickName)
                                   : "Couldn't update the category: " +
                                         kickError(result.error()));
                    }
                });
        });
        return "";
    }

    if (ctx.twitchChannel == nullptr)
    {
        ctx.channel->addSystemMessage(
            "Unable to set game of non-Twitch channel.");
        return "";
    }

    const auto gameName = ctx.words.mid(1).join(" ");

    auto twitchChannel = std::dynamic_pointer_cast<TwitchChannel>(ctx.channel);
    auto accountChanged = std::make_shared<bool>(false);
    auto connection = std::make_shared<pajlada::Signals::ScopedConnection>(
        getApp()->getAccounts()->twitch.currentUserChanged.connect(
            [accountChanged] {
                *accountChanged = true;
            }));

    ChannelManagement::searchCategories(
        gameName,
        [channel{ctx.channel}, twitchChannel, gameName, accountChanged,
         connection](const std::vector<ChannelManagementCategory> &games) {
            if (*accountChanged)
            {
                channel->addSystemMessage("The Twitch account changed while "
                                          "looking up the category.");
                return;
            }
            if (games.empty())
            {
                channel->addSystemMessage("Game not found.");
                return;
            }

            auto matchedGame = games.at(0);

            if (games.size() > 1)
            {
                for (const auto &game : games)
                {
                    if (game.name.toLower() == gameName.toLower())
                    {
                        matchedGame = game;
                        break;
                    }
                }
            }

            ChannelManagement::updateCategory(
                twitchChannel, matchedGame,
                [channel, matchedGame] {
                    channel->addSystemMessage(
                        QString("Updated game to %1").arg(matchedGame.name));
                },
                [channel](const QString &error) {
                    channel->addSystemMessage(error);
                });
        },
        [channel{ctx.channel}](const QString &error) {
            channel->addSystemMessage(error);
        });

    return "";
}

}  // namespace chatterino::commands
