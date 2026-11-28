#pragma once

#include "core/LocalizedText.h"

#include <QString>

namespace lhm {
class XdgAutostart final {
public:
    struct Result {
        bool enabled = false;
        LocalizedText error;
    };

    explicit XdgAutostart(QString executable);
    [[nodiscard]] Result status() const;
    [[nodiscard]] Result setEnabled(bool enabled, bool minimized) const;

private:
    [[nodiscard]] Result failed(const LocalizedText& reason) const;

    QString m_executable;
    QString m_entryPath;
};
}
