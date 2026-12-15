// SPDX-FileCopyrightText: 2018 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "messages/layouts/MessageLayout.hpp"

#include "Application.hpp"
#include "controllers/highlights/HighlightPhrase.hpp"
#include "messages/layouts/MessageLayoutContainer.hpp"
#include "messages/layouts/MessageLayoutContext.hpp"
#include "messages/layouts/MessageLayoutElement.hpp"
#include "messages/Message.hpp"
#include "messages/MessageElement.hpp"
#include "messages/Selection.hpp"
#include "providers/colors/ColorProvider.hpp"
#include "providers/links/LinkInfo.hpp"
#include "providers/twitch/LiveUserCache.hpp"
#include "singletons/Fonts.hpp"
#include "singletons/Settings.hpp"
#include "singletons/StreamerMode.hpp"
#include "singletons/Theme.hpp"
#include "singletons/ThemeCustomization.hpp"
#include "singletons/WindowManager.hpp"
#include "util/DebugCount.hpp"

#include <QApplication>
#include <QDateTime>
#include <QDebug>
#include <QPainter>
#include <QPainterPath>
#include <QTextDocumentFragment>
#include <QtGlobal>
#include <QThread>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <optional>
#include <utility>

using namespace Qt::Literals::StringLiterals;

namespace chatterino {

namespace {

uint32_t toCachedMessageMetric(size_t value)
{
    return static_cast<uint32_t>(std::min(
        value, static_cast<size_t>(std::numeric_limits<uint32_t>::max())));
}

struct ClientDetectionMarker {
    const QPixmap *icon = nullptr;
    QColor color;
    QString tooltip;
};

std::optional<ClientDetectionMarker> clientDetectionMarker(
    const Message &message, const MessagePreferences &preferences)
{
    static const QPixmap desktopIcon(
        QStringLiteral(":/badges/client-desktop.svg"));
    static const QPixmap androidIcon(
        QStringLiteral(":/badges/client-android.svg"));
    static const QPixmap iosIcon(QStringLiteral(":/badges/client-ios.svg"));
    static const QPixmap unknownIcon(
        QStringLiteral(":/badges/client-unknown.svg"));

    using Status = Message::ClientDetectionStatus;
    switch (message.clientDetection)
    {
        case Status::Web:
            return ClientDetectionMarker{
                &desktopIcon, preferences.clientDetectionWebColor,
                QStringLiteral("Sent from Twitch Web")};
        case Status::Android:
            return ClientDetectionMarker{
                &androidIcon, preferences.clientDetectionAndroidColor,
                QStringLiteral("Sent from Twitch for Android")};
        case Status::IOS:
            return ClientDetectionMarker{
                &iosIcon, preferences.clientDetectionIosColor,
                QStringLiteral("Sent from Twitch for iOS")};
        case Status::Abnormal:
            if (preferences.enableAbnormalClientDetectionHighlight)
            {
                return ClientDetectionMarker{
                    &unknownIcon, preferences.clientDetectionAbnormalColor,
                    QStringLiteral("Unrecognized message source")};
            }
            return std::nullopt;
        case Status::Unknown:
            return std::nullopt;
    }

    return std::nullopt;
}
}  // namespace

MessageLayout::MessageLayout(MessagePtr message)
    : message_(std::move(message))
{
    DebugCount::increase(DebugObject::MessageLayout);
}

MessageLayout::~MessageLayout()
{
    this->deleteBuffer();
    DebugCount::decrease(DebugObject::MessageLayout);
}

const Message *MessageLayout::getMessage()
{
    return this->message_.get();
}

const MessagePtr &MessageLayout::getMessagePtr() const
{
    return this->message_;
}

int MessageLayout::getHeight() const
{
    return static_cast<int>(this->height_);
}

int MessageLayout::getFirstLineHeight() const
{
    return this->firstLineHeight_;
}

int MessageLayout::getWidth() const
{
    return this->width_;
}

size_t MessageLayout::getLineCount() const
{
    return this->lineCount_;
}

bool MessageLayout::layout(const MessageLayoutContext &ctx,
                           bool shouldInvalidateBuffer)
{
    return this->layoutImpl(ctx, shouldInvalidateBuffer, true);
}

bool MessageLayout::layoutForMeasurement(const MessageLayoutContext &ctx)
{
    return this->layoutImpl(ctx, false, false);
}

bool MessageLayout::layoutImpl(const MessageLayoutContext &ctx,
                               bool shouldInvalidateBuffer,
                               bool retainContainer)
{
    const bool hadContainer = this->container_ != nullptr;
    bool layoutRequired = retainContainer && !hadContainer;

    bool widthChanged = ctx.width != this->currentLayoutWidth_;
    layoutRequired |= widthChanged;
    this->currentLayoutWidth_ = ctx.width;

    const auto layoutGeneration = getApp()->getWindows()->getGeneration();
    if (this->layoutState_ != layoutGeneration)
    {
        layoutRequired = true;
        this->flags.set(MessageLayoutFlag::RequiresBufferUpdate);
        this->layoutState_ = layoutGeneration;
    }

    layoutRequired |= this->currentWordFlags_ != ctx.flags;
    this->currentWordFlags_ = ctx.flags;

    if (this->showHighlights_ != ctx.showHighlights())
    {
        this->showHighlights_ = ctx.showHighlights();
        this->flags.set(MessageLayoutFlag::RequiresBufferUpdate);
        layoutRequired = true;
    }

    if (this->autoModReviewExpanded_ != ctx.autoModReviewExpanded)
    {
        this->autoModReviewExpanded_ = ctx.autoModReviewExpanded;
        this->flags.set(MessageLayoutFlag::AutoModReviewSelected,
                        ctx.autoModReviewExpanded);
        this->flags.set(MessageLayoutFlag::RequiresBufferUpdate);
        layoutRequired = true;
    }

    if (this->flags.has(MessageLayoutFlag::AutoModReviewChannel) !=
        ctx.autoModReviewChannel)
    {
        this->flags.set(MessageLayoutFlag::AutoModReviewChannel,
                        ctx.autoModReviewChannel);
        this->flags.set(MessageLayoutFlag::RequiresBufferUpdate);
        layoutRequired = true;
    }

    layoutRequired |= this->flags.has(MessageLayoutFlag::RequiresLayout);
    this->flags.unset(MessageLayoutFlag::RequiresLayout);

    const int connectionMessageDelay =
        getSettings()->hideConnectionMessagesAfter;
    const bool hideConnectionMessage =
        this->connectionMessageExpired(connectionMessageDelay);
    this->connectionMessageHideDelay_ = connectionMessageDelay;
    if (this->connectionMessageHidden_ != hideConnectionMessage)
    {
        this->connectionMessageHidden_ = hideConnectionMessage;
        this->flags.set(MessageLayoutFlag::RequiresBufferUpdate);
        layoutRequired = true;
    }

    bool scaleChanged = this->scale_ != ctx.scale ||
                        this->imageScale_ != ctx.imageScale ||
                        this->emoteScale_ != ctx.emoteScale ||
                        this->badgeScale_ != ctx.badgeScale ||
                        this->centerBadges_ != ctx.centerBadges;
    layoutRequired |= scaleChanged;
    this->scale_ = ctx.scale;
    this->imageScale_ = ctx.imageScale;
    this->emoteScale_ = ctx.emoteScale;
    this->badgeScale_ = ctx.badgeScale;
    this->centerBadges_ = ctx.centerBadges;

    if (!layoutRequired)
    {
        if (shouldInvalidateBuffer)
        {
            this->invalidateBuffer();
            return true;
        }
        return false;
    }

    qreal oldHeight = this->height_;
    this->actuallyLayout(ctx);
    if (widthChanged || this->height_ != oldHeight)
    {
        this->deleteBuffer();
    }
    this->invalidateBuffer();

    if (!retainContainer && !hadContainer)
    {
        this->container_.reset();
    }

    return true;
}

void MessageLayout::actuallyLayout(const MessageLayoutContext &ctx)
{
    ctx.resetMessageTextCursor();
#ifdef FOURTF
    this->layoutCount_++;
#endif

    if (!this->container_)
    {
        this->container_ = std::make_unique<MessageLayoutContainer>();
    }
    auto &container = *this->container_;

    auto messageFlags = this->message_->flags;

    if (this->flags.has(MessageLayoutFlag::Expanded) ||
        (ctx.flags.has(MessageElementFlag::ModeratorTools) &&
         !this->message_->flags.has(MessageFlag::Disabled)))
    {
        messageFlags.unset(MessageFlag::Collapsed);
    }

    bool hideModerated = getSettings()->hideModerated;
    bool hideModerationActions = getSettings()->hideModerationActions;
    bool hideBlockedTermAutomodMessages =
        getSettings()->showBlockedTermAutomodMessages.getEnum() ==
        ShowModerationState::Never;
    bool hideSimilar = getSettings()->hideSimilar;
    bool hideReplies = !ctx.flags.has(MessageElementFlag::RepliedMessage);
    const bool hideGigantifyReward =
        this->message_->usesTwitchGigantifyPresentation();
    const bool hideClientNonce = this->message_->isHiddenByClientNonce();

    container.beginLayout(ctx.width, this->scale_, this->imageScale_,
                          this->emoteScale_, this->badgeScale_,
                          this->centerBadges_, messageFlags);

    std::optional<ClientDetectionMarker> clientMarker;
    if (ctx.preferences != nullptr &&
        ctx.preferences->enableClientDetectionIcon &&
        ctx.flags.has(MessageElementFlag::Username))
    {
        clientMarker = clientDetectionMarker(*this->message_, *ctx.preferences);
    }
    bool clientMarkerAdded = false;

    // Chillerino: room above and below the message for a message effect's
    // frame
    const bool messageEffect = this->hasMessageEffect();
    if (messageEffect)
    {
        container.addElement(
            new SpacerLayoutElement(QSizeF(1, 5.0 * this->scale_)));
        container.breakLine();
    }

    // Chillerino: activity / mod actions card, with its category on top
    if (!this->message_->cardLabel.isEmpty())
    {
        const auto font = getApp()->getFonts()->getFont(
            FontStyle::ChatMediumBold, this->scale_ * 0.85F);
        container.addElement(new MessageLabelLayoutElement(
            this->message_->cardLabel, this->message_->cardColor, font,
            this->scale_));
        container.breakLine();
    }

    // Chillerino: Twitch-web style labels on their own row above the message
    if (getSettings()->showMessageLabels && !hideClientNonce &&
        !this->message_->loginName.isEmpty() &&
        !this->message_->flags.hasAny(
            {MessageFlag::System, MessageFlag::Timeout,
             MessageFlag::ModerationAction, MessageFlag::AutoMod}))
    {
        std::vector<std::pair<QString, QColor>> labels;
        const auto &colors = ColorProvider::instance();
        // Header for "Highlight My Message" channel point redemptions
        if (this->message_->flags.has(MessageFlag::RedeemedHighlight))
        {
            labels.emplace_back(u"\u2605 Highlighted my message"_s,
                                *colors.color(ColorType::RedeemedHighlight));
        }
        if (this->message_->flags.has(MessageFlag::RestrictedMessage))
        {
            labels.emplace_back(u"\u26A0 Restricted suspicious user"_s,
                                *colors.color(ColorType::LowTrustHighlight));
        }
        else if (this->message_->flags.has(MessageFlag::MonitoredMessage) &&
                 this->message_->platform == MessagePlatform::YouTube)
        {
            // Chillerino: monitored on this computer, not by YouTube
            labels.emplace_back(u"\u26A0 Monitored user"_s,
                                *colors.color(ColorType::LowTrustHighlight));
        }
        else if (this->message_->flags.has(MessageFlag::MonitoredMessage))
        {
            labels.emplace_back(u"\u26A0 Monitored suspicious user"_s,
                                *colors.color(ColorType::LowTrustHighlight));
        }
        const bool raider = this->message_->flags.has(MessageFlag::Raider);
        const QColor raiderColor = *colors.color(ColorType::RaiderHighlight);
        if (raider && this->message_->flags.has(MessageFlag::FirstMessage))
        {
            labels.emplace_back(u"\u2691 First-time chat from raider"_s,
                                raiderColor);
        }
        else if (raider)
        {
            labels.emplace_back(
                this->message_->raidSourceName.isEmpty()
                    ? u"\u2691 Raider"_s
                    : u"\u2691 Raider from "_s + this->message_->raidSourceName,
                raiderColor);
        }
        else if (this->message_->flags.has(MessageFlag::FirstMessage))
        {
            labels.emplace_back(
                u"\u2726 First-time chat"_s,
                *colors.color(ColorType::FirstMessageHighlight));
        }
        else if (this->message_->flags.has(MessageFlag::ReturningChatter))
        {
            labels.emplace_back(u"\u21BA Returning chatter"_s,
                                QColor(0x00, 0xc8, 0xaf));
        }
        if (this->message_->accountAgeDays >= 0)
        {
            const auto days = this->message_->accountAgeDays;
            labels.emplace_back(
                days == 0 ? u"\u2691 New account \u00B7 made today"_s
                : days == 1
                    ? u"\u2691 New account \u00B7 1 day old"_s
                    : u"\u2691 New account \u00B7 %1 days old"_s.arg(days),
                QColor(0xff, 0x8c, 0x1a));
        }

        if (!labels.empty())
        {
            const auto font = getApp()->getFonts()->getFont(
                FontStyle::ChatMediumBold, this->scale_ * 0.85F);
            for (const auto &[text, color] : labels)
            {
                auto *label = new MessageLabelLayoutElement(text, color, font,
                                                            this->scale_);
                label->setTrailingSpace(true);
                container.addElement(label);
            }
            container.breakLine();
        }
    }

    // Chillerino: a small gap under a Twitch-style announcement header, so
    // the message can't reach into the header's colored row
    const bool announcementHeaderGap =
        getSettings()->twitchStyleAnnouncements &&
        getSettings()->showAnnouncementHeader &&
        this->message_->flags.has(MessageFlag::Announcement);
    bool afterAnnouncementHeader = false;
    bool announcementGapAdded = false;

    for (const auto &element : this->message_->elements)
    {
        if (hideClientNonce)
        {
            break;
        }
        if (announcementHeaderGap && afterAnnouncementHeader &&
            !announcementGapAdded &&
            !element->getFlags().has(MessageElementFlag::AnnouncementHeader))
        {
            container.addElement(
                new SpacerLayoutElement(QSizeF(1, 4.0 * this->scale_)));
            container.breakLine();
            announcementGapAdded = true;
        }
        if (element->getFlags().has(MessageElementFlag::AnnouncementHeader))
        {
            afterAnnouncementHeader = true;
        }
        if (element->getFlags().has(
                MessageElementFlag::AutoModReviewExpanded) &&
            !ctx.autoModReviewExpanded)
        {
            continue;
        }
        if (element->getFlags().has(MessageElementFlag::AutoModReviewCompact) &&
            ctx.autoModReviewExpanded)
        {
            continue;
        }
        if (hideGigantifyReward &&
            element->getFlags().hasAny(
                {MessageElementFlag::ChannelPointReward,
                 MessageElementFlag::ChannelPointRewardHeader}))
        {
            continue;
        }

        if (hideModerated && this->message_->flags.has(MessageFlag::Disabled))
        {
            continue;
        }

        if (this->connectionMessageHidden_)
        {
            continue;
        }

        if (hideBlockedTermAutomodMessages &&
            this->message_->flags.has(MessageFlag::AutoModBlockedTerm))
        {
            continue;
        }

        if (this->message_->flags.has(MessageFlag::RestrictedMessage))
        {
            if (getApp()->getStreamerMode()->shouldHideRestrictedUsers())
            {
                continue;
            }
        }

        if (this->message_->flags.has(MessageFlag::ModerationAction))
        {
            if (hideModerationActions ||
                getApp()->getStreamerMode()->shouldHideModActions())
            {
                continue;
            }
        }

        if (hideSimilar && this->message_->flags.has(MessageFlag::Similar))
        {
            continue;
        }

        if (hideReplies &&
            element->getFlags().has(MessageElementFlag::RepliedMessage))
        {
            continue;
        }

        if (!clientMarkerAdded && clientMarker &&
            (element->getFlags().hasAny(
                 {MessageElementFlag::Badges, MessageElementFlag::Pronouns}) ||
             element->getFlags().has(MessageElementFlag::Username)))
        {
            container.addElement(new ClientDetectionLayoutElement(
                *clientMarker->icon, clientMarker->color, clientMarker->tooltip,
                container.getBadgeScale()));
            clientMarkerAdded = true;
        }

        element->addToContainer(container, ctx);
    }

    this->addLinkPreviews(container);

    if (messageEffect)
    {
        container.breakLine();
        container.addElement(
            new SpacerLayoutElement(QSizeF(1, 5.0 * this->scale_)));
    }

    if (this->height_ != container.getHeight())
    {
        this->deleteBuffer();
    }

    container.endLayout();
    this->announcementHeaderRect_ =
        announcementGapAdded ? container.boundsOfElementsWith(
                                   MessageElementFlag::AnnouncementHeader)
                             : std::nullopt;
    this->height_ = container.getHeight();
    this->firstLineHeight_ = container.getFirstLineHeight();
    this->width_ = static_cast<int>(container.getWidth());
    this->lineCount_ = toCachedMessageMetric(container.getLineCount());
    this->firstMessageCharacterIndex_ =
        toCachedMessageMetric(container.getFirstMessageCharacterIndex());
    this->lastCharacterIndex_ =
        toCachedMessageMetric(container.getLastCharacterIndex());

    this->flags.unset(MessageLayoutFlag::Collapsed);
    if (container.isCollapsed())
    {
        this->flags.set(MessageLayoutFlag::Collapsed);
    }
}

void MessageLayout::addLinkPreviews(MessageLayoutContainer &container)
{
    if (!getSettings()->inlineLinkPreviews ||
        this->message_->flags.has(MessageFlag::Collapsed))
    {
        return;
    }
    const auto scale = container.getScale();
    const auto *theme = getTheme();
    int shown = 0;
    for (const auto &element : this->message_->elements)
    {
        auto *link = dynamic_cast<LinkElement *>(element.get());
        if (link == nullptr || shown >= 2)
        {
            continue;
        }
        auto *info = link->linkInfo();
        if (!info->isResolved())
        {
            continue;
        }

        // The tooltip is HTML: keep the title and description lines
        auto plain =
            QTextDocumentFragment::fromHtml(info->tooltip()).toPlainText();
        QStringList lines;
        for (auto line : plain.split(u'\n'))
        {
            line = line.trimmed();
            if (line.isEmpty() || line.startsWith(u"URL:"_s))
            {
                continue;
            }
            lines.append(line);
            if (lines.size() >= 2)
            {
                break;
            }
        }
        auto text = lines.join(u" \u2014 "_s);
        if (text.size() > 160)
        {
            text = text.left(157) + u"..."_s;
        }
        auto thumbnail = info->hasThumbnail() ? info->thumbnail() : nullptr;
        if (text.isEmpty() && !thumbnail)
        {
            continue;
        }
        ++shown;
        container.breakLine();
        container.addElement(new SpacerLayoutElement(QSizeF(1, 3.0 * scale)));
        container.breakLine();

        if (thumbnail)
        {
            // Starts loading if needed; the chat is laid out again once it
            // has loaded
            thumbnail->pixmapOrLoad();
            auto size = thumbnail->size();
            if (size.width() > 0 && size.height() > 0)
            {
                const qreal maxHeight = 72.0 * scale;
                const qreal maxWidth = 128.0 * scale;
                size = size.scaled(QSizeF(maxWidth, maxHeight),
                                   Qt::KeepAspectRatio);
                container.addElement(
                    new ImageLayoutElement(*link, thumbnail, size));
                container.addElement(
                    new SpacerLayoutElement(QSizeF(6.0 * scale, 1)));
            }
        }

        if (!text.isEmpty())
        {
            const auto style = FontStyle::ChatMediumSmall;
            const auto metrics =
                getApp()->getFonts()->getFontMetrics(style, scale);
            const auto color = theme->messages.textColors.system;
            for (auto word : text.split(u' ', Qt::SkipEmptyParts))
            {
                const QSizeF size(metrics.horizontalAdvance(word),
                                  metrics.height());
                auto *layout =
                    new TextLayoutElement(*link, word, size, color, style,
                                          MessageColor::System, scale);
                layout->setTrailingSpace(true);
                container.addElement(layout);
            }
        }
    }
}

bool MessageLayout::connectionMessageExpired(int delay) const
{
    if (delay < 0 || !this->message_->isConnectionMessage())
    {
        return false;
    }

    // Stay hidden: the age wraps every 24 hours, so an old message would
    // otherwise show up again a day later
    if (this->connectionMessageHidden_ &&
        this->connectionMessageHideDelay_ == delay)
    {
        return true;
    }

    return this->message_->msecsSinceParsed() >= delay * 1000LL;
}

bool MessageLayout::hasMessageEffect() const
{
    const auto &effect = this->message_->messageEffect;
    return !effect.isEmpty() && getSettings()->showMessageEffects &&
           (effect == u"simmer"_s || effect == u"rainbow-eclipse"_s ||
            effect == u"cosmic-abyss"_s);
}

void MessageLayout::paintMessageEffect(QPainter &painter,
                                       const QRectF &rect) const
{
    // Same looks as Twitch web: Emote Party is a blue-to-red frame, Rainbow
    // Eclipse a turning purple/green/blue glow, Cosmic Abyss a starry night
    const qreal scale = this->scale_;
    const qreal thickness = 4.0 * scale;
    const qreal radius = 6.0 * scale;
    const auto ms = getSettings()->animateEmotes
                        ? QDateTime::currentMSecsSinceEpoch()
                        : qint64{0};
    const auto &effect = this->message_->messageEffect;

    const QRectF outer =
        rect.adjusted(1.0 * scale, 1.0 * scale, -1.0 * scale, -1.0 * scale);
    const QRectF inner =
        outer.adjusted(thickness, thickness, -thickness, -thickness);
    QPainterPath ring;
    ring.addRoundedRect(outer, radius, radius);
    QPainterPath hole;
    hole.addRoundedRect(inner, radius * 0.6, radius * 0.6);
    ring = ring.subtracted(hole);

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);

