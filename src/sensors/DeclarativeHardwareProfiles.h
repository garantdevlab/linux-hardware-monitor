#pragma once

#include "sensors/HardwareProfileCatalog.h"
#include "sensors/HardwareProfileRegistry.h"

namespace lhm::telemetry {
struct CatalogProfileAssessment {
    const ProfileCatalogEntry* profile;
    QList<std::pair<QString, IdentityMatch>> required;
    QList<std::pair<QString, IdentityMatch>> optional;
    [[nodiscard]] bool matches() const;
};

struct CatalogProfileResolution {
    const ProfileCatalogEntry* assembly = nullptr;
    QList<const ProfileCatalogEntry*> components;
    QList<CatalogProfileAssessment> assessments;
    QStringList conflictingAssemblies;
};

[[nodiscard]] const ProfileCatalog& applicationProfileCatalog();
// Register on the application thread before starting workers. The provider owns
// its catalog and must keep it alive while consumers use it. A null provider or
// null return value selects the installed catalog; trust is never promoted here.
using ProfileCatalogProvider = const ProfileCatalog* (*)();
void setApplicationProfileCatalogProvider(ProfileCatalogProvider provider);
[[nodiscard]] bool certifiedCatalogSensor(QStringView profileId, QStringView transport, QStringView sensor);
[[nodiscard]] CatalogProfileResolution resolveCatalogProfiles(const ProfileCatalog& catalog,
    const HardwareIdentity& identity, const QJsonObject& supplementary);
}
