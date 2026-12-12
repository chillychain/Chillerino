// SPDX-FileCopyrightText: 2018 Contributors to Chatterino <https://chatterino.com>
//
// SPDX-License-Identifier: MIT

#include "Application.hpp"
#include "common/Channel.hpp"
#include "common/Literals.hpp"
#include "common/network/NetworkRequest.hpp"
#include "common/network/NetworkResult.hpp"
#include "common/QLogging.hpp"
#include "controllers/accounts/AccountController.hpp"
#include "controllers/commands/builtin/twitch/LowTrust.hpp"
#include "controllers/commands/Command.hpp"
#include "controllers/commands/CommandController.hpp"
#include "controllers/highlights/HighlightBlacklistUser.hpp"
#include "controllers/hotkeys/HotkeyController.hpp"
#include "controllers/ignores/HiddenUser.hpp"
#include "controllers/ignores/HiddenUserController.hpp"
#include "controllers/userdata/UserDataController.hpp"
#include "messages/Emote.hpp"
#include "messages/Link.hpp"
#include "messages/Message.hpp"
#include "messages/MessageBuilder.hpp"
#include "messages/MessageElement.hpp"
#include "providers/badgehq/BadgeHQBadges.hpp"
#include "providers/bilibili/BilibiliChannel.hpp"
#include "providers/bluzyrino/BluzyrinoBadges.hpp"
#include "providers/bttv/BttvBadges.hpp"
#include "providers/chatterino/ChatterinoBadges.hpp"
#include "providers/ffz/FfzBadges.hpp"
#include "providers/ffzap/FfzApBadges.hpp"
#include "providers/homies/HomiesBadges.hpp"
#include "providers/IvrApi.hpp"
#include "providers/jilchat/JilChatBadges.hpp"
#include "providers/kick/KickAccount.hpp"
#include "providers/kick/KickApi.hpp"
#include "providers/kick/KickChatServer.hpp"
#include "providers/moltorino/MoltorinoAuth.hpp"
#include "providers/moltorino/MoltorinoSupporterBadges.hpp"
#include "providers/pronouns/Pronouns.hpp"
#include "providers/seventv/SeventvBadges.hpp"
#include "providers/seventv/SeventvPaints.hpp"
#include "providers/tiktok/TikTokAccount.hpp"
#include "providers/tiktok/TikTokBadge.hpp"
#include "providers/tiktok/TikTokChannel.hpp"
#include "providers/tiktok/TikTokChatServer.hpp"
#include "providers/tiktok/TikTokEmotes.hpp"
#include "providers/twitch/api/Helix.hpp"
#include "providers/twitch/api/TwitchGql.hpp"
#include "providers/twitch/TwitchAccount.hpp"
#include "providers/twitch/TwitchBadge.hpp"
#include "providers/twitch/TwitchBadges.hpp"
#include "providers/twitch/TwitchChannel.hpp"
#include "providers/twitch/TwitchIrcServer.hpp"
#include "providers/twitch/TwitchNameHistory.hpp"
#include "providers/twitch/TwitchUsers.hpp"
#include "providers/wydios/WydiosBadges.hpp"
#include "providers/youtube/YouTubeAccount.hpp"
#include "providers/youtube/YouTubeChannel.hpp"
#include "providers/youtube/YouTubeMessageBuilder.hpp"
#include "singletons/Fonts.hpp"
#include "singletons/Resources.hpp"
#include "singletons/Settings.hpp"
#include "singletons/StreamerMode.hpp"
#include "singletons/Theme.hpp"
#include "singletons/WindowManager.hpp"
#include "util/Clipboard.hpp"
#include "util/FormatTime.hpp"
#include "util/Helpers.hpp"
#include "util/IncognitoBrowser.hpp"
#include "util/IrcHelpers.hpp"
#include "util/LayoutCreator.hpp"
#include "util/PostToThread.hpp"
#include "util/Twitch.hpp"
#include "widgets/buttons/DrawnButton.hpp"
#include "widgets/buttons/LabelButton.hpp"
#include "widgets/buttons/PixmapButton.hpp"
#include "widgets/dialogs/EditUserNotesDialog.hpp"
#include "widgets/dialogs/ModeratorCommentsView.hpp"
#include "widgets/dialogs/UserBadgesView.hpp"
#include "widgets/dialogs/UserInfoPopup.hpp"
#include "widgets/dialogs/UserInfoPopupShared.hpp"
#include "widgets/dialogs/UserLogsView.hpp"
#include "widgets/dialogs/UserRolesView.hpp"
#include "widgets/helper/ChannelView.hpp"
#include "widgets/helper/Line.hpp"
#include "widgets/helper/LiveIndicator.hpp"
#include "widgets/helper/RowWrapLayout.hpp"
#include "widgets/helper/ScalingSpacerItem.hpp"
#include "widgets/Label.hpp"
#include "widgets/layout/FlowLayout.hpp"
#include "widgets/MarkdownLabel.hpp"
#include "widgets/Notebook.hpp"
#include "widgets/Scrollbar.hpp"
#include "widgets/splits/Split.hpp"
#include "widgets/splits/SplitInput.hpp"
#include "widgets/TooltipWidget.hpp"
#include "widgets/Window.hpp"

#include <IrcMessage>
#include <QBuffer>
#include <QCache>
#include <QCheckBox>
#include <QColor>
#include <QCryptographicHash>
#include <QDate>
#include <QDesktopServices>
#include <QDialog>
#include <QFile>
#include <QFileInfo>
#include <QFontMetrics>
#include <QFrame>
#include <QGridLayout>
#include <QGuiApplication>
#include <QHash>
#include <QHBoxLayout>
#include <QHelpEvent>
#include <QIcon>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QKeyEvent>
#include <QLabel>
#include <QLinearGradient>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QMovie>
#include <QPainter>
#include <QPainterPath>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QShowEvent>
#include <QStackedWidget>
#include <QStringBuilder>
#include <QSvgRenderer>
#include <QTimer>
#include <QTimeZone>
#include <QToolTip>
#include <QUrl>
#include <QUrlQuery>
#include <QVBoxLayout>
#include <QWidgetAction>

