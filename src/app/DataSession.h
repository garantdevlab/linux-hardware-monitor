#pragma once

#include <QString>

namespace lhm {
class SensorTreeModel;

// Optional integration for a detached model session. The provider owns the data
// and presentation; an ordinary monitoring session never uses these callbacks.
// Register or replace the callbacks on the application's owning thread before
// constructing a detached window. Callback code must outlive its windows.
struct DataSessionHooks {
    void (*initialize)(SensorTreeModel&, int) = nullptr;
    QString (*title)(const QString&) = nullptr;
    QString (*summary)(int) = nullptr;
    QString (*details)() = nullptr;
};

[[nodiscard]] const DataSessionHooks& dataSessionHooks();
void setDataSessionHooks(DataSessionHooks hooks);
}
