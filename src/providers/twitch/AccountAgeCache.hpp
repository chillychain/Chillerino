#pragma once

#include <pajlada/signals/signal.hpp>
#include <QDateTime>
#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>

namespace chatterino {

/// Chillerino: how old Twitch accounts are, for the author.account_age and
/// author.new_account filters.
///
/// Answers from what it knows and looks unknown users up in the background,
/// 100 at a time. When answers arrive, `updated` fires (at most every couple
/// of seconds) so splits with filters can re-check their messages.
class AccountAgeCache
{
public:
    static AccountAgeCache &instance();

    /// Days since the account was made, or -1 while it's still unknown
    int ageDays(const QString &userID);

    pajlada::Signals::NoArgSignal updated;

private:
    void queue(const QString &userID);
    void fetch();
    void notify();

    QHash<QString, QDateTime> known_;
    QStringList pending_;
    QSet<QString> asking_;
    QSet<QString> failed_;
    bool scheduled_ = false;
    bool notifyScheduled_ = false;
};

}  // namespace chatterino