    if (effect == u"rainbow-eclipse"_s)
    {
        // turns once every 4 seconds
        const qreal angle = static_cast<qreal>(ms % 4000) / 4000.0 * 360.0;
        QConicalGradient gradient(outer.center(), -angle);
        gradient.setColorAt(0.0, QColor(0xb2, 0x3f, 0xf8));
        gradient.setColorAt(0.33, QColor(0x3c, 0xc8, 0x90));
        gradient.setColorAt(0.66, QColor(0x38, 0xa7, 0xca));
        gradient.setColorAt(1.0, QColor(0xb2, 0x3f, 0xf8));
        // soft glow, then the ring
        painter.setOpacity(0.35);
        painter.setPen(QPen(QBrush(gradient), thickness * 1.8));
        painter.drawRoundedRect(outer.adjusted(thickness / 2, thickness / 2,
                                               -thickness / 2, -thickness / 2),
                                radius, radius);
        painter.setPen(Qt::NoPen);
        painter.setOpacity(1.0);
        painter.fillPath(ring, gradient);
    }
    else if (effect == u"simmer"_s)
    {
        // gently sliding blue-to-red gradient
        const qreal shift = 0.5 + 0.5 * std::sin(static_cast<qreal>(ms % 6000) /
                                                 6000.0 * 2 * std::numbers::pi);
        QLinearGradient gradient(outer.topLeft(), outer.topRight());
        gradient.setColorAt(0.0, QColor(0x38, 0x66, 0xdd));
        gradient.setColorAt(std::clamp(0.25 + 0.5 * shift, 0.05, 0.95),
                            QColor(0x9b, 0x59, 0x9c));
        gradient.setColorAt(1.0, QColor(0xff, 0x4c, 0x5b));
        painter.fillPath(ring, gradient);

        // little sparks rising out of the top edge
        const auto seed = qHash(this->message_->id);
        for (int i = 0; i < 10; ++i)
        {
            const auto h = qHash(i, seed);
            const qreal x = outer.left() + radius +
                            (h % 1000) / 1000.0 * (outer.width() - 2 * radius);
            const qreal period = 1600.0 + (h % 900);
            const qreal t =
                std::fmod(static_cast<qreal>(ms) + (h % 1600), period) / period;
            const qreal y = outer.top() + thickness - t * thickness * 2.5;
            QColor spark = i % 2 == 0 ? QColor(0xff, 0xd1, 0x6b)
                                      : QColor(0xff, 0x8a, 0x9a);
            spark.setAlphaF(ms == 0 ? 0.8 : 1.0 - t);
            painter.setBrush(spark);
            const qreal r = (1.0 + (h % 3) * 0.5) * scale;
            painter.drawEllipse(QPointF(x, std::max(y, rect.top() + r)), r, r);
        }
    }
    else  // cosmic-abyss
    {
        QLinearGradient gradient(outer.topLeft(), outer.bottomRight());
        gradient.setColorAt(0.0, QColor(0x14, 0x07, 0x3a));
        gradient.setColorAt(0.5, QColor(0x3d, 0x16, 0x8a));
        gradient.setColorAt(1.0, QColor(0x0b, 0x2a, 0x63));
        painter.fillPath(ring, gradient);

        // twinkling stars in the frame
        painter.setClipPath(ring);
        const auto seed = qHash(this->message_->id);
        const int stars = std::max(12, static_cast<int>(outer.width() / 18));
        for (int i = 0; i < stars; ++i)
        {
            const auto h = qHash(i, seed);
            const bool top = i % 2 == 0;
            const qreal x = outer.left() + (h % 1000) / 1000.0 * outer.width();
            const qreal band = (h / 1000 % 100) / 100.0 * thickness;
            const qreal y = top ? outer.top() + band : outer.bottom() - band;
            const qreal twinkle =
                0.5 + 0.5 * std::sin((static_cast<qreal>(ms) / 400.0) +
                                     static_cast<qreal>(h % 628) / 100.0);
            QColor star(Qt::white);
            star.setAlphaF(0.35 + 0.65 * twinkle);
            painter.setBrush(star);
            const qreal r = (0.6 + (h % 3) * 0.3) * scale;
            painter.drawEllipse(QPointF(x, y), r, r);
        }
    }

