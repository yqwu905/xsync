#include "core/ReleaseUpdate.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QRegularExpression>

namespace xsync {

std::optional<StableRelease> parseStableRelease(const QJsonObject& metadata) {
    if (metadata.value("draft").toBool(true) || metadata.value("prerelease").toBool(true)) return {};

    static const QRegularExpression tagPattern(QStringLiteral(R"(^v[0-9]+\.[0-9]+\.[0-9]+$)"));
    static const QRegularExpression digestPattern(QStringLiteral(R"(^sha256:[0-9a-fA-F]{64}$)"));
    StableRelease release;
    release.tag = metadata.value("tag_name").toString();
    if (!tagPattern.match(release.tag).hasMatch()) return {};
    const auto number = release.tag.mid(1);
    qsizetype versionLength = 0;
    release.version = QVersionNumber::fromString(number, &versionLength);
    if (versionLength != number.size()) return {};
    release.notes = metadata.value("body").toString();

    for (const auto& value : metadata.value("assets").toArray()) {
        const auto asset = value.toObject();
        const auto name = asset.value("name").toString();
        UpdateAsset* destination = nullptr;
        if (name == QLatin1String("xsync-windows-x64-setup.exe")) destination = &release.installer;
        else if (name == QLatin1String("xsync-windows-x64-portable.zip")) destination = &release.portable;
        if (!destination || asset.value("state") != QLatin1String("uploaded")) continue;

        const auto url = QStringLiteral("https://github.com/yqwu905/xsync/releases/download/%1/%2")
                             .arg(release.tag, name);
        const auto size = asset.value("size").toInteger();
        if (asset.value("browser_download_url") != url || size <= 0 || size > 256 * 1024 * 1024) continue;

        destination->url = QUrl(url);
        destination->size = size;
        const auto digest = asset.value("digest").toString();
        if (digestPattern.match(digest).hasMatch())
            destination->sha256 = QByteArray::fromHex(digest.mid(7).toLatin1());
    }
    return release;
}

}  // namespace xsync