#include <algorithm>
#include <array>
#include <climits>
#include <functional>
#include <limits>
#include <memory>
#include <tuple>
#include <utility>

// Chillerino: the parts of the usercard for Kick, YouTube, TikTok and
// Bilibili users

using namespace chatterino::usercard;
using namespace chatterino::literals;

namespace {

/// The first object under `key` anywhere in a JSON tree
QJsonObject findJsonObject(const QJsonValue &value, const QString &key,
                           int depth = 0)
{
    if (depth > 40)
    {
        return {};
    }
    if (value.isObject())
    {
        const auto object = value.toObject();
        if (auto it = object.find(key); it != object.end() && it->isObject())
        {
            return it->toObject();
        }
        for (auto it = object.begin(); it != object.end(); ++it)
        {
            auto found = findJsonObject(it.value(), key, depth + 1);
            if (!found.isEmpty())
            {
                return found;
            }
        }
    }
    else if (value.isArray())
    {
        for (const auto &item : value.toArray())
        {
            auto found = findJsonObject(item, key, depth + 1);
            if (!found.isEmpty())
            {
                return found;
            }
        }
    }
    return {};
}

/// YouTube writes text as a plain string, {"content": ...} or
/// {"simpleText": ...}
QString youtubeText(const QJsonValue &value)
{
    if (value.isString())
    {
        return value.toString();
    }
    const auto object = value.toObject();
    if (object.contains(u"content"_s))
    {
        return object.value(u"content"_s).toString();
    }
    if (object.contains(u"simpleText"_s))
    {
        return object.value(u"simpleText"_s).toString();
    }
    QString text;
    for (const auto &run : object.value(u"runs"_s).toArray())
    {
        text += run.toObject().value(u"text"_s).toString();
    }
    return text;
}

}  // namespace

