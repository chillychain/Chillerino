#include "controllers/commands/builtin/bilibili/ModerationActions.hpp"

#include "controllers/commands/CommandContext.hpp"
#include "providers/bilibili/BilibiliChannel.hpp"
#include "util/Helpers.hpp"

#include <QString>

#include <algorithm>
#include <cmath>

using namespace Qt::Literals::StringLiterals;

namespace {

using namespace chatterino;

BilibiliChannel *bilibiliChannel(const CommandContext &ctx)
{
    return dynamic_cast<BilibiliChannel *>(ctx.channel.get());
}

}  // namespace

namespace chatterino::commands {

bool doBilibiliBan(const CommandContext &ctx)
{
    auto *channel = bilibiliChannel(ctx);
    if (channel == nullptr)
    {
        return false;
    }
    if (ctx.words.size() < 2)
    {
        channel->addSystemMessage(
            u"Usage: /ban <name|id:uid> - mutes a chatter in this room for "
            u"good."_s);
        return true;
    }
    channel->muteUser(channel->findUser(ctx.words.at(1)), -1);
    return true;
}

bool doBilibiliTimeout(const CommandContext &ctx)
{
    auto *channel = bilibiliChannel(ctx);
    if (channel == nullptr)
    {
        return false;
    }
    if (ctx.words.size() < 2)
    {
        channel->addSystemMessage(
            u"Usage: /timeout <name|id:uid> [duration] - mutes a chatter. "
            u"Bilibili counts in whole hours, so shorter times round up to an "
            u"hour."_s);
        return true;
    }
    int hours = 1;
    if (ctx.words.size() > 2)
    {
        const auto seconds = parseDurationToSeconds(ctx.words.at(2));
        if (seconds > 0)
        {
            hours = std::max(1, static_cast<int>(std::ceil(seconds / 3600.0)));
        }
    }
    channel->muteUser(channel->findUser(ctx.words.at(1)), hours);
    return true;
}

bool doBilibiliUnban(const CommandContext &ctx)
{
    auto *channel = bilibiliChannel(ctx);
    if (channel == nullptr)
    {
        return false;
    }
    if (ctx.words.size() < 2)
    {
        channel->addSystemMessage(u"Usage: /unban <name|id:uid>"_s);
        return true;
    }
    const auto uid = channel->findUser(ctx.words.at(1));
    if (uid == 0)
    {
        channel->addSystemMessage(
            u"That chatter isn't known in this room yet."_s);
        return true;
    }
    channel->unmuteUser(uid);
    return true;
}

}  // namespace chatterino::commands
