#pragma once

#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>

namespace chatterino {

/// Chillerino: whether Twitch users are live right now, for the author.live
/// filter and the live dot on usernames in chat.
///
/// Answers straight away from what it knows and looks up users it doesn't
/// know (or hasn't checked for a few minutes) in the background, 20 at a
/// time. A user counts as "not live" until their first check comes back.
/// When a check changes someone's status, chats are repainted.
class LiveUserCache
{
public:
    static LiveUserCache &instance();

    /// login is the Twitch login name (any case)
    bool isLive(const QString &login);

private:
    struct Status {
        bool live = false;
        qint64 checkedAt = 0;
    };

    void queue(const QString &login);
    void fetch();

    QHash<QString, Status> known_;
    QStringList pending_;
    QSet<QString> asking_;
    bool scheduled_ = false;
};

}  // namespace chatterino
