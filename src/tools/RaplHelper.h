#pragma once

#include "sensors/RaplDiscovery.h"
#include "sensors/RaplIpc.h"
#include "sensors/RaplPerf.h"

#include <sys/types.h>

namespace lhm::rapl::helper {

enum class CollectionScope { PackageOnly, PackageAndCores };

class Collector {
public:
    Collector(QString sysRoot, QString procRoot, Perf::Reader reader = {},
              CollectionScope scope = CollectionScope::PackageAndCores,
              ResumeTracker::BootOffsetReader bootOffset = {});
    ipc::Batch collect();
    ipc::Batch reply(ipc::Status status);

private:
    struct Catalog {
        Topology topology;
        QList<PerfEvent> events;
        bool metadataDenied = false;

        friend bool operator==(const Catalog&, const Catalog&) = default;
    };

    [[nodiscard]] Catalog discover() const;
    void replaceCatalog(Catalog catalog);
    void rotateSession();

    QString m_sysRoot;
    QString m_procRoot;
    Perf m_perf;
    CollectionScope m_scope;
    Catalog m_catalog;
    ResumeTracker m_resume;
    QMap<Domain, Counter> m_previous;
    QUuid m_session = QUuid::createUuid();
    quint64 m_sequence = 0;
};

bool validActivation(int fd, QByteArrayView expectedPath, QByteArrayView listenPid, QByteArrayView listenFds);

// The caller owns the listening descriptor and supplies the shutdown predicate.
bool serve(int listener, uid_t allowedUid, Collector& collector, const std::function<bool()>& stopping,
           const std::function<QByteArray()>& umcSnapshot = {});

}
