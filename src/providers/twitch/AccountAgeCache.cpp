#include "providers/twitch/AccountAgeCache.hpp"

#include "providers/twitch/api/Helix.hpp"

#include <QTimer>

namespace {

constexpr int BATCH_SIZE = 100;
constexpr int BATCHES_PER_ROUND = 3;
constexpr int ROUND_DELAY_MS = 1000;
constexpr int NOTIFY_DELAY_MS = 2000;

bool isUserID(const QString &id)
{
    if (id.isEmpty() || id.size() > 20)
    {
        return false;
    }
    for (const auto ch : id)
    {
        if (!ch.isDigit())
        {
            return false;
        }
    }
    return true;
}

}  // namespace

namespace chatterino {

AccountAgeCache &AccountAgeCache::instance()
{
    static AccountAgeCache cache;
    return cache;
}

int AccountAgeCache::ageDays(const QString &userID)
{
    if (!isUserID(userID))
    {
        return -1;
    }
    const auto it = this->known_.constFind(userID);
    if (it == this->known_.cend())
    {
        this->queue(userID);
        return -1;
    }
    if (!it->isValid())
    {
        return -1;
    }
    return static_cast<int>(it->daysTo(QDateTime::currentDateTimeUtc()));
}

void AccountAgeCache::queue(const QString &userID)
{
    if (this->asking_.contains(userID) || this->failed_.contains(userID) ||
        this->pending_.contains(userID))
    {
        return;
    }
    this->pending_.append(userID);
    if (!this->scheduled_)
    {
        this->scheduled_ = true;
        QTimer::singleShot(ROUND_DELAY_MS, [this] {
            this->scheduled_ = false;
            this->fetch();
        });
    }
}

void AccountAgeCache::fetch()
{
    for (int round = 0; round < BATCHES_PER_ROUND && !this->pending_.isEmpty();
         ++round)
    {
        const auto batch = this->pending_.mid(0, BATCH_SIZE);
        this->pending_.remove(0, batch.size());
        for (const auto &id : batch)
        {
            this->asking_.insert(id);
        }
        getHelix()->fetchUsers(
            batch, {},
            [this, batch](const std::vector<HelixUser> &users) {
                for (const auto &user : users)
                {
                    this->known_.insert(
                        user.id, QDateTime::fromString(user.createdAt,
                                                       Qt::ISODateWithMs));
                }
                for (const auto &id : batch)
                {
                    this->asking_.remove(id);
                    if (!this->known_.contains(id))
                    {
                        // Banned or deleted accounts don't come back
                        this->known_.insert(id, QDateTime{});
                    }
                }
                this->notify();
            },
            [this, batch] {
                for (const auto &id : batch)
                {
                    this->asking_.remove(id);
                    this->failed_.insert(id);
                }
                // Let them be tried again in a few minutes
                QTimer::singleShot(5 * 60 * 1000, [this, batch] {
                    for (const auto &id : batch)
                    {
                        this->failed_.remove(id);
                    }
                });
            });
    }
    if (!this->pending_.isEmpty() && !this->scheduled_)
    {
        this->scheduled_ = true;
        QTimer::singleShot(ROUND_DELAY_MS, [this] {
            this->scheduled_ = false;
            this->fetch();
        });
    }
}

void AccountAgeCache::notify()
{
    if (this->notifyScheduled_)
    {
        return;
    }
    this->notifyScheduled_ = true;
    QTimer::singleShot(NOTIFY_DELAY_MS, [this] {
        this->notifyScheduled_ = false;
        this->updated.invoke();
    });
}

}  // namespace chatterino
