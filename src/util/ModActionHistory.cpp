#include "util/ModActionHistory.hpp"

#include "Application.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageFlag.hpp"
#include "singletons/Paths.hpp"
#include "util/CombinePath.hpp"

#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

namespace chatterino::modhistory {

namespace {

constexpr int KEEP = 300;

QString platformName(Channel::Type type)
{
    switch (type)
    {
        case Channel::Type::Twitch:
            return QStringLiteral("twitch");
        case Channel::Type::YouTube:
            return QStringLiteral("youtube");
        case Channel::Type::Kick:
            return QStringLiteral("kick");
        case Channel::Type::TikTok:
            return QStringLiteral("tiktok");
        default:
            return {};
    }
}

QString filePath(const Channel &channel)
{
    const auto platform = platformName(channel.getType());
    if (platform.isEmpty() || channel.getName().isEmpty())
    {
        return {};
    }
    auto *app = tryGetApp();
    if (app == nullptr)
    {
        return {};
    }
    QString name = channel.getName().toLower();
    // Keep the file name safe
    for (auto &c : name)
    {
        if (!(c.isLetterOrNumber() || c == u'_' || c == u'-' || c == u'.'))
        {
            c = u'_';
        }
    }
    const auto dir = combinePath(app->getPaths().settingsDirectory,
                                 QStringLiteral("ModActions"));
    QDir().mkpath(dir);
    return combinePath(dir, platform + u'_' + name + QStringLiteral(".jsonl"));
}

}  // namespace

bool isModAction(const Message &message)
{
    const auto &flags = message.flags;
    return message.modAction != 0 || flags.has(MessageFlag::ModerationAction) ||
           flags.has(MessageFlag::Timeout) ||
           flags.has(MessageFlag::Untimeout) ||
           flags.has(MessageFlag::ClearChat);
}

void record(const Channel &channel, const MessagePtr &message)
{
    if (!message || !isModAction(*message) || message->messageText.isEmpty())
    {
        return;
    }
    const auto path = filePath(channel);
    if (path.isEmpty())
    {
        return;
    }
    const auto time = message->serverReceivedTime.isValid()
                          ? message->serverReceivedTime
                          : QDateTime::currentDateTime();
    const QJsonObject entry{
        {QStringLiteral("t"), time.toMSecsSinceEpoch()},
        {QStringLiteral("text"), message->messageText},
        {QStringLiteral("flags"), static_cast<qint64>(message->flags.value())},
        {QStringLiteral("mod"), static_cast<int>(message->modAction)},
        {QStringLiteral("name"), message->modActionName},
        {QStringLiteral("target"), message->modActionTarget},
        {QStringLiteral("notice"), message->noticeType},
    };
    QFile file(path);
    if (file.open(QIODevice::Append | QIODevice::Text))
    {
        file.write(QJsonDocument(entry).toJson(QJsonDocument::Compact) + '\n');
    }
}

std::vector<MessagePtr> load(const Channel &channel)
{
    std::vector<MessagePtr> messages;
    const auto path = filePath(channel);
    if (path.isEmpty())
    {
        return messages;
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
    {
        return messages;
    }
    auto lines = file.readAll().split('\n');
    file.close();
    lines.removeAll(QByteArray());
    if (lines.size() > KEEP * 2)
    {
        // Trim the file to the newest ones
        lines = lines.mid(lines.size() - KEEP);
        QSaveFile out(path);
        if (out.open(QIODevice::WriteOnly | QIODevice::Text))
        {
            out.write(lines.join('\n') + '\n');
            out.commit();
        }
    }
    const auto start = std::max<qsizetype>(0, lines.size() - KEEP);
    for (auto i = start; i < lines.size(); ++i)
    {
        const auto entry = QJsonDocument::fromJson(lines[i]).object();
        const auto text = entry.value(QStringLiteral("text")).toString();
        if (text.isEmpty())
        {
            continue;
        }
        const auto time = QDateTime::fromMSecsSinceEpoch(
            entry.value(QStringLiteral("t")).toVariant().toLongLong());
        MessageBuilder builder(SystemMessageTag{}, text, time.time());
        auto message = builder.release();
        auto *mutableMessage = const_cast<Message *>(message.get());
        mutableMessage->serverReceivedTime = time;
        mutableMessage->flags = MessageFlags(static_cast<MessageFlag>(
            entry.value(QStringLiteral("flags")).toVariant().toLongLong()));
        mutableMessage->flags.set(MessageFlag::System);
        mutableMessage->flags.set(MessageFlag::DoNotLog);
        mutableMessage->modAction =
            static_cast<uint8_t>(entry.value(QStringLiteral("mod")).toInt());
        mutableMessage->modActionName =
            entry.value(QStringLiteral("name")).toString();
        mutableMessage->modActionTarget =
            entry.value(QStringLiteral("target")).toString();
        mutableMessage->noticeType =
            entry.value(QStringLiteral("notice")).toString();
        messages.push_back(std::move(message));
    }
    return messages;
}

}  // namespace chatterino::modhistory