    painter.restore();
}

MessagePaintResult MessageLayout::paint(const MessagePaintContext &ctx)
{
    MessagePaintResult result;
    if (!this->container_)
    {
        return result;
    }
    auto &container = *this->container_;

    QPixmap *pixmap = this->ensureBuffer(ctx.painter, ctx.canvasWidth,
                                         ctx.messageColors.hasTransparency);

    if (!this->bufferValid_)
    {
        if (ctx.messageColors.hasTransparency)
        {
            pixmap->fill(Qt::transparent);
        }
        this->updateBuffer(pixmap, ctx);
    }

    ctx.painter.drawPixmap(QPoint{0, ctx.y}, *pixmap);

    // Chillerino: Twitch bits message effect frame, drawn live so it can move
    if (this->hasMessageEffect())
    {
        const QRectF effectRect(0, ctx.y,
                                pixmap->deviceIndependentSize().width(),
                                pixmap->deviceIndependentSize().height());
        this->paintMessageEffect(ctx.painter, effectRect);
        if (getSettings()->animateEmotes)
        {
            result.animatedRegion += effectRect.toAlignedRect();
        }
    }

    const AnimatedMessageShadow animatedShadow{
        ctx.messageShadowColor,
        ctx.messageShadowOpacity / 100.0,
        QPointF(ctx.messageShadowOffset) * this->scale_,
        std::clamp(ctx.messageShadowBlur, 0, 8) * this->scale_,
        ctx.messageShadowEmotes,
    };
    const auto *shadow = ctx.paintMessageShadow && ctx.messageShadowOpacity > 0
                             ? &animatedShadow
                             : nullptr;
    const auto animatedRegions = container.paintAnimatedElements(
        ctx.painter, ctx.y, ctx.isCollapsed, shadow, ctx.hoveredElement,
        ctx.hoverAnimateOnly);
    result.animatedRegion += animatedRegions.periodic;
    result.selfTimedAnimatedRegion += animatedRegions.selfTimed;

    // Chillerino: a small live dot above and left of the author's name when
    // they're live on Twitch. Drawn on top (not into the cached picture) so it
    // appears as soon as their live status is known.
    if (getSettings()->showLiveDotOnUsernames && !ctx.isCollapsed &&
        this->message_->platform == MessagePlatform::AnyOrTwitch &&
        !this->message_->loginName.isEmpty() &&
        !this->message_->flags.hasAny(
            {MessageFlag::System, MessageFlag::Whisper}) &&
        LiveUserCache::instance().isLive(this->message_->loginName))
    {
        if (const auto name =
                container.authorNameRect(this->message_->loginName))
        {
            const auto radius = 2.5 * this->scale_;
            const QPointF center(name->left() - radius * 0.3,
                                 ctx.y + name->top() + radius * 1.2);
            ctx.painter.save();
            ctx.painter.setRenderHint(QPainter::Antialiasing);
            ctx.painter.setPen(QPen(ctx.messageColors.regularBg.isValid()
                                        ? ctx.messageColors.regularBg
                                        : QColor(Qt::black),
                                    this->scale_));
            ctx.painter.setBrush(QColor(235, 4, 0));
            ctx.painter.drawEllipse(center, radius, radius);
            ctx.painter.restore();
        }
    }

    if (this->message_->flags.has(MessageFlag::Disabled))
    {
        ctx.painter.fillRect(
            QRect{
                0,
                ctx.y,
                pixmap->width(),
                pixmap->height(),
            },
            ctx.messageColors.disabled);
    }

    if (this->message_->flags.has(MessageFlag::RecentMessage) &&
        ctx.preferences.fadeMessageHistory)
    {
        ctx.painter.fillRect(
            QRect{
                0,
                ctx.y,
                pixmap->width(),
                pixmap->height(),
            },
            ctx.messageColors.disabled);
    }

    if (ctx.preferences.showHighlights && !ctx.isMentions &&
        !this->hasMessageEffect() && this->message_->cardLabel.isEmpty() &&
        ((this->message_->flags.has(MessageFlag::RedeemedChannelPointReward) &&
          !this->message_->usesTwitchGigantifyPresentation()) ||
         this->message_->flags.has(MessageFlag::RedeemedHighlight)) &&
        ctx.preferences.enableRedeemedHighlight)
    {
        ctx.painter.fillRect(
            QRect{
                0,
                ctx.y,
                static_cast<int>(this->scale_ * 4),
                pixmap->height(),
            },
            *ColorProvider::instance().color(ColorType::RedeemedHighlight));
    }

    if (!ctx.selection.isEmpty())
    {
        container.paintSelection(ctx.painter, ctx.messageIndex, ctx.selection,
                                 ctx.y);
    }

    if (ctx.preferences.separateMessages)
    {
        ctx.painter.fillRect(
            QRectF{
                0.0,
                static_cast<qreal>(ctx.y),
                static_cast<qreal>(ctx.canvasWidth),
                1.0,
            },
            ctx.messageColors.messageSeperator);
    }

    if (ctx.isLastReadMessage)
    {
        QColor color;
        if (ctx.preferences.lastMessageColor.isValid())
        {
            color = ctx.preferences.lastMessageColor;
        }
        else
        {
            color = ctx.isWindowFocused
                        ? ctx.messageColors.focusedLastMessageLine
                        : ctx.messageColors.unfocusedLastMessageLine;
        }

        QBrush brush(color, ctx.preferences.lastMessagePattern);

        ctx.painter.fillRect(
            QRectF{
                0,
                ctx.y + container.getHeight() - 1,
                static_cast<qreal>(pixmap->width()),
                1,
            },
            brush);
    }

    this->bufferValid_ = true;

    return result;
}

