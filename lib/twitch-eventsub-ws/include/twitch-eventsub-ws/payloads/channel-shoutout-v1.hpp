#pragma once

// Chillerino: channel.shoutout.create and channel.shoutout.receive (v1).
// Parsed by hand in src/payloads/channel-shoutout-v1.cpp, so this header is
// not part of the generated JSON sources.

#include "twitch-eventsub-ws/payloads/subscription.hpp"
#include "twitch-eventsub-ws/string.hpp"

#include <boost/json.hpp>

namespace chatterino::eventsub::lib::payload::channel_shoutout_create::v1 {

/// A shoutout given by this channel
struct Event {
    String broadcasterUserID;
    String broadcasterUserLogin;
    String broadcasterUserName;

    String moderatorUserLogin;
    String moderatorUserName;

    String toBroadcasterUserID;
    String toBroadcasterUserLogin;
    String toBroadcasterUserName;

    int viewerCount = 0;
};

struct Payload {
    subscription::Subscription subscription;

    Event event;
};

boost::json::result_for<Event, boost::json::value>::type tag_invoke(
    boost::json::try_value_to_tag<Event>, const boost::json::value &jvRoot);

boost::json::result_for<Payload, boost::json::value>::type tag_invoke(
    boost::json::try_value_to_tag<Payload>, const boost::json::value &jvRoot);

}  // namespace chatterino::eventsub::lib::payload::channel_shoutout_create::v1

namespace chatterino::eventsub::lib::payload::channel_shoutout_receive::v1 {

/// A shoutout this channel received from another channel
struct Event {
    String broadcasterUserID;
    String broadcasterUserLogin;
    String broadcasterUserName;

    String fromBroadcasterUserID;
    String fromBroadcasterUserLogin;
    String fromBroadcasterUserName;

    int viewerCount = 0;
};

struct Payload {
    subscription::Subscription subscription;

    Event event;
};

boost::json::result_for<Event, boost::json::value>::type tag_invoke(
    boost::json::try_value_to_tag<Event>, const boost::json::value &jvRoot);

boost::json::result_for<Payload, boost::json::value>::type tag_invoke(
    boost::json::try_value_to_tag<Payload>, const boost::json::value &jvRoot);

}  // namespace chatterino::eventsub::lib::payload::channel_shoutout_receive::v1
