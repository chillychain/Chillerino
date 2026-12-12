#pragma once

#include <QDialog>
#include <QWidget>

#include <memory>
#include <vector>

class QLineEdit;
class QLabel;

namespace chatterino {

class Channel;
class YouTubeChannel;

/// Chillerino: start and end YouTube polls. YouTube only lets the channel
/// owner do this, and a poll has 2 to 4 options
class YouTubePollPanel : public QWidget
{
public:
    YouTubePollPanel(std::weak_ptr<Channel> channel, QWidget *parent = nullptr);

private:
    std::shared_ptr<YouTubeChannel> channel() const;
    void start();
    void updateStartButton();

    std::weak_ptr<Channel> channel_;
    QLineEdit *question_{};
    std::vector<QLineEdit *> options_;
    QWidget *startButton_{};
    QLabel *status_{};
};

class YouTubePollDialog : public QDialog
{
public:
    static void showDialog(YouTubeChannel *channel, QWidget *parent);

private:
    YouTubePollDialog(std::weak_ptr<Channel> channel, QWidget *parent);
};

}  // namespace chatterino
