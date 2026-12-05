#include "providers/seventv/SeventvMyEmotes.hpp"

#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "singletons/Settings.hpp"

#include <QJsonArray>
#include <QJsonObject>

namespace chatterino {

namespace {

constexpr auto GQL = "https://api.7tv.app/v4/gql";

QString currentToken()
{
    auto token = getSettings()->sevenTVVanityToken.getValue().trimmed();
    while (token.startsWith(QStringLiteral("Bearer "), Qt::CaseInsensitive))
    {
        token = token.mid(7).trimmed();
    }
    return token;
}

QString gqlError(const QJsonObject &root)
{
    const auto errors = root.value("errors").toArray();
    if (errors.isEmpty())
    {
        return {};
    }
    return errors.first().toObject().value("message").toString(
        QStringLiteral("7TV said no"));
}

}  // namespace

SeventvMyEmotes &SeventvMyEmotes::instance()
{
    static SeventvMyEmotes emotes;
    return emotes;
}

bool SeventvMyEmotes::connected()
{
    return !currentToken().isEmpty();
}

bool SeventvMyEmotes::loaded() const
{
    return this->loaded_ && this->token_ == currentToken();
}

bool SeventvMyEmotes::has(const QString &emoteId) const
{
    return this->loaded() && this->emotes_.contains(emoteId);
}

const QString &SeventvMyEmotes::setName() const
{
    return this->setName_;
}

void SeventvMyEmotes::withSet(std::function<void(const QString &)> then,
                              std::function<void(const QString &)> failed)
{
    const auto token = currentToken();
    if (token.isEmpty())
    {
        failed(QStringLiteral("Connect your 7TV account in Vanity first."));
        return;
    }
    if (token == this->token_ && !this->setId_.isEmpty())
    {
        then(this->setId_);
        return;
    }

    static constexpr auto ME = R"(
query SolrinoMyEmoteSet {
  users { me { style { activeEmoteSetId activeEmoteSet { name } } } }
}
)";
    NetworkRequest(GQL, NetworkRequestType::Post)
        .header("Authorization", QStringLiteral("Bearer ") + token)
        .header("Accept", "application/json")
        .json(QJsonObject{{"query", QString::fromUtf8(ME)},
                          {"variables", QJsonObject{}}})
        .timeout(10000)
        .maximumResponseSize(1024 * 1024)
        .onSuccess([this, token, then, failed](const NetworkResult &result) {
            const auto root = result.parseJson();
            if (const auto error = gqlError(root); !error.isEmpty())
            {
                failed(QStringLiteral("7TV: ") + error);
                return;
            }
            const auto style = root.value("data")
                                   .toObject()
                                   .value("users")
                                   .toObject()
                                   .value("me")
                                   .toObject()
                                   .value("style")
                                   .toObject();
            const auto setId = style.value("activeEmoteSetId").toString();
            if (setId.isEmpty())
            {
                failed(QStringLiteral("Your 7TV account has no channel emote "
                                      "set yet. Make one on 7tv.app first."));
                return;
            }
            if (token != this->token_)
            {
                this->emotes_.clear();
                this->loaded_ = false;
            }
            this->token_ = token;
            this->setId_ = setId;
            this->setName_ = style.value("activeEmoteSet")
                                 .toObject()
                                 .value("name")
                                 .toString();
            then(setId);
        })
        .onError([failed](const NetworkResult &result) {
            failed(QStringLiteral("Couldn't reach 7TV: ") +
                   result.formatError());
        })
        .execute();
}

