#include "providers/youtube/YouTubeInnertubeParser.hpp"

#include "Test.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

using namespace chatterino;

namespace {

// Same shape as a giftMessageViewModel from YouTube's live chat: the handle,
// the text and the picture, with no channel id or Jewels value
QJsonObject giftAction(const QJsonValue &text)
{
    QJsonObject model{
        {"id", "gift-1"},
        {"authorName", QJsonObject{{"content", "@SomeViewer "}}},
        {"giftImage",
         QJsonObject{
             {"sources",
              QJsonArray{
                  QJsonObject{{"url", "//example.com/hat.png=w480"},
                              {"width", 480}},
                  QJsonObject{{"url", "//example.com/hat.png=w640"},
                              {"width", 640}},
              }},
         }},
    };
    if (!text.isUndefined())
    {
        model.insert("text", QJsonObject{{"content", text}});
    }
    return {
        {"addChatItemAction",
         QJsonObject{{"item", QJsonObject{{"giftMessageViewModel", model}}}}},
    };
}

YouTubeInnertubeParseResult parse(const QJsonObject &action)
{
    return parseYouTubeInnertubeChat(
        QJsonObject{
            {"continuationContents",
             QJsonObject{
                 {"liveChatContinuation",
                  QJsonObject{{"actions", QJsonArray{action}}}},
             }},
        },
        u"live-chat-id");
}

}  // namespace

TEST(YouTubeInnertubeParser, JewelsGift)
{
    const auto result = parse(giftAction("sent Party hat"));
    ASSERT_TRUE(result.valid) << result.error.toStdString();
    ASSERT_EQ(result.messages.size(), 1);

    const auto &message = result.messages.front();
    EXPECT_EQ(message.kind, YouTubeMessageKind::Gift);
    EXPECT_EQ(message.id, "gift-1");
    EXPECT_EQ(message.eventText, "sent Party hat");
    EXPECT_EQ(message.giftImageUrl, "https://example.com/hat.png=w640");
    EXPECT_TRUE(message.author.channelId.isEmpty());
    EXPECT_FALSE(message.author.displayName.isEmpty());
}

TEST(YouTubeInnertubeParser, JewelsGiftWithoutTextIsSkipped)
{
    const auto result = parse(giftAction(QJsonValue::Undefined));
    ASSERT_TRUE(result.valid) << result.error.toStdString();
    EXPECT_TRUE(result.messages.empty());
}

namespace {

QJsonObject jsonObject(const char *text)
{
    return QJsonDocument::fromJson(QByteArray(text)).object();
}

}  // namespace

TEST(YouTubeInnertubeParser, ModeChange)
{
    const auto result = parse(jsonObject(
        R"json({"addChatItemAction": {"item": {"liveChatModeChangeMessageRenderer": {"id": "mode1", "timestampUsec": "1733390000000000", "icon": {"iconType": "SLOW_MODE"}, "text": {"runs": [{"text": "Slow mode is on", "bold": true}]}, "subtext": {"runs": [{"text": "Send a message every "}, {"text": "5 seconds"}]}}}}})json"));
    ASSERT_TRUE(result.valid) << result.error.toStdString();
    ASSERT_EQ(result.messages.size(), 1);
    const auto &message = result.messages.front();
    EXPECT_EQ(message.kind, YouTubeMessageKind::ModeChange);
    EXPECT_EQ(message.eventText, u"Slow mode is on");
    EXPECT_EQ(message.text, u"Send a message every 5 seconds");
}