QPixmap *MessageLayout::ensureBuffer(QPainter &painter, qreal width, bool clear)
{
    if (this->buffer_ != nullptr)
    {
        return this->buffer_.get();
    }

    this->buffer_ = std::make_unique<QPixmap>(
        static_cast<int>(width * painter.device()->devicePixelRatioF()),
        static_cast<int>(this->height_ *
                         painter.device()->devicePixelRatioF()));
    this->buffer_->setDevicePixelRatio(painter.device()->devicePixelRatioF());

    if (clear)
    {
        this->buffer_->fill(Qt::transparent);
    }

    this->bufferValid_ = false;
    DebugCount::increase(DebugObject::MessageDrawingBuffer);
    return this->buffer_.get();
}

void MessageLayout::updateBuffer(QPixmap *buffer,
                                 const MessagePaintContext &ctx)
{
    if (buffer->isNull() || !this->container_)
    {
        return;
    }

    QPainter painter(buffer);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);

    QColor backgroundColor = [&] {
        if (ctx.preferences.alternateMessages &&
            this->flags.has(MessageLayoutFlag::AlternateBackground))
        {
            return ctx.messageColors.alternateBg;
        }

        return ctx.messageColors.regularBg;
    }();

    if (ctx.preferences.showHighlights &&
        this->flags.has(MessageLayoutFlag::AutoModReviewSelected))
    {
        auto selection = ctx.messageColors.selection;
        selection.setAlpha(26);
        backgroundColor = blendThemeHighlight(backgroundColor, selection, 0);
    }

    // Chillerino: remember which highlight color applied so the Twitch-style
    // outline / left-bar looks can draw it as a border instead of a fill.
    const QColor unhighlightedBackground = backgroundColor;
    std::optional<QColor> highlightAccent;
    const auto applyHighlight = [&](const QColor &base, const QColor &highlight,
                                    int opacityAdjustment) {
        highlightAccent = highlight;
        return blendThemeHighlight(base, highlight, opacityAdjustment);
    };

    if (ctx.preferences.showHighlights)
    {
        if (ctx.preferences.enableLowTrustHighlight &&
            (this->message_->flags.has(MessageFlag::MonitoredMessage) ||
             this->message_->flags.has(MessageFlag::RestrictedMessage)))
        {
            backgroundColor = applyHighlight(
                backgroundColor,
                *ctx.colorProvider.color(ColorType::LowTrustHighlight),
                ctx.highlightOpacityAdjustment);
        }
        else if ((this->message_->flags.has(MessageFlag::Raider) ||
                  this->message_->flags.has(MessageFlag::RaidNotice)) &&
                 getSettings()->enableRaiderHighlight)
        {
            backgroundColor = applyHighlight(
                backgroundColor,
                *ctx.colorProvider.color(ColorType::RaiderHighlight),
                ctx.highlightOpacityAdjustment);
        }
        else if (this->message_->flags.has(MessageFlag::FirstMessage) &&
                 ctx.preferences.enableFirstMessageHighlight)
        {
            backgroundColor = applyHighlight(
                backgroundColor,
                *ctx.colorProvider.color(ColorType::FirstMessageHighlight),
                ctx.highlightOpacityAdjustment);
        }
        else if (this->message_->flags.has(MessageFlag::WatchStreak) &&
                 ctx.preferences.enableWatchStreakHighlight)
        {
            backgroundColor =
                applyHighlight(backgroundColor,
                               *ctx.colorProvider.color(ColorType::WatchStreak),
                               ctx.highlightOpacityAdjustment);
        }
        else if ((this->message_->flags.has(MessageFlag::Highlighted) ||
                  this->message_->flags.has(MessageFlag::HighlightedWhisper)) &&
                 !this->flags.has(MessageLayoutFlag::IgnoreHighlights))
        {
            assert(this->message_->highlightColor);
            if (this->message_->highlightColor)
            {
                backgroundColor = applyHighlight(
                    backgroundColor, *this->message_->highlightColor,
                    ctx.highlightOpacityAdjustment);
            }
        }
        else if (this->message_->flags.has(MessageFlag::Announcement) &&
                 ctx.preferences.enableAnnouncementHighlight)
        {
            backgroundColor = applyHighlight(
                backgroundColor,
                *ctx.colorProvider.color(colorTypeFromHelixAnnouncementColor(
                    this->message_->announcementColor,
                    ctx.preferences.enableColoredAnnouncementHighlight)),
                ctx.highlightOpacityAdjustment);
        }
        else if (this->message_->flags.has(MessageFlag::Subscription) &&
                 ctx.preferences.enableSubHighlight)
        {
            backgroundColor = applyHighlight(
                backgroundColor,
                *ctx.colorProvider.color(ColorType::Subscription),
                ctx.highlightOpacityAdjustment);
        }
        else if ((this->message_->flags.has(MessageFlag::RedeemedHighlight) ||
                  (this->message_->flags.has(
                       MessageFlag::RedeemedChannelPointReward) &&
                   !this->message_->usesTwitchGigantifyPresentation())) &&
                 ctx.preferences.enableRedeemedHighlight)
        {
            backgroundColor = applyHighlight(
                backgroundColor,
                *ctx.colorProvider.color(ColorType::RedeemedHighlight),
                ctx.highlightOpacityAdjustment);
        }
        else if (this->message_->flags.has(MessageFlag::ChatWarning) &&
                 ctx.preferences.enableAutomodHighlight)
        {
            backgroundColor = applyHighlight(
                backgroundColor,
                *ctx.colorProvider.color(ColorType::AutomodHighlight),
                ctx.highlightOpacityAdjustment);
        }
        else if (this->message_->flags.has(MessageFlag::AutoMod) ||
                 this->message_->flags.has(MessageFlag::LowTrustUsers))
        {
            if (this->message_->autoModReview)
            {
                if (ctx.preferences.enableAutomodHighlight)
                {
                    auto accent =
                        *ctx.colorProvider.color(ColorType::AutomodHighlight);
                    if (this->flags.has(
                            MessageLayoutFlag::AutoModReviewChannel))
                    {
                        accent.setAlpha(18);
                    }
                    backgroundColor =
                        applyHighlight(backgroundColor, accent,
                                       ctx.highlightOpacityAdjustment);
                }
            }
            else if (ctx.preferences.enableAutomodHighlight &&
                     (this->message_->flags.has(
                          MessageFlag::AutoModOffendingMessage) ||
                      this->message_->flags.has(
                          MessageFlag::AutoModOffendingMessageHeader)))
            {
                backgroundColor = applyHighlight(
                    backgroundColor,
                    *ctx.colorProvider.color(ColorType::AutomodHighlight),
                    ctx.highlightOpacityAdjustment);
            }
            else if (ctx.preferences.enableAutomodHighlight)
            {
                backgroundColor = applyHighlight(
                    backgroundColor,
                    HighlightPhrase::FALLBACK_AUTOMOD_HIGHLIGHT_COLOR,
                    ctx.highlightOpacityAdjustment);
            }
        }
        else if (this->message_->flags.has(MessageFlag::Debug))
        {
            backgroundColor = QColor("#4A273D");
        }
        else if ((ctx.preferences.enableClientDetectionHighlight &&
                  this->message_->clientDetection !=
                      Message::ClientDetectionStatus::Unknown &&
                  this->message_->clientDetection !=
                      Message::ClientDetectionStatus::Abnormal) ||
                 (ctx.preferences.enableAbnormalClientDetectionHighlight &&
                  this->message_->clientDetection ==
                      Message::ClientDetectionStatus::Abnormal))
        {
            switch (this->message_->clientDetection)
            {
                case Message::ClientDetectionStatus::Web:
                    backgroundColor =
                        applyHighlight(backgroundColor,
                                       ctx.preferences.clientDetectionWebColor,
                                       ctx.highlightOpacityAdjustment);
                    break;
                case Message::ClientDetectionStatus::Android:
                    backgroundColor = applyHighlight(
                        backgroundColor,
                        ctx.preferences.clientDetectionAndroidColor,
                        ctx.highlightOpacityAdjustment);
                    break;
                case Message::ClientDetectionStatus::IOS:
                    backgroundColor =
                        applyHighlight(backgroundColor,
                                       ctx.preferences.clientDetectionIosColor,
                                       ctx.highlightOpacityAdjustment);
                    break;
                case Message::ClientDetectionStatus::Abnormal:
                    backgroundColor = applyHighlight(
                        backgroundColor,
                        ctx.preferences.clientDetectionAbnormalColor,
                        ctx.highlightOpacityAdjustment);
                    break;
                case Message::ClientDetectionStatus::Unknown:
                    break;
            }
        }
        else if (this->message_->flags.has(
                     MessageFlag::UncategorizedNotification))
        {
            backgroundColor = applyHighlight(
                backgroundColor,
                *ctx.colorProvider.color(ColorType::Subscription),
                ctx.highlightOpacityAdjustment);
        }
    }

    // Chillerino: Twitch-web style highlights. Swap the solid fill for a faint
    // tint plus a crisp border (or a left strip) in the highlight's color.
    // Announcements get their own Twitch-style box: a gradient border and a
    // colored header row.
    // Chillerino: a message effect replaces the highlight look
    const bool messageEffect = this->hasMessageEffect();
    const bool isCard = !this->message_->cardLabel.isEmpty();
    if (messageEffect || isCard)
    {
        highlightAccent.reset();
        backgroundColor = unhighlightedBackground;
    }
    const bool twitchAnnouncement =
        highlightAccent.has_value() &&
        ctx.preferences.twitchStyleAnnouncements &&
        this->message_->flags.has(MessageFlag::Announcement) &&
        !this->message_->autoModReview;
    const bool drawHighlightBorder =
        highlightAccent.has_value() && !twitchAnnouncement &&
        ctx.preferences.highlightStyle != MessageHighlightStyle::Fill &&
        !this->message_->autoModReview;
    if (drawHighlightBorder || twitchAnnouncement)
    {
        QColor tint = *highlightAccent;
        tint.setAlphaF(std::clamp(
            tint.alphaF() * 0.35 + ctx.highlightOpacityAdjustment / 400.0, 0.0,
            1.0));
        backgroundColor = blendThemeHighlight(unhighlightedBackground, tint, 0);
    }

    painter.fillRect(buffer->rect(), backgroundColor);
    if (isCard)
    {
        // Twitch-style card: slightly raised, rounded, with a stripe in the
        // category's color
        const qreal scale = this->scale_;
        const QRectF bounds(QPointF(), buffer->deviceIndependentSize());
        const QRectF card = bounds.adjusted(3.0 * scale, 2.0 * scale,
                                            -3.0 * scale, -2.0 * scale);
        const bool dark = unhighlightedBackground.lightnessF() < 0.5;
        const QColor mix = dark ? QColor(255, 255, 255) : QColor(0, 0, 0);
        const qreal amount = dark ? 0.06 : 0.04;
        const QColor cardBackground(
            int(unhighlightedBackground.red() * (1 - amount) +
                mix.red() * amount),
            int(unhighlightedBackground.green() * (1 - amount) +
                mix.green() * amount),
            int(unhighlightedBackground.blue() * (1 - amount) +
                mix.blue() * amount));
        const qreal radius = 6.0 * scale;

        painter.save();
        painter.setRenderHint(QPainter::Antialiasing);
        QPainterPath shape;
        shape.addRoundedRect(card, radius, radius);
        painter.fillPath(shape, cardBackground);
        painter.setClipPath(shape);
        QColor stripe = this->message_->cardColor;
        stripe.setAlpha(255);
        painter.fillRect(
            QRectF(card.left(), card.top(), 3.0 * scale, card.height()),
            stripe);
        painter.restore();
    }
    if (drawHighlightBorder)
    {
        QColor accent = *highlightAccent;
        accent.setAlphaF(std::clamp(
            0.85 + ctx.highlightOpacityAdjustment / 200.0, 0.25, 1.0));
        const qreal scale = this->scale_;
        const QRectF bounds(QPointF(), buffer->deviceIndependentSize());

        painter.save();
        painter.setRenderHint(QPainter::Antialiasing);
        if (ctx.preferences.highlightStyle == MessageHighlightStyle::Outline)
        {
            const qreal penWidth = std::max(1.0, 1.5 * scale);
            const qreal inset = 1.0 * scale + penWidth / 2.0;
            const qreal radius = 4.0 * scale;
            painter.setPen(QPen(accent, penWidth));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(
                bounds.adjusted(inset, inset, -inset, -inset), radius, radius);
        }
        else
        {
            const qreal barWidth = std::max(2.0, 3.0 * scale);
            painter.setPen(Qt::NoPen);
            painter.setBrush(accent);
            painter.drawRect(QRectF(0, 0, barWidth, bounds.height()));
        }
        painter.restore();
    }
    if (twitchAnnouncement)
    {
        // Twitch web's announcement gradients, per announcement color
        QColor from = *highlightAccent;
        from.setAlpha(255);
        QColor to = from.lighter(135);
        if (ctx.preferences.enableColoredAnnouncementHighlight)
        {
            switch (this->message_->announcementColor)
            {
                case HelixAnnouncementColor::Blue:
                    from = QColor(0x00, 0xd6, 0xd6);
                    to = QColor(0x91, 0x46, 0xff);
                    break;
                case HelixAnnouncementColor::Green:
                    from = QColor(0x00, 0xdb, 0x84);
                    to = QColor(0x57, 0xbe, 0xe6);
                    break;
                case HelixAnnouncementColor::Orange:
                    from = QColor(0xff, 0xb3, 0x1a);
                    to = QColor(0xe0, 0xe0, 0x00);
                    break;
                case HelixAnnouncementColor::Purple:
                    from = QColor(0x91, 0x46, 0xff);
                    to = QColor(0xff, 0x75, 0xe6);
                    break;
                case HelixAnnouncementColor::Primary:
                    break;
            }
        }

        const qreal scale = this->scale_;
        const QRectF bounds(QPointF(), buffer->deviceIndependentSize());
        QLinearGradient gradient(bounds.topLeft(), bounds.bottomRight());
        gradient.setColorAt(0, from);
        gradient.setColorAt(1, to);

        painter.save();
        painter.setRenderHint(QPainter::Antialiasing);

        // Colored header row behind the "Announcement" line
        if (this->announcementHeaderRect_)
        {
            // From the top of the header line to the middle of the gap
            // under it
            const qreal headerTop = std::max<qreal>(
                0, this->announcementHeaderRect_->top() - 3.0 * scale);
            const qreal headerBottom = std::min<qreal>(
                this->announcementHeaderRect_->bottom() + 2.0 * scale,
                bounds.height());
            QColor headerFrom = from;
            QColor headerTo = to;
            headerFrom.setAlphaF(0.38F);
            headerTo.setAlphaF(0.30F);
            QLinearGradient headerGradient(bounds.topLeft(), bounds.topRight());
            headerGradient.setColorAt(0, headerFrom);
            headerGradient.setColorAt(1, headerTo);
            QPainterPath clip;
            clip.addRoundedRect(bounds, 5.0 * scale, 5.0 * scale);
            painter.save();
            painter.setClipPath(clip);
            painter.fillRect(
                QRectF(0, headerTop, bounds.width(), headerBottom - headerTop),
                headerGradient);
            painter.restore();
        }

        // Gradient border around the whole announcement
        const qreal penWidth = std::max(2.0, 3.0 * scale);
        const qreal inset = 1.0 * scale + penWidth / 2.0;
        const qreal radius = 5.0 * scale;
        painter.setPen(QPen(QBrush(gradient), penWidth));
        painter.setBrush(Qt::NoBrush);
        painter.drawRoundedRect(bounds.adjusted(inset, inset, -inset, -inset),
                                radius, radius);
        painter.restore();
    }
    if (ctx.preferences.showHighlights && this->message_->autoModReview)
    {
        const bool selected =
            this->flags.has(MessageLayoutFlag::AutoModReviewSelected);
        auto accent =
            selected ? ctx.messageColors.linkText
                     : *ctx.colorProvider.color(ColorType::AutomodHighlight);
        accent.setAlpha(selected ? 205 : 110);
        painter.fillRect(
            QRectF(0, 0, std::max(1.0, (selected ? 2.0 : 1.0) * this->scale_),
                   buffer->height()),
            accent);
    }

    if (ctx.paintMessageShadow && ctx.messageShadowOpacity > 0)
    {
        QImage shadow(buffer->size(), QImage::Format_ARGB32_Premultiplied);
        shadow.setDevicePixelRatio(buffer->devicePixelRatio());
        shadow.fill(Qt::transparent);
        {
            QPainter shadowPainter(&shadow);
            shadowPainter.setRenderHint(QPainter::SmoothPixmapTransform);

            this->container_->paintElements(shadowPainter, ctx, false,
                                            ctx.messageShadowEmotes);
            shadowPainter.setCompositionMode(
                QPainter::CompositionMode_SourceIn);
            shadowPainter.fillRect(
                QRectF(QPointF(), shadow.deviceIndependentSize()),
                ctx.messageShadowColor);
        }
        const int blur = std::clamp(ctx.messageShadowBlur, 0, 8);
        if (blur > 0)
        {
            const auto pixelRadius =
                qRound(blur * this->scale_ * shadow.devicePixelRatio());
            shadow = blurThemeShadow(std::move(shadow), pixelRadius);
        }
        const auto shadowPixmap = QPixmap::fromImage(std::move(shadow));

        painter.save();
        const QPointF offset{
            ctx.messageShadowOffset.x() * this->scale_,
            ctx.messageShadowOffset.y() * this->scale_,
        };
        painter.setOpacity(ctx.messageShadowOpacity / 100.0);
        painter.drawPixmap(offset, shadowPixmap);
        painter.restore();
    }

    assert(this->container_);
    this->container_->paintElements(painter, ctx);