void SeventvMyEmotes::refresh(bool force)
{
    if (this->loading_ || !connected())
    {
        return;
    }
    if (!force && this->loaded() && this->loadedAt_.isValid() &&
        this->loadedAt_.secsTo(QDateTime::currentDateTimeUtc()) < 60)
    {
        return;
    }
    this->loading_ = true;
    this->withSet(
        [this](const QString &setId) {
            NetworkRequest(QStringLiteral("https://7tv.io/v3/emote-sets/") +
                           setId)
                .timeout(15000)
                .maximumResponseSize(8 * 1024 * 1024)
                .onSuccess([this, setId](const NetworkResult &result) {
                    this->loading_ = false;
                    if (setId != this->setId_)
                    {
                        return;
                    }
                    QHash<QString, QString> emotes;
                    for (const auto &value :
                         result.parseJson().value("emotes").toArray())
                    {
                        const auto emote = value.toObject();
                        const auto id = emote.value("id").toString();
                        if (!id.isEmpty())
                        {
                            emotes.insert(id, emote.value("name").toString());
                        }
                    }
                    this->emotes_ = std::move(emotes);
                    this->loaded_ = true;
                    this->loadedAt_ = QDateTime::currentDateTimeUtc();
                    this->updated.invoke();
                })
                .onError([this](const NetworkResult &) {
                    this->loading_ = false;
                })
                .execute();
        },
        [this](const QString &) {
            this->loading_ = false;
        });
}

void SeventvMyEmotes::add(const QString &emoteId, const QString &name,
                          std::function<void(bool, const QString &)> done)
{
    this->edit(true, emoteId, name, std::move(done));
}

void SeventvMyEmotes::remove(const QString &emoteId,
                             std::function<void(bool, const QString &)> done)
{
    this->edit(false, emoteId, this->emotes_.value(emoteId), std::move(done));
}

void SeventvMyEmotes::edit(bool adding, const QString &emoteId,
                           const QString &name,
                           std::function<void(bool, const QString &)> done)
{
    this->withSet(
        [this, adding, emoteId, name, done](const QString &setId) {
            static constexpr auto ADD = R"(
mutation SolrinoAddEmote($set: Id!, $emote: Id!) {
  emoteSets { emoteSet(id: $set) { addEmote(id: { emoteId: $emote }) { id } } }
}
)";
            static constexpr auto REMOVE = R"(
mutation SolrinoRemoveEmote($set: Id!, $emote: Id!, $alias: String) {
  emoteSets { emoteSet(id: $set) { removeEmote(id: { emoteId: $emote, alias: $alias }) { id } } }
}
)";
            QJsonObject variables{{"set", setId}, {"emote", emoteId}};
            if (!adding && !name.isEmpty())
            {
                variables.insert("alias", name);
            }
            NetworkRequest(GQL, NetworkRequestType::Post)
                .header("Authorization",
                        QStringLiteral("Bearer ") + this->token_)
                .header("Accept", "application/json")
                .json(QJsonObject{
                    {"query", QString::fromUtf8(adding ? ADD : REMOVE)},
                    {"variables", variables}})
                .timeout(10000)
                .maximumResponseSize(1024 * 1024)
                .onSuccess([this, adding, emoteId, name,
                            done](const NetworkResult &result) {
                    const auto root = result.parseJson();
                    if (const auto error = gqlError(root); !error.isEmpty())
                    {
                        // Already there or already gone: the list was stale
                        this->refresh(true);
                        done(false, QStringLiteral("7TV: ") + error);
                        return;
                    }
                    const auto where = this->setName_.isEmpty()
                                           ? QStringLiteral("your channel")
                                           : this->setName_;
                    if (adding)
                    {
                        this->emotes_.insert(emoteId, name);
                    }
                    else
                    {
                        this->emotes_.remove(emoteId);
                    }
                    this->updated.invoke();
                    done(true, (adding ? QStringLiteral("Added %1 to %2.")
                                       : QStringLiteral("Removed %1 from %2."))
                                   .arg(name.isEmpty() ? QStringLiteral("it")
                                                       : name,
                                        where));
                })
                .onError([done](const NetworkResult &result) {
                    done(false, QStringLiteral("Couldn't reach 7TV: ") +
                                    result.formatError());
                })
                .execute();
        },
        [done](const QString &why) {
            done(false, why);
        });
}

}  // namespace chatterino
