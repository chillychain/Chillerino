// Chillerino: hand-written parsing for channel.shoutout.create and
// channel.shoutout.receive (same shape as the generated parsers)
#include "twitch-eventsub-ws/payloads/channel-shoutout-v1.hpp"

#include "twitch-eventsub-ws/detail/errors.hpp"

#include <boost/json.hpp>

#include <string_view>

namespace chatterino::eventsub::lib::payload {

namespace {

/// A string field, empty if it's missing or not a string
String readString(const boost::json::object &root, std::string_view key)
{
    const auto *jv = root.if_contains(key);
    if (jv == nullptr || !jv->is_string())
    {
        return {};
    }
    const auto &str = jv->get_string();
    return String(std::string_view(str.data(), str.size()));
}

int readInt(const boost::json::object &root, std::string_view key)
{
    const auto *jv = root.if_contains(key);
    if (jv == nullptr)
    {
        return 0;
    }
    if (jv->is_int64())
    {
        return static_cast<int>(jv->get_int64());
    }
    if (jv->is_uint64())
    {
        return static_cast<int>(jv->get_uint64());
    }
    return 0;
}

template <typename Payload, typename Event>
typename boost::json::result_for<Payload, boost::json::value>::type
    parsePayloadObject(const boost::json::value &jvRoot)
{
    if (!jvRoot.is_object())
    {
        EVENTSUB_BAIL_HERE(error::Kind::ExpectedObject);
    }
    const auto &root = jvRoot.get_object();

    const auto *jvsubscription = root.if_contains("subscription");
    if (jvsubscription == nullptr)
    {
        EVENTSUB_BAIL_HERE(error::Kind::FieldMissing);
    }
    auto subscription =
        boost::json::try_value_to<subscription::Subscription>(*jvsubscription);
    if (subscription.has_error())
    {
        return subscription.error();
    }

    const auto *jvevent = root.if_contains("event");
    if (jvevent == nullptr)
    {
        EVENTSUB_BAIL_HERE(error::Kind::FieldMissing);
    }
    auto event = boost::json::try_value_to<Event>(*jvevent);
    if (event.has_error())
    {
        return event.error();
    }

    return Payload{
        .subscription = std::move(subscription.value()),
        .event = std::move(event.value()),
    };
}

}  // namespace

namespace channel_shoutout_create::v1 {

boost::json::result_for<Event, boost::json::value>::type tag_invoke(
    boost::json::try_value_to_tag<Event> /* tag */,
    const boost::json::value &jvRoot)
{
    if (!jvRoot.is_object())
    {
        EVENTSUB_BAIL_HERE(error::Kind::ExpectedObject);
    }
    const auto &root = jvRoot.get_object();

    Event event;
    event.broadcasterUserID = readString(root, "broadcaster_user_id");
    event.broadcasterUserLogin = readString(root, "broadcaster_user_login");
    event.broadcasterUserName = readString(root, "broadcaster_user_name");
    event.moderatorUserLogin = readString(root, "moderator_user_login");
    event.moderatorUserName = readString(root, "moderator_user_name");
    event.toBroadcasterUserID = readString(root, "to_broadcaster_user_id");
    event.toBroadcasterUserLogin =
        readString(root, "to_broadcaster_user_login");
    event.toBroadcasterUserName = readString(root, "to_broadcaster_user_name");
    event.viewerCount = readInt(root, "viewer_count");
    return event;
}

boost::json::result_for<Payload, boost::json::value>::type tag_invoke(
    boost::json::try_value_to_tag<Payload> /* tag */,
    const boost::json::value &jvRoot)
{
    return parsePayloadObject<Payload, Event>(jvRoot);
}

}  // namespace channel_shoutout_create::v1

namespace channel_shoutout_receive::v1 {

boost::json::result_for<Event, boost::json::value>::type tag_invoke(
    boost::json::try_value_to_tag<Event> /* tag */,
    const boost::json::value &jvRoot)
{
    if (!jvRoot.is_object())
    {
        EVENTSUB_BAIL_HERE(error::Kind::ExpectedObject);
    }
    const auto &root = jvRoot.get_object();

    Event event;
    event.broadcasterUserID = readString(root, "broadcaster_user_id");
    event.broadcasterUserLogin = readString(root, "broadcaster_user_login");
    event.broadcasterUserName = readString(root, "broadcaster_user_name");
    event.fromBroadcasterUserID = readString(root, "from_broadcaster_user_id");
    event.fromBroadcasterUserLogin =
        readString(root, "from_broadcaster_user_login");
    event.fromBroadcasterUserName =
        readString(root, "from_broadcaster_user_name");
    event.viewerCount = readInt(root, "viewer_count");
    return event;
}

boost::json::result_for<Payload, boost::json::value>::type tag_invoke(
    boost::json::try_value_to_tag<Payload> /* tag */,
    const boost::json::value &jvRoot)
{
    return parsePayloadObject<Payload, Event>(jvRoot);
}

}  // namespace channel_shoutout_receive::v1

}  // namespace chatterino::eventsub::lib::payload