#ifdef FOURTF
    painter.setPen(QColor(255, 0, 0));
    painter.drawRect(buffer->rect().x(), buffer->rect().y(),
                     buffer->rect().width() - 1, buffer->rect().height() - 1);

    QTextOption option;
    option.setAlignment(Qt::AlignRight | Qt::AlignTop);

    painter.drawText(QRectF(1, 1, this->container_->getWidth() - 3, 1000),
                     QString::number(this->layoutCount_) + ", " +
                         QString::number(++this->bufferUpdatedCount_),
                     option);
#endif
}

void MessageLayout::invalidateBuffer()
{
    this->bufferValid_ = false;
}

void MessageLayout::deleteBuffer()
{
    if (this->buffer_ != nullptr)
    {
        DebugCount::decrease(DebugObject::MessageDrawingBuffer);

        this->buffer_ = nullptr;
    }
}

void MessageLayout::deleteCache()
{
    if (this->container_)
    {
        this->container_->releasePickerImages();
    }
    this->deleteBuffer();
    this->container_.reset();
}

bool MessageLayout::hasCache() const
{
    return this->container_ != nullptr;
}

const MessageLayoutElement *MessageLayout::getElementAt(QPointF point) const
{
    return this->container_ ? this->container_->getElementAt(point) : nullptr;
}