namespace chatterino {

using namespace literals;

void UserInfoPopup::updateKickUserData()
{
    assert(this->isKick_);

    auto onChannelFetchFailed = [](UserInfoPopup *self) {
        // this can occur when the account doesn't exist.
        if (getSettings()->showUsercardFollowerCount)
        {
            self->ui_.followerCountLabel->setText(
                TEXT_FOLLOWERS.arg(TEXT_UNAVAILABLE));
            self->ui_.followerCountLabel->setVisible(true);
        }
        if (getSettings()->showUsercardCreatedDate)
        {
            self->ui_.createdDateLabel->setText(
                TEXT_CREATED.arg(TEXT_UNAVAILABLE));
            self->ui_.createdDateLabel->setVisible(true);
        }

        self->ui_.nameLabel->setText(
            self->userName_.isEmpty()
                ? QStringLiteral("User ID %1").arg(self->userId_)
                : self->userName_);

        self->ui_.userIDLabel->setText(u"ID " % TEXT_UNAVAILABLE);
        self->ui_.userIDLabel->setProperty("copy-text",
                                           TEXT_UNAVAILABLE.toString());

        self->seventvUserRequestGeneration_++;
        self->seventvUserID_.clear();
        self->seventvUserLookupInFlight_ = false;
        self->seventvUserLookupFinished_ = true;
        self->refreshSevenTVUserButtonVisibility();
    };
    auto onChannelFetched = [](UserInfoPopup *self,
                               const KickPrivateChannelInfo &channel) {
        self->kickUserSlug_ = channel.slug;

        const bool distinctSlug = channel.user.username.compare(
                                      channel.slug, Qt::CaseInsensitive) != 0;
        self->ui_.localizedNameLabel->setText(channel.slug);
        self->ui_.localizedNameLabel->setProperty("copy-text", channel.slug);
        self->ui_.localizedNameLabel->setVisible(distinctSlug);
        self->ui_.localizedNameCopyButton->setVisible(distinctSlug);

        if (self->userName_ != channel.user.username)
        {
            self->userName_ = channel.user.username;
            self->ui_.nameLabel->setText(channel.user.username);

            // Ensure recent messages are shown
            self->updateLatestMessages();
        }

        self->kickUserID_ = channel.user.userID;
        auto userIDStr = QString::number(self->kickUserID_);
        self->userId_ = u"kick:" % userIDStr;
        self->helixAvatarUrl_ = channel.user.profilePictureURL.value_or(
            u"https://kick.com/img/default-profile-pictures/default-avatar-2.webp"_s);
        self->updateAvatarUrl();
        // Chillerino: Kick profile banners too
        self->loadIvrBanner(channel.bannerUrl);
        if (channel.isLive.value_or(false) && channel.channelID != 0)
        {
            self->setAvatarLivePreview(
                u"https://web.kick.com/api/v1/channels/%1/thumbnail.jpeg"
                u"?height=180"_s.arg(channel.channelID),
                channel.streamTitle.toHtmlEscaped() + u"<br>"_s +
                    channel.categoryName.toHtmlEscaped() + u" · "_s +
                    localizeNumbers(channel.viewerCount) + u" viewers"_s);
        }
        self->updateNotes();

        self->ui_.nameLabel->setText(channel.user.username);
        self->ui_.nameLabel->setProperty("copy-text", channel.user.username);
        self->ui_.nameLabel->setProperty("paint-login", channel.user.username);

        self->setWindowTitle(TEXT_TITLE.arg(
            channel.user.username, self->underlyingChannel_->getName()));
        if (getSettings()->showUsercardCreatedDate)
        {
            self->ui_.createdDateLabel->setText(
                TEXT_CREATED.arg(createdWithAge(channel.chatroom.createdAt)));
            self->ui_.createdDateLabel->setToolTip(
                formatLongFriendlyDuration(channel.chatroom.createdAt,
                                           QDateTime::currentDateTimeUtc()) +
                u" ago"_s);
            self->ui_.createdDateLabel->setMouseTracking(true);
            self->ui_.createdDateLabel->setVisible(true);
        }
        self->ui_.userIDLabel->setText(TEXT_USER_ID % userIDStr);
        self->ui_.userIDLabel->setProperty("copy-text", userIDStr);

        if (getApp()->getStreamerMode()->isEnabled() &&
            getSettings()->streamerModeHideUsercardAvatars)
        {
            self->ui_.avatarButton->setPixmap(getResources().streamerMode);
            if (getSettings()->showSevenTVUsercardButton)
            {
                self->loadSevenTVAvatar(userIDStr, true, false);
            }
        }
        else
        {
            self->loadAvatar(userIDStr, self->helixAvatarUrl_, true);
        }

        if (!channel.user.profilePictureURL)
        {
            const auto generation = self->userDataRequestGeneration_;
            KickApi::privateChannelInfoSmall(
                channel.slug,
                [weak = QPointer(self), generation](const auto &res) {
                    if (!weak || !res || !weak->isKick_ ||
                        weak->userDataRequestGeneration_ != generation ||
                        !res->user.profilePictureURL)
                    {
                        return;
                    }
                    weak->helixAvatarUrl_ = *res->user.profilePictureURL;
                    weak->avatarPixmap_ = {};
                    weak->updateAvatarUrl();
                    if (!(getApp()->getStreamerMode()->isEnabled() &&
                          getSettings()->streamerModeHideUsercardAvatars))
                    {
                        weak->loadAvatar(QString::number(weak->kickUserID_),
                                         weak->helixAvatarUrl_, true, false);
                    }
                });
        }

        if (getSettings()->showUsercardFollowerCount)
        {
            self->ui_.followerCountLabel->setText(
                TEXT_FOLLOWERS.arg(localizeNumbers(channel.followersCount)));
            self->ui_.followerCountLabel->setVisible(true);
        }

        self->targetBlocked_ = false;
        self->targetBlockStateAccountName_.clear();
        self->canChangeTargetBlock_ = false;
        self->refreshLocalUserActions();
    };

    const auto requestGeneration = this->userDataRequestGeneration_;
    auto fetchChannelInfo = [self = QPointer(this), requestGeneration,
                             onChannelFetched,
                             onChannelFetchFailed](const QString &userName) {
        KickApi::privateChannelInfo(
            userName, [self, requestGeneration, onChannelFetched,
                       onChannelFetchFailed](const auto &res) {
                if (!self)
                {
                    return;
                }
                if (self->userDataRequestGeneration_ != requestGeneration ||
                    !self->isKick_)
                {
                    return;
                }
                if (res)
                {
                    onChannelFetched(self.get(), *res);
                }
                else
                {
                    qCDebug(chatterinoKick)
                        << "Channel fetch failed" << res.error();
                    onChannelFetchFailed(self.get());
                }
            });
    };
    auto fetchUserInChannelInfo = [self = QPointer(this), requestGeneration,
                                   channelName =
                                       this->underlyingChannel_->getName()](
                                      const QString &userName) {
        KickApi::privateUserInChannelInfo(
            userName, channelName, [self, requestGeneration](const auto &res) {
                if (!self || !res ||
                    self->userDataRequestGeneration_ != requestGeneration ||
                    !self->isKick_)
                {
                    return;
                }

                self->setFollowage(res->followingSince.value_or(QDateTime{}));

                if (getSettings()->showUsercardSubage &&
                    res->subscriptionMonths)
                {
                    auto subageText = QString("Subscribed for %1 months")
                                          .arg(*res->subscriptionMonths);
                    if (getSettings()->showUsercardSubageRelativeTime)
                    {
                        subageText +=
                            formatUsercardYearsMonths(*res->subscriptionMonths);
                    }
                    self->ui_.subageLabel->setText(subageText);
                    self->updateUsercardStatusIcons();
                    self->ui_.subageRow->setVisible(true);
                    self->ui_.subageIcon->setVisible(true);
                }
                else if (getSettings()->showUsercardSubage)
                {
                    self->ui_.subageLabel->setText({});
                    self->ui_.subageRow->hide();
                    self->ui_.subageIcon->setVisible(false);
                }
            });
    };

    if (!this->userId_.isEmpty() && this->userName_.isEmpty())
    {
        bool ok = false;
        const auto userID = this->userId_.toULongLong(&ok);
        if (!ok || userID == 0)
        {
            onChannelFetchFailed(this);
        }
        else
        {
            std::array<uint64_t, 1> userIDs{userID};
            getKickApi()->getChannels(
                userIDs,
                [self = QPointer(this), requestGeneration, onChannelFetchFailed,
                 fetchChannelInfo, fetchUserInChannelInfo](const auto &res) {
                    if (!self ||
                        self->userDataRequestGeneration_ != requestGeneration ||
                        !self->isKick_)
                    {
                        return;
                    }
                    if (!res || res->size() != 1 || res->front().slug.isEmpty())
                    {
                        onChannelFetchFailed(self.get());
                        return;
                    }
                    fetchChannelInfo(res->front().slug);
                    fetchUserInChannelInfo(res->front().slug);
                });
        }
    }
    else
    {
        fetchChannelInfo(this->userName_);
        fetchUserInChannelInfo(this->userName_);
    }

    this->canChangeTargetBlock_ = false;
    this->canChangeTargetHighlightIgnore_ = false;
    this->canEditTargetNotes_ = false;
    this->targetBlockStateAccountName_.clear();
    this->refreshUsercardActionPlacements();
}

void UserInfoPopup::onKickProfilePictureClick(Qt::MouseButton button)
{
    assert(this->isKick_);
    auto channelURL = QUrl("https://kick.com/" + this->kickUserSlug_);

    switch (button)
    {
        case Qt::LeftButton: {
            QDesktopServices::openUrl(channelURL);
        }
        break;

        // largely the same as on Twitch
        case Qt::RightButton: {
            if (this->avatarUrl_.isEmpty())
            {
                return;
            }

            auto *menu = new QMenu(this);
            menu->setAttribute(Qt::WA_DeleteOnClose);

            auto avatarUrl = this->avatarUrl_;

            // add context menu actions
            menu->addAction("Open &avatar in browser", this, [avatarUrl] {
                QDesktopServices::openUrl(QUrl(avatarUrl));
            });

            menu->addAction("Copy a&vatar link", this, [avatarUrl] {
                crossPlatformCopy(avatarUrl);
            });

            // we need to assign login name for msvc compilation
            auto username = this->userName_.toLower();
            menu->addAction(
                "Open channel in a new &popup window", this, [username] {
                    auto *app = getApp();
                    auto *split = app->getWindows()
                                      ->createWindow(WindowType::Popup, true)
                                      .getNotebook()
                                      .getOrAddSelectedPage()
                                      ->appendNewSplit(false);
                    split->setChannel(
                        app->getKickChatServer()->getOrCreate(username));
                });

            menu->addAction("Open channel in a new &tab", this, [username] {
                SplitContainer *container = getApp()
                                                ->getWindows()
                                                ->getMainWindow()
                                                .getNotebook()
                                                .addPage(true);
                auto *split = new Split(container);
                split->setChannel(
                    getApp()->getKickChatServer()->getOrCreate(username));
                container->insertSplit(split);
            });

            menu->addAction("Open channel in &browser", this, [channelURL] {
                QDesktopServices::openUrl(channelURL);
            });

            this->appendCommonProfileActions(menu);

            menu->popup(QCursor::pos());
            menu->raise();
        }
        break;

        default:
            break;
    }
}

void UserInfoPopup::setYouTubeData(const MessagePtr &message,
                                   const YouTubeAuthor &selectedAuthor,
                                   const ChannelPtr &contextChannel,
                                   const ChannelPtr &openingChannel)
{
    this->showActivityPage(ActivityPage::Messages);
    auto youtubeChannel =
        std::dynamic_pointer_cast<YouTubeChannel>(contextChannel);
    if (!message || message->platform != MessagePlatform::YouTube ||
        !youtubeChannel || selectedAuthor.channelId.isEmpty())
    {
        this->deleteLater();
        return;
    }

    this->isYouTube_ = true;
    this->isTikTok_ = false;
    this->isBilibili_ = false;
    this->isKick_ = false;
    this->loadYouTubeBanner(selectedAuthor.channelId);
    this->loadYouTubeAbout(selectedAuthor.channelId);
    this->identityUserColor_ = {};
    this->messageUserColor_ = {};
    this->apiUserColor_ = {};
    this->apiUserColorLookupFinished_ = true;
    this->twitchUserLookupFinished_ = true;
    this->followStatusKnown_ = false;
    this->following_ = false;
    this->followStatusRequestInFlight_ = false;
    this->followMutationInFlight_ = false;
    this->ui_.followButton->hide();
    this->channel_ = openingChannel ? openingChannel : contextChannel;
    this->underlyingChannel_ = std::move(contextChannel);
    this->userId_ = selectedAuthor.channelId;
    this->resetTargetState();

    auto author = selectedAuthor;
    author.channelId = this->userId_;
    this->userName_ = visibleYouTubeName(author.displayName);
    if (this->userName_.isEmpty() && message->userID == this->userId_)
    {
        this->userName_ = visibleYouTubeName(message->displayName);
        if (this->userName_.isEmpty())
        {
            this->userName_ = visibleYouTubeName(message->loginName);
        }
    }
    if (this->userName_.isEmpty())
    {
        this->userName_ = this->userId_;
    }
    this->platformHandle_ = visibleYouTubeName(author.handle);
    this->youtubeTargetIsOwner_ =
        author.isOwner || this->userId_ == youtubeChannel->channelID();
    this->youtubeTargetIsModerator_ = author.isModerator;
    this->isBroadcaster_ = this->youtubeTargetIsOwner_;
    this->isMod_ = this->youtubeTargetIsModerator_;
    this->avatarUrl_ = author.avatarUrl;
    this->helixAvatarUrl_ = author.avatarUrl;

    this->setWindowTitle(
        QStringLiteral("%1's YouTube usercard - #%2")
            .arg(this->userName_, youtubeChannel->getDisplayName()));
    this->ui_.nameLabel->setText(this->userName_);
    this->ui_.nameLabel->setProperty("copy-text", this->userName_);
    this->ui_.nameLabel->setProperty("paint-login", {});

    const bool showHandle = !this->platformHandle_.isEmpty() &&
                            this->platformHandle_.compare(
                                this->userName_, Qt::CaseInsensitive) != 0;
    this->ui_.localizedNameLabel->setText(
        showHandle ? u'@' + this->platformHandle_ : QString{});
    this->ui_.localizedNameLabel->setProperty(
        "copy-text", showHandle ? u'@' + this->platformHandle_ : QString{});
    this->ui_.localizedNameLabel->setVisible(showHandle);
    this->ui_.localizedNameCopyButton->setVisible(showHandle);
    this->ui_.userIDLabel->setText(TEXT_USER_ID % this->userId_);
    this->ui_.userIDLabel->setProperty("copy-text", this->userId_);

    this->ui_.nameHistoryButton->hide();
    if (this->ui_.pronounsLabel)
    {
        this->ui_.pronounsLabel->hide();
    }
    this->ui_.followerCountLabel->hide();
    this->ui_.createdDateLabel->hide();
    this->ui_.lastLiveLabel->hide();
    this->ui_.userColorRow->hide();
    this->ui_.statusLabel->hide();
    this->ui_.chatterCountLabel->hide();
    this->ui_.followageRow->hide();
    this->ui_.subageRow->hide();
    this->ui_.identityPaintRow->hide();
    this->ui_.notesPreview->hide();
    this->ui_.switchAvatars->hide();
    this->updateUserLogsContext();
    this->ui_.sevenTVUserLabel->hide();
    this->updateUserRolesContext();
    this->updateUserBadgesContext();
    this->ui_.usercardLabel->setText("YouTube");
    this->ui_.usercardLabel->setToolTip("Open YouTube channel");
    this->refreshUsercardActionPlacements();

    if (author.avatarUrl.isEmpty())
    {
        this->avatarPixmap_ =
            QPixmap(QStringLiteral(":/badges/platform-youtube-36.webp"));
    }
    if (getApp()->getStreamerMode()->isEnabled() &&
        getSettings()->streamerModeHideUsercardAvatars)
    {
        this->ui_.avatarButton->setPixmap(getResources().streamerMode);
    }
    else if (!author.avatarUrl.isEmpty())
    {
        this->loadAvatar(this->userId_, author.avatarUrl, false, false);
    }
    else
    {
        this->ui_.avatarButton->setPixmap(this->avatarPixmap_);
    }

    this->updateLatestMessages();

    const auto self = QPointer<UserInfoPopup>(this);
    this->twitchUserStateConnection_ =
        std::make_unique<pajlada::Signals::ScopedConnection>(
            youtubeChannel->userStateChanged.connect([self] {
                if (self)
                {
                    self->userStateChanged_.invoke();
                }
            }));
    this->youtubeModerationStateConnection_ =
        std::make_unique<pajlada::Signals::ScopedConnection>(
            youtubeChannel->moderationStateChanged.connect(
                [self, youtubeChannel] {
                    if (!self)
                    {
                        return;
                    }
                    self->ui_.timeoutWidget->setUnbanEnabled(
                        youtubeChannel->canUnbanUser(self->userId_));
                    self->userStateChanged_.invoke();
                }));

    this->ui_.timeoutWidget->setMinTimeout(1);
    this->ui_.timeoutWidget->setReasonPromptsEnabled(false);
    this->ui_.timeoutWidget->setUnbanEnabled(
        youtubeChannel->canUnbanUser(this->userId_));
    this->refreshLocalUserActions();
    this->userStateChanged_.invoke();
    this->applyPopupSize(this->sizeHint());
}

void UserInfoPopup::setTikTokData(const TikTokAuthor &author,
                                  const ChannelPtr &contextChannel,
                                  const ChannelPtr &openingChannel)
{
    this->showActivityPage(ActivityPage::Messages);
    this->isTikTok_ = true;
    this->isBilibili_ = false;
    this->isYouTube_ = false;
    this->isKick_ = false;
    this->youtubeTargetIsOwner_ = false;
    this->youtubeTargetIsModerator_ = false;
    this->identityUserColor_ = {};
    this->messageUserColor_ = {};
    this->apiUserColor_ = {};
    this->apiUserColorLookupFinished_ = true;
    this->twitchUserLookupFinished_ = true;
    this->followStatusKnown_ = false;
    this->following_ = false;
    this->followStatusRequestInFlight_ = false;
    this->followMutationInFlight_ = false;
    this->canChangeTargetBlock_ = false;
    this->targetBlocked_ = false;
    this->ui_.followButton->hide();

    this->underlyingChannel_ =
        contextChannel && contextChannel->getType() == Channel::Type::TikTok
            ? contextChannel
            : std::make_shared<Channel>(QString{}, Channel::Type::TikTok);
    this->channel_ = openingChannel ? openingChannel : this->underlyingChannel_;
    this->userId_ = author.id;
    this->resetTargetState();
    this->platformHandle_ =
        normalizeTikTokHandle(author.handle).value_or(QString{});
    this->userName_ = author.displayName;
    if (this->userName_.isEmpty())
    {
        this->userName_ = this->platformHandle_;
    }
    if (this->userName_.isEmpty())
    {
        this->userName_ = u"TikTok user"_s;
    }
    this->isBroadcaster_ = author.broadcaster;
    this->isMod_ = author.moderator;

    this->setWindowTitle(u"%1's TikTok usercard"_s.arg(this->userName_));
    this->ui_.nameLabel->setText(this->userName_);
    this->ui_.nameLabel->setProperty("copy-text", this->userName_);
    this->ui_.nameLabel->setProperty("paint-login", {});
    const bool showHandle = !this->platformHandle_.isEmpty();
    const auto handleText =
        showHandle ? u'@' + this->platformHandle_ : QString{};
    this->ui_.localizedNameLabel->setText(handleText);
    this->ui_.localizedNameLabel->setProperty("copy-text", handleText);
    this->ui_.localizedNameLabel->setVisible(showHandle);
    this->ui_.localizedNameCopyButton->setVisible(showHandle);
    this->ui_.handleRow->setVisible(showHandle);
    this->ui_.userIDLabel->setText(
        this->userId_.isEmpty() ? QString{} : TEXT_USER_ID % this->userId_);
    this->ui_.userIDLabel->setProperty("copy-text", this->userId_);
    this->ui_.nameHistoryButton->hide();
    this->ui_.bioLabel->setText(author.bio);
    this->ui_.bioLabel->setVisible(!author.bio.isEmpty());

    QStringList roles;
    if (author.broadcaster)
    {
        roles << u"Host"_s;
    }
    if (author.moderator)
    {
        roles << u"Moderator"_s;
    }
    if (author.subscriber)
    {
        roles << u"Subscriber"_s;
    }
    if (author.verified)
    {
        roles << u"Verified"_s;
    }
    this->platformRoles_ = roles.join(u" · "_s);
    this->resetUsercardInfoRows();
    MessageBuilder identity;
    appendTikTokBadges(identity, author);
    this->identityMessageFallback_ = identity.release();
    this->ui_.identityPaintRow->hide();
    this->ui_.switchAvatars->hide();
    this->ui_.sevenTVUserLabel->hide();
    this->ui_.usercardLabel->setText("TikTok");
    this->ui_.usercardLabel->setToolTip("Open TikTok profile");
    this->updateUserLogsContext();
    this->updateUserRolesContext();
    this->updateUserBadgesContext();
    this->ui_.timeoutWidget->hide();

    auto avatarUrl = author.avatarUrl;
    if (avatarUrl.isEmpty())
    {
        const auto account = getApp()->getAccounts()->tiktok.current();
        if (account && account->userID() == this->userId_)
        {
            avatarUrl = account->avatarUrl();
        }
    }
    if (isTikTokImageUrl(QUrl(avatarUrl)))
    {
        this->avatarUrl_ = this->helixAvatarUrl_ = avatarUrl;
    }
    else
    {
        this->avatarPixmap_ = QPixmap(128, 128);
        this->avatarPixmap_.fill(QColor(22, 24, 35));
        QPainter painter(&this->avatarPixmap_);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.drawPixmap(
            8, 8, QIcon(u":/badges/platform-tiktok.svg"_s).pixmap(112, 112));
    }
    this->refreshAvatarVisibility();
    this->updateLatestMessages();
    this->refreshLocalUserActions();
    this->userStateChanged_.invoke();
    this->applyPopupSize(this->sizeHint());
    this->loadTikTokProfile();
}

void UserInfoPopup::setBilibiliData(const QString &key,
                                    const ChannelPtr &contextChannel,
                                    const ChannelPtr &openingChannel)
{
    this->showActivityPage(ActivityPage::Messages);
    this->isBilibili_ = true;
    this->isTikTok_ = false;
    this->isYouTube_ = false;
    this->isKick_ = false;
    this->youtubeTargetIsOwner_ = false;
    this->youtubeTargetIsModerator_ = false;
    this->identityUserColor_ = {};
    this->messageUserColor_ = {};
    this->apiUserColor_ = {};
    this->apiUserColorLookupFinished_ = true;
    this->twitchUserLookupFinished_ = true;
    this->followStatusKnown_ = false;
    this->following_ = false;
    this->followStatusRequestInFlight_ = false;
    this->followMutationInFlight_ = false;
    this->canChangeTargetBlock_ = false;
    this->targetBlocked_ = false;
    this->ui_.followButton->hide();

    auto *bilibili = dynamic_cast<BilibiliChannel *>(contextChannel.get());
    this->underlyingChannel_ =
        bilibili
            ? contextChannel
            : std::make_shared<Channel>(QString{}, Channel::Type::Bilibili);
    this->channel_ = openingChannel ? openingChannel : this->underlyingChannel_;

    const bool hidden = key.startsWith(u"name:"_s);
    const auto info =
        bilibili ? bilibili->userInfo(key).value_or(BilibiliChannel::UserInfo{})
                 : BilibiliChannel::UserInfo{};
    this->userId_ = hidden ? QString{} : key;
    this->resetTargetState();
    this->platformHandle_.clear();
    this->userName_ =
        info.name.isEmpty() ? (hidden ? key.sliced(5) : key) : info.name;
    this->isBroadcaster_ = info.roles.contains(u"Streamer"_s);
    this->isMod_ = info.roles.contains(u"Room moderator"_s);

    this->setWindowTitle(u"%1's Bilibili usercard"_s.arg(this->userName_));
    this->ui_.nameLabel->setText(this->userName_);
    this->ui_.nameLabel->setProperty("copy-text", this->userName_);
    this->ui_.nameLabel->setProperty("paint-login", {});
    this->ui_.localizedNameLabel->setText({});
    this->ui_.localizedNameLabel->setVisible(false);
    this->ui_.localizedNameCopyButton->setVisible(false);
    this->ui_.handleRow->setVisible(false);
    this->ui_.userIDLabel->setText(
        hidden ? u"ID hidden by Bilibili (log in to see it)"_s
               : TEXT_USER_ID % this->userId_);
    this->ui_.userIDLabel->setProperty("copy-text", this->userId_);
    this->ui_.nameHistoryButton->hide();
    this->ui_.bioLabel->setText({});
    this->ui_.bioLabel->hide();

    this->platformRoles_ = info.roles;
    this->resetUsercardInfoRows();
    this->identityMessageFallback_.reset();
    this->ui_.identityPaintRow->hide();
    this->ui_.switchAvatars->hide();
    this->ui_.sevenTVUserLabel->hide();
    this->ui_.usercardLabel->setText("Bilibili");
    this->ui_.usercardLabel->setToolTip("Open Bilibili profile");
    this->updateUserLogsContext();
    this->updateUserRolesContext();
    this->updateUserBadgesContext();
    this->ui_.timeoutWidget->hide();

    auto face = info.face;
    if (face.startsWith(u"http://"_s))
    {
        face = u"https://"_s + face.sliced(7);
    }
    if (face.startsWith(u"https://"_s))
    {
        if (!face.contains(u'@'))
        {
            face += u"@240w_240h.png"_s;
        }
        this->avatarUrl_ = this->helixAvatarUrl_ = face;
    }
    else
    {
        this->avatarPixmap_ = QPixmap(128, 128);
        this->avatarPixmap_.fill(QColor(0, 161, 214));
        QPainter painter(&this->avatarPixmap_);
        painter.setRenderHint(QPainter::Antialiasing);
        painter.drawPixmap(
            16, 16,
            QPixmap(u":/badges/platform-bilibili-36.webp"_s)
                .scaled(96, 96, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }
    this->refreshAvatarVisibility();
    this->updateLatestMessages();
    this->refreshLocalUserActions();
    this->userStateChanged_.invoke();
    this->applyPopupSize(this->sizeHint());
    this->loadBilibiliProfile();
}

void UserInfoPopup::loadYouTubeAbout(const QString &channelID)
{
    if (channelID.isEmpty())
    {
        return;
    }
    // The channel's About section, from YouTube's own website API
    const QJsonObject payload{
        {"context",
         QJsonObject{
             {"client",
              QJsonObject{
                  {"clientName", "WEB"},
                  {"clientVersion", "2.20261201.01.00"},
                  {"hl", "en"},
                  {"gl", "US"},
              }},
         }},
        {"browseId", channelID},
        {"params", "EgVhYm91dPIGBAoCEgA="},
    };
    NetworkRequest(
        QUrl(QStringLiteral(
            "https://www.youtube.com/youtubei/v1/browse?prettyPrint=false")),
        NetworkRequestType::Post)
        .caller(this)
        .timeout(15000)
        .maximumResponseSize(16 * 1024 * 1024)
        .header("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                              "AppleWebKit/537.36 (KHTML, like Gecko) "
                              "Chrome/126.0.0.0 Safari/537.36")
        .header("Origin", "https://www.youtube.com")
        .json(payload)
        .onSuccess([self = QPointer(this),
                    channelID](const NetworkResult &result) {
            if (!self || !self->isYouTube_)
            {
                return;
            }
            const auto about = findJsonObject(QJsonValue(result.parseJson()),
                                              u"aboutChannelViewModel"_s);
            if (about.isEmpty())
            {
                return;
            }
            auto joined = youtubeText(about.value(u"joinedDateText"_s));
            joined.remove(u"Joined"_s);
            joined = joined.trimmed();
            const auto date =
                QLocale::c().toDate(joined, QStringLiteral("MMM d, yyyy"));
            if (date.isValid())
            {
                const QDateTime created(date, QTime(12, 0), QTimeZone::utc());
                self->ui_.createdDateLabel->setText(u"Joined: "_s +
                                                    createdWithAge(created));
                self->ui_.createdDateLabel->setVisible(true);
            }
            else if (!joined.isEmpty())
            {
                self->ui_.createdDateLabel->setText(u"Joined: "_s + joined);
                self->ui_.createdDateLabel->setVisible(true);
            }

            const auto subscribers =
                youtubeText(about.value(u"subscriberCountText"_s));
            if (!subscribers.isEmpty())
            {
                self->ui_.followerCountLabel->setText(subscribers);
                self->ui_.followerCountLabel->setVisible(true);
            }
            QStringList details;
            for (const auto *key : {"videoCountText", "viewCountText"})
            {
                const auto text =
                    youtubeText(about.value(QLatin1String(key))).trimmed();
                if (!text.isEmpty())
                {
                    details << text;
                }
            }
            const auto country = youtubeText(about.value(u"country"_s));
            if (!country.isEmpty())
            {
                details << country;
            }
            if (!details.isEmpty())
            {
                self->ui_.chatterCountLabel->setText(details.join(u" · "_s));
                self->ui_.chatterCountLabel->setVisible(true);
            }
            self->applyPopupSize(self->sizeHint());
        })
        .execute();
}

void UserInfoPopup::loadTikTokProfile()
{
    if (!this->isTikTok_ || this->platformHandle_.isEmpty())
    {
        return;
    }
    auto handle = this->platformHandle_;
    if (handle.startsWith(u'@'))
    {
        handle = handle.mid(1);
    }
    NetworkRequest(QUrl(u"https://www.tiktok.com/@"_s + handle))
        .caller(this)
        .timeout(15000)
        .maximumResponseSize(8 * 1024 * 1024)
        .header("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                              "AppleWebKit/537.36 (KHTML, like Gecko) "
                              "Chrome/126.0.0.0 Safari/537.36")
        .header("Accept-Language", "en-US,en;q=0.9")
        .onSuccess([self = QPointer(this),
                    handle](const NetworkResult &result) {
            if (!self || !self->isTikTok_)
            {
                return;
            }
            // The profile page carries its data as JSON in a script tag
            const auto &html = result.getData();
            const QByteArray marker = "__UNIVERSAL_DATA_FOR_REHYDRATION__";
            auto at = html.indexOf(marker);
            if (at < 0)
            {
                return;
            }
            at = html.indexOf('>', at);
            const auto end = html.indexOf("</script>", at);
            if (at < 0 || end < 0)
            {
                return;
            }
            const auto root =
                QJsonDocument::fromJson(html.mid(at + 1, end - at - 1))
                    .object();
            const auto info = root.value(u"__DEFAULT_SCOPE__"_s)
                                  .toObject()
                                  .value(u"webapp.user-detail"_s)
                                  .toObject()
                                  .value(u"userInfo"_s)
                                  .toObject();
            if (info.isEmpty())
            {
                return;
            }
            const auto user = info.value(u"user"_s).toObject();
            auto stats = info.value(u"stats"_s).toObject();
            auto number = [&stats, &info](const QString &key) -> qint64 {
                auto value = stats.value(key);
                if (value.isUndefined())
                {
                    value = info.value(u"statsV2"_s).toObject().value(key);
                }
                return value.isString() ? value.toString().toLongLong()
                                        : value.toVariant().toLongLong();
            };

            self->ui_.followerCountLabel->setText(TEXT_FOLLOWERS.arg(
                localizeNumbers(number(u"followerCount"_s))));
            self->ui_.followerCountLabel->setVisible(true);

            QStringList details;
            details << u"Following %1"_s.arg(
                localizeNumbers(number(u"followingCount"_s)));
            details << u"%1 likes"_s.arg(
                localizeNumbers(number(u"heartCount"_s)));
            details << u"%1 videos"_s.arg(
                localizeNumbers(number(u"videoCount"_s)));
            const auto region = user.value(u"region"_s).toString();
            if (!region.isEmpty())
            {
                details << region;
            }
            self->ui_.chatterCountLabel->setText(details.join(u" · "_s));
            self->ui_.chatterCountLabel->setVisible(true);

            const auto createTime =
                user.value(u"createTime"_s).toVariant().toLongLong();
            if (createTime > 0)
            {
                self->ui_.createdDateLabel->setText(TEXT_CREATED.arg(
                    createdWithAge(QDateTime::fromSecsSinceEpoch(createTime))));
                self->ui_.createdDateLabel->setVisible(true);
            }

            const auto bio = user.value(u"signature"_s).toString().trimmed();
            if (!bio.isEmpty() && self->ui_.bioLabel->getText().isEmpty())
            {
                self->ui_.bioLabel->setText(bio);
                self->ui_.bioLabel->setVisible(true);
            }
            self->applyPopupSize(self->sizeHint());
        })
        .execute();
}

void UserInfoPopup::loadBilibiliProfile()
{
    if (!this->isBilibili_ || this->userId_.isEmpty())
    {
        return;
    }
    const auto userID = this->userId_;
    NetworkRequest(
        QUrl(
            u"https://api.bilibili.com/x/web-interface/card?photo=true&mid="_s +
            userID))
        .manualCookies()
        .caller(this)
        .timeout(15000)
        .header("User-Agent", "Mozilla/5.0 (Windows NT 10.0; Win64; x64) "
                              "AppleWebKit/537.36 (KHTML, like Gecko) "
                              "Chrome/147.0.0.0 Safari/537.36")
        .header("Referer", "https://space.bilibili.com/")
        .onSuccess([self = QPointer(this),
                    userID](const NetworkResult &result) {
            if (!self || !self->isBilibili_ || self->userId_ != userID)
            {
                return;
            }
            const auto data = result.parseJson()["data"_L1].toObject();
            const auto card = data["card"_L1].toObject();
            if (card.isEmpty())
            {
                return;
            }
            const auto name = card["name"_L1].toString();
            if (!name.isEmpty() && name != self->userName_)
            {
                self->userName_ = name;
                self->ui_.nameLabel->setText(name);
                self->ui_.nameLabel->setProperty("copy-text", name);
                self->setWindowTitle(u"%1's Bilibili usercard"_s.arg(name));
            }
            const auto sign = card["sign"_L1].toString().trimmed();
            self->ui_.bioLabel->setText(sign);
            self->ui_.bioLabel->setVisible(!sign.isEmpty());

            // Level, verification and roles in this room
            QStringList status;
            const auto level =
                card["level_info"_L1]["current_level"_L1].toInt(-1);
            if (level >= 0)
            {
                status << u"Level %1"_s.arg(level);
            }
            const auto title = card["Official"_L1]["title"_L1].toString();
            if (!title.isEmpty())
            {
                status << title;
            }
            if (!self->platformRoles_.isEmpty())
            {
                status << self->platformRoles_;
            }
            self->ui_.statusLabel->setText(status.join(u" · "_s));
            self->ui_.statusLabel->setVisible(!status.isEmpty());

            const auto followers = data["follower"_L1].toVariant().toLongLong();
            self->ui_.followerCountLabel->setText(
                TEXT_FOLLOWERS.arg(localizeNumbers(followers)));
            self->ui_.followerCountLabel->setVisible(
                getSettings()->showUsercardFollowerCount);

            // Chillerino: more about the account
            {
                QStringList details;
                const auto following =
                    card["attention"_L1].toVariant().toLongLong();
                if (following > 0)
                {
                    details
                        << u"Following %1"_s.arg(localizeNumbers(following));
                }
                const auto videos =
                    data["archive_count"_L1].toVariant().toLongLong();
                if (videos > 0)
                {
                    details << u"%1 videos"_s.arg(localizeNumbers(videos));
                }
                const auto likes = data["like_num"_L1].toVariant().toLongLong();
                if (likes > 0)
                {
                    details << u"%1 likes"_s.arg(localizeNumbers(likes));
                }
                const auto sex = card["sex"_L1].toString();
                if (sex == u"\u7537"_s || sex == u"\u5973"_s)
                {
                    details << (sex == u"\u7537"_s ? u"Male"_s : u"Female"_s);
                }
                self->ui_.chatterCountLabel->setText(details.join(u" · "_s));
                self->ui_.chatterCountLabel->setVisible(!details.isEmpty());
            }

            auto face = card["face"_L1].toString();
            if (face.startsWith(u"http://"_s))
            {
                face = u"https://"_s + face.sliced(7);
            }
            if (face.startsWith(u"https://"_s) && !face.contains(u'@'))
            {
                face += u"@240w_240h.png"_s;
            }
            if (face.startsWith(u"https://"_s) && face != self->helixAvatarUrl_)
            {
                self->avatarPixmap_ = {};
                self->avatarUrl_ = self->helixAvatarUrl_ = face;
                self->refreshAvatarVisibility();
            }

            // The profile banner, at a size usercards can show
            auto banner = data["space"_L1]["l_img"_L1].toString();
            if (banner.startsWith(u"http://"_s))
            {
                banner = u"https://"_s + banner.sliced(7);
            }
            if (banner.startsWith(u"https://"_s))
            {
                if (!banner.contains(u'@'))
                {
                    banner += u"@1280w.png"_s;
                }
                self->loadIvrBanner(banner);
            }
            self->applyPopupSize(self->sizeHint());
        })
        .execute();
}

}  // namespace chatterino
