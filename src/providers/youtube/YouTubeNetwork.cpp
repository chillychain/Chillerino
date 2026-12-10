#include "providers/youtube/YouTubeNetwork.hpp"

#include <QCoreApplication>
#include <QNetworkAccessManager>
#include <QNetworkCookieJar>
#include <QPointer>

#include <chrono>

namespace chatterino::youtube {

namespace {

QPointer<QNetworkAccessManager> &pageNetworkPointer()
{
    static QPointer<QNetworkAccessManager> network;
    return network;
}

}  // namespace

QNetworkAccessManager *pageNetwork()
{
    auto &network = pageNetworkPointer();
    if (!network)
    {
        network = new QNetworkAccessManager(QCoreApplication::instance());
    }
    return network;
}

void resetNetwork(QNetworkAccessManager &network)
{
    using Clock = std::chrono::steady_clock;
    // Several things can fail at once; one reset is enough
    static Clock::time_point lastReset{};
    static QNetworkAccessManager *lastNetwork = nullptr;
    const auto now = Clock::now();
    if (lastNetwork == &network && now - lastReset < std::chrono::seconds(5))
    {
        return;
    }
    lastReset = now;
    lastNetwork = &network;

    network.clearConnectionCache();
    // The manager takes ownership and deletes the old jar
    network.setCookieJar(new QNetworkCookieJar(&network));
}

void resetPageNetwork()
{
    resetNetwork(*pageNetwork());
}

}  // namespace chatterino::youtube
