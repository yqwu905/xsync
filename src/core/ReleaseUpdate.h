#pragma once

#include <QByteArray>
#include <QString>
#include <QUrl>
#include <QVersionNumber>
#include <optional>

class QJsonObject;

namespace xsync {

struct UpdateAsset {
    QUrl url;
    qint64 size = 0;
    QByteArray sha256;
};

struct StableRelease {
    QVersionNumber version;
    QString tag;
    QString notes;
    UpdateAsset installer;
    UpdateAsset portable;
};

std::optional<StableRelease> parseStableRelease(const QJsonObject& metadata);

}  // namespace xsync