TEST(YouTubeInnertubeParser, PinnedMessage)
{
    const auto result = parse(jsonObject(
        R"json({"addBannerToLiveChatCommand": {"bannerRenderer": {"liveChatBannerRenderer": {"header": {"liveChatBannerHeaderRenderer": {"icon": {"iconType": "KEEP"}, "text": {"runs": [{"text": "Pinned by "}, {"text": "Some Streamer"}]}}}, "contents": {"liveChatTextMessageRenderer": {"message": {"runs": [{"text": "Welcome everyone! Rules in description"}]}, "authorName": {"simpleText": "Some Streamer"}, "authorPhoto": {"thumbnails": [{"url": "https://yt3.ggpht.com/a.jpg", "width": 32, "height": 32}]}, "id": "ChwKGkNPb3JpZ2luYWw", "timestampUsec": "1733390000000000", "authorExternalChannelId": "UCabcdefghijklmnopqrstuv"}}, "actionId": "pin-action-1", "targetId": "live-chat-banner", "isStackable": true, "bannerType": "LIVE_CHAT_BANNER_TYPE_PINNED_MESSAGE"}}}})json"));
    ASSERT_TRUE(result.valid) << result.error.toStdString();
    ASSERT_EQ(result.messages.size(), 1);
    const auto &message = result.messages.front();
    EXPECT_EQ(message.kind, YouTubeMessageKind::Pinned);
    EXPECT_EQ(message.id, u"pin-action-1");
    EXPECT_EQ(message.targetMessageID, u"ChwKGkNPb3JpZ2luYWw");
    EXPECT_EQ(message.eventText, u"Pinned by Some Streamer");
    EXPECT_EQ(message.text, u"Welcome everyone! Rules in description");
    EXPECT_EQ(message.author.channelId, u"UCabcdefghijklmnopqrstuv");
}

TEST(YouTubeInnertubeParser, Raid)
{
    const auto result = parse(jsonObject(
        R"json({"addBannerToLiveChatCommand": {"bannerRenderer": {"liveChatBannerRenderer": {"contents": {"liveChatBannerRedirectRenderer": {"bannerMessage": {"runs": [{"text": "@OtherCreator", "bold": true}, {"text": " and their viewers just joined. Say hello!"}]}, "authorPhoto": {"thumbnails": [{"url": "https://yt3.ggpht.com/b.jpg"}]}}}, "actionId": "raid-1", "bannerType": "LIVE_CHAT_BANNER_TYPE_CROSS_CHANNEL_REDIRECT"}}}})json"));
    ASSERT_TRUE(result.valid) << result.error.toStdString();
    ASSERT_EQ(result.messages.size(), 1);
    EXPECT_EQ(result.messages.front().kind, YouTubeMessageKind::Raid);
    EXPECT_EQ(result.messages.front().eventText,
              u"@OtherCreator and their viewers just joined. Say hello!");
}

TEST(YouTubeInnertubeParser, Poll)
{
    const auto shown = parse(jsonObject(
        R"json({"showLiveChatActionPanelAction": {"panelToShow": {"liveChatActionPanelRenderer": {"contents": {"pollRenderer": {"choices": [{"text": {"runs": [{"text": "Yes"}]}, "selected": false, "voteRatio": 0, "votePercentage": {"simpleText": "0%"}}, {"text": {"runs": [{"text": "No"}]}, "selected": false, "voteRatio": 0}], "liveChatPollId": "poll-xyz", "header": {"pollHeaderRenderer": {"pollQuestion": {"runs": [{"text": "Should I play another round?"}]}, "metadataText": {"runs": [{"text": "Some Streamer"}, {"text": " • "}, {"text": "0 votes"}]}, "liveChatPollType": "LIVE_CHAT_POLL_TYPE_CREATOR"}}}}, "id": "panel-1", "targetId": "live-chat-action-panel"}}}})json"));
    ASSERT_TRUE(shown.valid) << shown.error.toStdString();
    ASSERT_EQ(shown.messages.size(), 1);
    const auto &start = shown.messages.front();
    EXPECT_EQ(start.kind, YouTubeMessageKind::Poll);
    EXPECT_EQ(start.id, u"panel-1");
    ASSERT_TRUE(start.poll.has_value());
    EXPECT_EQ(start.poll->question, u"Should I play another round?");
    ASSERT_EQ(start.poll->choices.size(), 2);
    EXPECT_EQ(start.poll->choices[0].text, u"Yes");

    const auto updated = parse(jsonObject(
        R"json({"updateLiveChatPollAction": {"pollToUpdate": {"pollRenderer": {"choices": [{"text": {"runs": [{"text": "Yes"}]}, "voteRatio": 0.6666, "votePercentage": {"simpleText": "67%"}}, {"text": {"runs": [{"text": "No"}]}, "voteRatio": 0.3333}], "header": {"pollHeaderRenderer": {"pollQuestion": {"runs": [{"text": "Should I play another round?"}]}, "metadataText": {"runs": [{"text": "Some Streamer • 3 votes"}]}}}}}}})json"));
    ASSERT_EQ(updated.messages.size(), 1);
    const auto &update = updated.messages.front();
    EXPECT_EQ(update.kind, YouTubeMessageKind::PollUpdate);
    ASSERT_TRUE(update.poll.has_value());
    ASSERT_EQ(update.poll->choices.size(), 2);
    EXPECT_EQ(update.poll->choices[0].percentage, u"67%");
    EXPECT_EQ(update.poll->choices[1].percentage, u"33%");

    const auto closed = parse(jsonObject(
        R"json({"closeLiveChatActionPanelAction": {"targetPanelId": "panel-1", "skipOnDismissCommand": true}})json"));
    ASSERT_EQ(closed.messages.size(), 1);
    EXPECT_EQ(closed.messages.front().kind, YouTubeMessageKind::PanelClosed);
    EXPECT_EQ(closed.messages.front().id, u"panel-1");
}

TEST(YouTubeInnertubeParser, UpdatedMetadata)
{
    const auto metadata = parseYouTubeUpdatedMetadata(jsonObject(
        R"json({"actions":[{"updateViewershipAction":{"viewCount":{"videoViewCountRenderer":{"viewCount":{"runs":[{"text":"1,234"},{"text":" watching now"}]},"isLive":true,"extraShortViewCount":{"simpleText":"1.2K"},"originalViewCount":"1234","unlabeledViewCountValue":{"simpleText":"1,234"}}}}},{"updateToggleButtonTextAction":{"defaultText":{"simpleText":"5K"}}},{"updateTitleAction":{"title":{"runs":[{"text":"New stream title "},{"text":"#gaming"}]}}}]})json"));
    ASSERT_TRUE(metadata.viewerCount.has_value());
    EXPECT_EQ(*metadata.viewerCount, 1234);
    EXPECT_EQ(metadata.viewerCountText, u"1,234 watching now");
    EXPECT_EQ(metadata.title, u"New stream title #gaming");
}
