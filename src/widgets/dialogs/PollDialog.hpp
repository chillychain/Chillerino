#pragma once

#include "providers/twitch/TwitchChannel.hpp"
#include "widgets/DraggablePopup.hpp"

#include <pajlada/signals/scoped-connection.hpp>
#include <QDateTime>
#include <QHash>
#include <QPointer>

#include <memory>
#include <optional>
#include <vector>

class QCheckBox;
class QComboBox;
class QEvent;
class QLabel;
class QLineEdit;
class QPushButton;
class QScrollArea;
class QShowEvent;
class QTimer;
class QVBoxLayout;

namespace chatterino {

class Button;
class SvgButton;

class PollDialog : public DraggablePopup
{
public:
    enum class OpenMode {
        CreateOrActivePoll,
        ShowPollResults,
    };

    PollDialog(TwitchChannel *channel, QWidget *parent = nullptr);

    static void showDialog(
        TwitchChannel *channel, QWidget *parent,
        const std::optional<TwitchChannel::PollEvent> &poll = std::nullopt,
        OpenMode mode = OpenMode::CreateOrActivePoll);

    void setPoll(const std::optional<TwitchChannel::PollEvent> &poll);

protected:
    void themeChangedEvent() override;
    void prepareForEmbedding() override;
    void scaleChangedEvent(float scale) override;
    void showEvent(QShowEvent *event) override;
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void updateUi();
    /// Chillerino: new vote counts for the poll already shown; updates the
    /// numbers and bars without rebuilding the window (which flickered).
    /// False if the window needs a full rebuild instead.
    bool updateVotesInPlace(const TwitchChannel::PollEvent &previous,
                            const TwitchChannel::PollEvent &poll);
    void refreshStyle();
    void refreshHeader();
    void buildCreateUi();
    void buildVoteUi();
    void ensureDraft();
    void createPoll();
    void castVote(bool extraVote);
    int currentUserTotalVotes() const;
    void applySizeConstraints();
    void fitCreateOptionsList();
    void fitVoteOptionsList();
    int remainingPollSeconds() const;
    void updateCountdownLabel();
    void updateCountdownTimer();
    bool isBroadcasterView() const;
    /// Chillerino: End / Delete / New poll buttons for mods and broadcasters
    void buildManageBar(const TwitchChannel::PollEvent &poll, bool votingOpen);
    void endPoll(bool deletePoll);

    std::shared_ptr<TwitchChannel> channel_;
    std::optional<TwitchChannel::PollEvent> currentPoll_;
    QDateTime pollSnapshotAt_;

    QVBoxLayout *mainLayout_{};
    QWidget *headerWidget_{};
    QLabel *headerTitleLabel_{};
    QLabel *headerSubtitleLabel_{};
    Button *pinButton_{};
    QPushButton *modToggleButton_{};
    /// Mods switch between managing the poll and voting in it
    bool modVoteView_ = false;
    SvgButton *closeButton_{};
    QScrollArea *scrollArea_{};
    QWidget *activeWidget_{};
    QWidget *bottomWidget_{};
    QScrollArea *outcomesScrollArea_{};
    QWidget *createOutcomesPanel_{};
    QWidget *voteQuestionCard_{};
    QWidget *voteOutcomesPanel_{};
    QLabel *countdownLabel_{};
    QTimer *countdownTimer_{};
    qint64 lastChannelPointBalance_ = -1;

    QString draftTitle_;
    QStringList draftChoices_;
    int draftDurationSeconds_ = 120;
    bool draftEnableAdditionalVotes_ = false;
    int draftPointsPerVote_ = 10;
    QString selectedChoiceId_;
    int outcomesScrollValue_ = 0;
    QHash<QString, double> pollChoiceFillProgress_;
    bool suppressSelectedChoiceOutline_ = false;
    bool actionInFlight_ = false;
    bool pollExpiryRefreshQueued_ = false;
    bool showInactivePollResults_ = false;
    int updateGuard_ = 0;
    int mainScrollValue_ = 0;
    std::vector<pajlada::Signals::ScopedConnection> managedConnections_;

    static std::vector<QPointer<PollDialog>> activeDialogs_;
};

}  // namespace chatterino
