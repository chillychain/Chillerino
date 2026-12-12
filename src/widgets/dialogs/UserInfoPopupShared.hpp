#pragma once

#include <QDateTime>
#include <QString>
#include <QStringView>

/// Chillerino: usercard text and helpers shared by UserInfoPopup.cpp and
/// UserInfoPopupPlatforms.cpp
namespace chatterino::usercard {

inline constexpr QStringView TEXT_FOLLOWERS = u"Followers: %1";
inline constexpr QStringView TEXT_CREATED = u"Created: %1";
inline constexpr QStringView TEXT_TITLE = u"%1's Usercard - #%2";
inline constexpr QStringView TEXT_USER_ID = u"ID: ";
inline constexpr QStringView TEXT_UNAVAILABLE = u"(not available)";

/// "3 years, 2 months ago", "5 days ago", "today"
QString accountAge(const QDateTime &created);
/// "2024-03-01 (2 years ago)"
QString createdWithAge(const QDateTime &created);
/// "2y 3m", or empty under a year
QString formatUsercardYearsMonths(int totalMonths);

}  // namespace chatterino::usercard
