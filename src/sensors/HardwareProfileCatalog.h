#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>

namespace lhm::telemetry {
enum class CatalogTrust { SystemInstalled, ValidationOnly };
inline constexpr QStringView interfaceResearchProfileType = u"interface_research";

struct ProfileCatalogEntry {
    QString relativePath;
    QJsonObject data;
    QJsonObject effectiveRequired = {};
};

struct ProfileCatalogIssue {
    QString relativePath;
    QString message;
};

struct ProfileCatalog {
    CatalogTrust trust = CatalogTrust::ValidationOnly;
    bool available = false;
    qsizetype found = 0;
    QList<ProfileCatalogEntry> accepted;
    QList<ProfileCatalogIssue> issues;
    QList<ProfileCatalogIssue> conflicts;
};

[[nodiscard]] ProfileCatalog loadProfileCatalog(const QString& root, CatalogTrust trust);
[[nodiscard]] ProfileCatalog validateProfileFile(const QString& path);
}
