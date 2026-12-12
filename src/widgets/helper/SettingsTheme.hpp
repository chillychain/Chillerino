#pragma once

#include <QColor>
#include <QString>

namespace chatterino {

struct SettingsTheme {
    QColor background;
    QColor surface;
    QColor raisedSurface;
    QColor text;
    QColor mutedText;
    QColor accent;
    QColor selectionSurface;
    QString interfaceFontFamily;
    int interfaceFontSize;
};

inline const SettingsTheme &settingsTheme()
{
    static const SettingsTheme value{
        .background = QColor(QStringLiteral("#0a1219")),
        .surface = QColor(QStringLiteral("#132029")),
        .raisedSurface = QColor(QStringLiteral("#1b2c38")),
        .text = QColor(QStringLiteral("#e4f1f9")),
        .mutedText = QColor(QStringLiteral("#8fa8b9")),
        .accent = QColor(QStringLiteral("#56aae0")),
        .selectionSurface = QColor(QStringLiteral("#15304a")),
        .interfaceFontFamily = QStringLiteral("Gabarito"),
        .interfaceFontSize = 10,
    };
    return value;
}

}  // namespace chatterino
