#pragma once

#include <pajlada/signals/signal.hpp>
#include <QDateTime>
#include <QHash>
#include <QString>

#include <functional>

namespace chatterino {

/// The emotes in your own channel's 7TV emote set, for the 7TV account
/// connected in Vanity. Every "add emote" action checks this so it can show
/// a checkmark on emotes you already have.
class SeventvMyEmotes
{
public:
    static SeventvMyEmotes &instance();

    /// Whether a 7TV account is connected in Vanity
    static bool connected();

    /// Loads the set again, at most once a minute unless forced
    void refresh(bool force = false);

    /// Whether the list has loaded for the connected account
    bool loaded() const;
    bool has(const QString &emoteId) const;
    const QString &setName() const;

    /// Adds or removes an emote in your set. done gets whether it worked and
    /// a message to show.
    void add(const QString &emoteId, const QString &name,
             std::function<void(bool, const QString &)> done);
    void remove(const QString &emoteId,
                std::function<void(bool, const QString &)> done);

    /// Fires when the list changes
    pajlada::Signals::NoArgSignal updated;

private:
    SeventvMyEmotes() = default;

    void withSet(std::function<void(const QString &)> then,
                 std::function<void(const QString &)> failed);
    void edit(bool adding, const QString &emoteId, const QString &name,
              std::function<void(bool, const QString &)> done);

    QString token_;
    QString setId_;
    QString setName_;
    /// Emote ID to the name it has in your set
    QHash<QString, QString> emotes_;
    QDateTime loadedAt_;
    bool loading_ = false;
    bool loaded_ = false;
};

}  // namespace chatterino
