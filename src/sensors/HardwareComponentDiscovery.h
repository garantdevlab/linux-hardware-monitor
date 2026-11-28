#pragma once

#include "core/SensorTypes.h"

#include <QMap>

namespace lhm {
namespace sysfsInput { struct Input; }

struct ProcessorInfo {
    QString model;
    std::optional<int> package;
    std::optional<int> core;
    QString vendor;
    std::optional<int> family;
    std::optional<int> modelId;
    std::optional<int> stepping;
    QStringList flags;
};

inline constexpr qsizetype processorInfoLimit = 16 * 1024 * 1024;
[[nodiscard]] std::optional<QList<int>> cpuList(const sysfsInput::Input& file);
[[nodiscard]] QMap<int, ProcessorInfo> parseProcessorInfo(const sysfsInput::Input& file, bool includeIdentity);
[[nodiscard]] QMap<int, ProcessorInfo> readProcessorInfo(const QString& procRoot);
[[nodiscard]] std::optional<int> commonPackage(const QList<int>& cpus,
                                               const QMap<int, LogicalCpuTopology>& topology);
[[nodiscard]] QMap<int, SensorComponent> processorPackages(const QString& sysRoot,
    const QMap<int, ProcessorInfo>& info, const QMap<int, LogicalCpuTopology>& topology,
    const QString& groupSource = {});

struct ProcessorComponentBinding {
    int package;
    SensorComponent component;
};
// The caller must first confirm this PCI function is the integrated GPU of the
// supported processor family. PCI affinity alone cannot prove package ownership.
[[nodiscard]] std::optional<ProcessorComponentBinding> integratedGpuProcessor(
    const QString& sysRoot, const QString& procRoot, const QString& pciPath);
[[nodiscard]] SensorComponent systemMemoryComponent(const QString& moduleSummary = {});
[[nodiscard]] SensorComponent renoirGraphicsComponent(QStringView pciAddress);

[[nodiscard]] QString hwmonDevicePath(const QString& canonicalHwmon);
[[nodiscard]] QString stableHwmonTopology(QString device, const QString& prefix);
[[nodiscard]] bool isPciDevice(const QString& device);
[[nodiscard]] bool isRtl8125(const QString& device);
// The caller supplies a canonical PCI function from the provided sysfs root.
[[nodiscard]] std::optional<SensorComponent> networkAdapterComponent(const QString& sysRoot, const QString& pci);
// The board candidate applies only to individually verified ASUS WMI channels.
[[nodiscard]] std::optional<SensorComponent> asusG713icBoard(const QString& topology);
[[nodiscard]] std::optional<SensorComponent> asusB350fBoard(const QString& sysRoot, const QString& device,
                                                          const QString& topology, QStringView chip);
[[nodiscard]] QStringView asusB350fCandidateAssignment(QStringView attribute);
[[nodiscard]] QString processorComponentKey(const QString& topology);
[[nodiscard]] QString normalizedProcessorModel(QString name);
enum class StorageInterface { Unknown, Sata, Nvme };
[[nodiscard]] LocalizedText storageComponentTitle(const QString& blockPath, const QString& model,
                                                  StorageInterface interface);

// Called during discovery with the canonical device path and the backend's
// normalized topology. Reads identifying metadata, never sensor measurements.
[[nodiscard]] SensorComponent identifyHardwareComponent(const QString& device, const QString& topology,
                                                        const QString& prefix, const QString& chipName);
}