std::pair<int, int> MessageLayout::getWordBounds(
    const MessageLayoutElement *hoveredElement, QPointF relativePos) const
{
    if (hoveredElement->getWordId() != -1)
    {
        assert(this->container_);
        return this->container_->getWordBounds(hoveredElement);
    }

    const auto wordStart = this->getSelectionIndex(relativePos) -
                           hoveredElement->getMouseOverIndex(relativePos);
    const auto selectionLength = hoveredElement->getSelectionIndexCount();
    const auto length = hoveredElement->hasTrailingSpace() ? selectionLength - 1
                                                           : selectionLength;

    return {wordStart, wordStart + length};
}

size_t MessageLayout::getLastCharacterIndex() const
{
    return this->lastCharacterIndex_;
}

size_t MessageLayout::getFirstMessageCharacterIndex() const
{
    return this->firstMessageCharacterIndex_;
}

size_t MessageLayout::getSelectionIndex(QPointF position) const
{
    return this->container_ ? this->container_->getSelectionIndex(position) : 0;
}

void MessageLayout::addSelectionText(QString &str, uint32_t from, uint32_t to,
                                     CopyMode copymode)
{
    if (this->container_)
    {
        this->container_->addSelectionText(str, from, to, copymode);
    }
}

}  // namespace chatterino
