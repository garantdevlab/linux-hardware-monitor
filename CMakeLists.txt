cmake_minimum_required(VERSION 3.21)
# Full release version shared by the executable and Debian package.
set(lhm_release_version "0.2.0-1")
string(REGEX REPLACE "-[0-9]+$" "" lhm_upstream_version "${lhm_release_version}")
project(LinuxHardwareMonitor VERSION "${lhm_upstream_version}" LANGUAGES CXX)

file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/generated/BuildVersion.h"
    CONTENT "#pragma once
#define LHM_BUILD_VERSION \"@lhm_release_version@\"
" @ONLY)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)

if(NOT CMAKE_CONFIGURATION_TYPES AND NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()
set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)

find_package(Qt6 REQUIRED COMPONENTS Concurrent Core DBus Svg Widgets LinguistTools)
find_package(Threads REQUIRED)
find_path(LIBSENSORS_INCLUDE_DIR NAMES sensors/sensors.h REQUIRED)
find_library(LIBSENSORS_LIBRARY NAMES sensors REQUIRED)

function(lhm_enable_warnings target)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion)
    endif()
endfunction()

add_executable(lhm-fch-read packaging/rsmu/read-fch.cpp)
target_compile_definitions(lhm-fch-read PRIVATE _FILE_OFFSET_BITS=64)
lhm_enable_warnings(lhm-fch-read)

add_library(lhm_smu_pm_table STATIC src/sensors/SmuPmTable.cpp src/sensors/SmuPmTable.h
    src/sensors/RenoirPmTable.cpp src/sensors/RenoirPmTable.h
    src/sensors/PmFormatCatalog.cpp src/sensors/PmFormatCatalog.h)
target_include_directories(lhm_smu_pm_table PUBLIC src)
target_link_libraries(lhm_smu_pm_table PUBLIC Qt6::Core)
lhm_enable_warnings(lhm_smu_pm_table)
qt_add_resources(lhm_smu_pm_table lhm_pm_formats
    PREFIX "/pm-formats"
    BASE "hardware-profiles/pm-formats"
    FILES hardware-profiles/pm-formats/amd-vermeer-00380805.json
          hardware-profiles/pm-formats/amd-renoir-00370005.json)

add_library(lhm_rapl_io OBJECT
    src/sensors/RaplTypes.h
    src/sensors/RaplDiscovery.cpp src/sensors/RaplDiscovery.h
    src/sensors/RaplPerf.cpp src/sensors/RaplPerf.h
    src/sensors/RaplIpc.cpp src/sensors/RaplIpc.h
    src/sensors/RaplIpcClient.cpp src/sensors/RaplIpcClient.h
    src/sensors/UmcTimingSnapshot.cpp src/sensors/UmcTimingSnapshot.h
    src/sensors/HardwareComponentDiscovery.cpp src/sensors/HardwareComponentDiscovery.h
)
target_include_directories(lhm_rapl_io PUBLIC src)
target_link_libraries(lhm_rapl_io PUBLIC Qt6::Core)
lhm_enable_warnings(lhm_rapl_io)

add_library(lhm_ata_protocol STATIC src/sensors/AtaSmartProtocol.cpp src/sensors/AtaSmartProtocol.h)
set_target_properties(lhm_ata_protocol PROPERTIES AUTOMOC OFF)
target_include_directories(lhm_ata_protocol PUBLIC src)
lhm_enable_warnings(lhm_ata_protocol)

add_library(lhm_app STATIC
    src/app/Application.cpp src/app/Application.h
    src/app/StartupPresentation.cpp src/app/StartupPresentation.h
    src/app/DiagnosticAmdTelemetry.cpp src/app/DiagnosticAmdTelemetry.h
    src/app/DiagnosticCpuLoad.cpp src/app/DiagnosticCpuLoad.h
    src/app/DiagnosticCpuEnergy.cpp src/app/DiagnosticCpuEnergy.h
    src/app/DiagnosticLoadPhases.cpp src/app/DiagnosticLoadPhases.h src/app/DiagnosticLoadGpuProtocol.h
    src/app/DiagnosticRadeonEvidence.cpp
    src/app/DiagnosticRun.cpp src/app/DiagnosticRun.h
    src/app/DiagnosticPmTable.cpp src/app/DiagnosticPmTable.h
    src/app/DiagnosticRenoirQ0.cpp src/app/DiagnosticRenoirQ0.h
    src/app/RenoirReplayArchive.cpp src/app/RenoirReplayArchive.h
    src/app/RenoirReplayWindow.cpp src/app/RenoirReplayWindow.h
    src/app/DiagnosticPmDecoded.cpp src/app/DiagnosticPmDecoded.h
    src/sensors/AmdPmSensorProjection.cpp src/sensors/AmdPmSensorProjection.h
    src/sensors/RenoirPmReplaySource.cpp src/sensors/RenoirPmReplaySource.h
    src/app/DiagnosticReport.cpp src/app/DiagnosticReport.h
    src/app/DiagnosticSessionWriter.cpp src/app/DiagnosticSessionWriter.h
    src/app/DiagnosticOutput.cpp src/app/DiagnosticOutput.h
    src/app/DiagnosticCpuPlatform.cpp src/app/DiagnosticCpuPlatform.h
    src/app/DiagnosticTelemetry.cpp src/app/DiagnosticTelemetry.h
    src/app/DiagnosticIntelInterfaces.cpp src/app/DiagnosticIntelInterfaces.h
    src/app/DiagnosticInventory.cpp src/app/DiagnosticInventory.h
    src/app/TranslationManager.cpp src/app/TranslationManager.h
    src/app/DefaultMonitoring.cpp
    src/app/DefaultMonitoring.h
    src/app/SettingsStore.cpp src/app/SettingsStore.h
    src/app/SensorVerification.cpp src/app/SensorVerification.h
    src/app/SmuSamplingIntervalControl.cpp src/app/SmuSamplingIntervalControl.h
    src/app/XdgAutostart.cpp src/app/XdgAutostart.h
    src/app/DataSession.cpp src/app/DataSession.h
    src/core/SensorTypes.h src/core/SensorQualification.h src/core/GroupSummary.h src/core/SensorThresholds.h
    src/core/UserSensorThreshold.h src/sensors/HardwareProfileRegistry.h
    src/core/SensorStatistics.h
    src/core/SpeedometerScale.cpp src/core/SpeedometerScale.h
    src/core/CircularIndicatorData.cpp src/core/CircularIndicatorData.h
    src/core/FavoriteSensors.h
    src/core/AcceptedSensorReading.h
    src/core/FavoriteSampleHistory.cpp src/core/FavoriteSampleHistory.h
    src/core/LocalizedText.h
    src/core/ApplicationSettings.h
    src/core/WindowLayout.h
    src/sensors/ISensorSource.h
    src/sensors/LibSensorsSource.cpp src/sensors/LibSensorsSource.h
    src/sensors/NvidiaNvmlSource.cpp src/sensors/NvidiaNvmlSource.h
    src/sensors/StorageInventory.cpp src/sensors/StorageInventory.h
    src/sensors/StorageIoSource.cpp src/sensors/StorageIoSource.h
    src/sensors/NetworkIoSource.cpp src/sensors/NetworkIoSource.h
    src/sensors/StorageSmartSource.cpp src/sensors/StorageSmartSource.h
    src/sensors/AtaVolumeSource.cpp src/sensors/AtaVolumeSource.h
    src/sensors/AtaSmartPolling.cpp src/sensors/AtaSmartPolling.h
    src/sensors/AtaSmartClient.cpp src/sensors/AtaSmartClient.h
    src/sensors/SystemTelemetrySource.cpp src/sensors/SystemTelemetrySource.h
    src/sensors/CpuPlatformSnapshot.cpp src/sensors/CpuPlatformSnapshot.h
    src/sensors/CpuPlatformNative.cpp src/sensors/CpuPlatformNative.h
    src/sensors/TelemetryContracts.cpp src/sensors/TelemetryContracts.h
    src/sensors/TelemetryProfiles.cpp src/sensors/TelemetryProfiles.h
    src/sensors/AmdGpuMetrics.cpp src/sensors/AmdGpuMetrics.h
    src/sensors/RenoirGpuMetricsSource.cpp src/sensors/RenoirGpuMetricsSource.h
    src/sensors/RenoirQ0Snapshot.cpp src/sensors/RenoirQ0Snapshot.h
    src/sensors/HardwareProfileCatalog.cpp src/sensors/HardwareProfileCatalog.h
    src/sensors/DeclarativeHardwareProfiles.h
    src/sensors/RenoirPmVersion.cpp src/sensors/RenoirPmVersion.h
    src/sensors/MemoryModuleInventory.cpp src/sensors/MemoryModuleInventory.h
    src/sensors/CpuCppcTelemetry.cpp src/sensors/CpuCppcTelemetry.h
    src/sensors/CpuIdleTelemetry.cpp src/sensors/CpuIdleTelemetry.h
    src/sensors/CpuRdpruTelemetry.cpp src/sensors/CpuRdpruTelemetry.h
    src/sensors/CpuVidSource.cpp src/sensors/CpuVidSource.h
    src/sensors/PinnaclePowerSource.cpp src/sensors/PinnaclePowerSource.h
    src/sensors/RaplPowerSource.cpp src/sensors/RaplPowerSource.h
    src/sensors/SmuCoreTemperatureSource.cpp src/sensors/SmuCoreTemperatureSource.h
    src/sensors/SmuPmFrameReader.cpp src/sensors/SmuPmFrameReader.h
    src/sensors/SysfsInput.h
    src/sensors/SensorSourceManager.cpp src/sensors/SensorSourceManager.h
    src/models/SensorTreeModel.cpp src/models/SensorTreeModel.h
    src/models/SensorScale.cpp src/core/SensorScale.h
    src/models/HeatMapData.cpp src/models/HeatMapData.h
    src/models/GroupSummary.cpp
    src/models/SensorModelCoordinator.cpp src/models/SensorModelCoordinator.h
    src/models/SensorPanelModel.cpp src/models/SensorPanelModel.h
    src/ui/MainWindow.cpp src/ui/MainWindow.h
    src/ui/RaplSetupDialog.cpp src/ui/RaplSetupDialog.h
    src/ui/HeatMapWidget.cpp src/ui/HeatMapWidget.h
    src/ui/LoadPalette.cpp src/ui/LoadPalette.h
    src/ui/FavoriteCircularIndicator.cpp src/ui/FavoriteCircularIndicator.h
    src/ui/FavoriteIndicatorBar.cpp src/ui/FavoriteIndicatorBar.h
    src/ui/FavoritesPage.cpp src/ui/FavoritesPage.h
    src/ui/FavoritesMonitorPage.cpp src/ui/FavoritesMonitorPage.h
    src/ui/FavoriteChart.cpp src/ui/FavoriteChart.h
    src/ui/FavoriteSpeedometer.cpp src/ui/FavoriteSpeedometer.h
    src/ui/FavoriteChartGeometry.cpp src/ui/FavoriteChartGeometry.h
    src/ui/FavoriteCardLayout.cpp src/ui/FavoriteCardLayout.h
    src/ui/FavoriteTileLayout.cpp src/ui/FavoriteTileLayout.h
    src/ui/SensorIcons.h src/ui/StatusIcons.h
    src/ui/MonitoringStatus.cpp src/ui/MonitoringStatus.h
    src/ui/DiagnosticReportDialog.cpp src/ui/DiagnosticReportDialog.h
    src/ui/SensorVerificationDialog.cpp src/ui/SensorVerificationDialog.h
    src/app/TelemetryValidation.cpp src/app/TelemetryValidation.h
    src/app/TurbostatSession.cpp src/app/TurbostatSession.h
    src/app/NvmeSmartSession.cpp src/app/NvmeSmartSession.h
    src/ui/DiagnosticSession.cpp src/ui/DiagnosticSession.h
    src/ui/TelemetryValidationPage.cpp src/ui/TelemetryValidationPage.h
    src/ui/TelemetryValidationRun.cpp src/ui/TelemetryValidationRun.h
    src/ui/HardwareDiagnosticsDialog.cpp src/ui/HardwareDiagnosticsDialog.h
    src/ui/DialogTitleBar.cpp src/ui/DialogTitleBar.h
    src/ui/SettingsDialog.cpp src/ui/SettingsDialog.h
    src/ui/SettingsControls.cpp src/ui/SettingsControls.h
    src/ui/SensorOverlayScrollBar.cpp src/ui/SensorOverlayScrollBar.h
    src/ui/SensorPanelLayout.cpp src/ui/SensorPanelLayout.h
    src/ui/SensorTableStyle.h
    src/ui/SensorItemDelegate.cpp src/ui/SensorItemDelegate.h
    src/ui/UiTheme.cpp src/ui/UiTheme.h
    src/ui/SystemAppearance.cpp src/ui/SystemAppearance.h
    src/ui/SensorTreeView.cpp src/ui/SensorTreeView.h
)
target_include_directories(lhm_app PUBLIC src PRIVATE "${LIBSENSORS_INCLUDE_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(lhm_app PUBLIC Qt6::Widgets
    PRIVATE Qt6::Concurrent Qt6::DBus Qt6::Svg lhm_rapl_io lhm_smu_pm_table Threads::Threads "${LIBSENSORS_LIBRARY}" ${CMAKE_DL_LIBS})
target_link_libraries(lhm_app PRIVATE lhm_ata_protocol)
lhm_enable_warnings(lhm_app)

set(lhm_ts_files translations/lhm_en.ts translations/lhm_ru.ts translations/lhm_de.ts
    translations/lhm_fr.ts translations/lhm_es.ts translations/lhm_zh_CN.ts translations/lhm_ar.ts)
qt_add_lupdate(SOURCE_TARGETS lhm_app lhm_rapl_io SOURCES src/main.cpp TS_FILES ${lhm_ts_files})
qt_add_lrelease(TS_FILES ${lhm_ts_files}
    MERGE_QT_TRANSLATIONS QT_TRANSLATION_CATALOGS qtbase
    OPTIONS -fail-on-unfinished
    QM_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/translations"
    QM_FILES_OUTPUT_VARIABLE lhm_qm_files)
qt_add_resources(lhm_app lhm_translations
    PREFIX "/i18n"
    BASE "${CMAKE_CURRENT_BINARY_DIR}/translations"
    FILES ${lhm_qm_files})

set(lhm_app_icon_files)
foreach(size IN ITEMS 16 24 32 48 64 128 256 512)
    list(APPEND lhm_app_icon_files "src/resources/app-icons/linux-hardware-monitor-${size}.png")
endforeach()
qt_add_resources(lhm_app lhm_startup
    PREFIX "/"
    BASE "src/resources"
    FILES ${lhm_app_icon_files} src/resources/startup/app-preview.png)
foreach(size IN ITEMS 16 24 32 48 64 128 256 512)
    install(FILES "src/resources/app-icons/linux-hardware-monitor-${size}.png"
        DESTINATION "share/icons/hicolor/${size}x${size}/apps"
        RENAME linux-hardware-monitor.png COMPONENT gui)
endforeach()

qt_add_resources(lhm_app lhm_sensor_icons
    PREFIX "/sensor-icons"
    BASE "src/resources"
    FILES
        src/resources/error.png
        src/resources/sensor_bus.png
        src/resources/sensor_current.png
        src/resources/sensor_fan.png
        src/resources/sensor_frequency.png
        src/resources/sensor_humidity.png
        src/resources/sensor_information.png
        src/resources/sensor_memory.png
        src/resources/sensor_memory_timings.png
        src/resources/sensor_performance.png
        src/resources/sensor_power.png
        src/resources/sensor_storage_io.png
        src/resources/sensor_storage_smart.png
        src/resources/sensor_temperature.png
        src/resources/sensor_utilization.png
        src/resources/sensor_voltage.png
        src/resources/star.png)

qt_add_resources(lhm_app lhm_status_icons
    PREFIX "/status-icons"
    BASE "src/resources"
    FILES
        src/resources/ui_grid.svg
        src/resources/chevron_down.svg
        src/resources/settings_check.svg
        src/resources/ui_tiles.svg
        src/resources/ui_charts.svg
        src/resources/ui_speedometer.svg
        src/resources/ui_circular_indicator.svg
        src/resources/ui_heat_map.svg
        src/resources/ui_indicator_bar.svg
        src/resources/ui_sensors.svg
        src/resources/ui_monitor.svg)

add_executable(linux-hw-monitor src/main.cpp)
target_link_libraries(linux-hw-monitor PRIVATE lhm_app)
lhm_enable_warnings(linux-hw-monitor)

set(LHM_QT_ADWAITA_BACKPORT "" CACHE PATH "Local bundle of the Qt 6.10.2 Adwaita shadow backport")
if(LHM_QT_ADWAITA_BACKPORT)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR NOT Qt6_VERSION VERSION_EQUAL "6.10.2")
        message(FATAL_ERROR "The Adwaita shadow backport requires a matching Qt 6.10.2 Linux build.")
    endif()
    set(lhm_adwaita_plugin "wayland-decoration-client/libadwaita.so")
    foreach(file IN ITEMS runtime.sha256 "${lhm_adwaita_plugin}")
        if(NOT EXISTS "${LHM_QT_ADWAITA_BACKPORT}/${file}")
            message(FATAL_ERROR "Missing ${file} in LHM_QT_ADWAITA_BACKPORT.")
        endif()
    endforeach()
    set(lhm_adwaita_destination "$<TARGET_FILE_DIR:linux-hw-monitor>/qt-adwaita-backport")
    add_custom_target(lhm_stage_adwaita_backport
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${lhm_adwaita_destination}/wayland-decoration-client"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${LHM_QT_ADWAITA_BACKPORT}/${lhm_adwaita_plugin}" "${lhm_adwaita_destination}/${lhm_adwaita_plugin}"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
            "${LHM_QT_ADWAITA_BACKPORT}/runtime.sha256" "${lhm_adwaita_destination}/runtime.sha256"
        VERBATIM)
    add_dependencies(linux-hw-monitor lhm_stage_adwaita_backport)
    target_compile_definitions(linux-hw-monitor PRIVATE LHM_QT_ADWAITA_BACKPORT)
endif()

add_executable(linux-hw-monitor-rdpru src/sensors/AmdRdpruProbe.cpp src/sensors/AmdRdpruProbe.h)
target_include_directories(linux-hw-monitor-rdpru PRIVATE src)
lhm_enable_warnings(linux-hw-monitor-rdpru)
add_dependencies(linux-hw-monitor linux-hw-monitor-rdpru)

set(lhm_diagnostic_staging "${CMAKE_CURRENT_BINARY_DIR}/diagnostics")
foreach(probe IN ITEMS lhm-hardware-diagnostics lhm-pinnacle-power lhm-pinnacle-aperfmperf lhm-board-hwmon)
    if(probe STREQUAL "lhm-pinnacle-power")
        set(probe_source docs/diagnostics/pinnacle-ridge/core-vid-probe.py)
    elseif(probe STREQUAL "lhm-pinnacle-aperfmperf")
        set(probe_source docs/diagnostics/pinnacle-ridge/aperfmperf-probe.py)
    elseif(probe STREQUAL "lhm-board-hwmon")
        set(probe_source docs/diagnostics/pinnacle-ridge/board-hwmon-probe.py)
    else()
        set(probe_source packaging/diagnostics/lhm-hardware-diagnostics)
    endif()
    configure_file("${probe_source}" "${lhm_diagnostic_staging}/${probe}" COPYONLY
        FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
endforeach()

add_executable(linux-hw-monitor-diagnostic-gpu src/tools/DiagnosticGpuWorkload.cpp src/app/DiagnosticLoadGpuProtocol.h)
target_include_directories(linux-hw-monitor-diagnostic-gpu PRIVATE src)
find_path(LHM_EGL_INCLUDE_DIR NAMES EGL/eglext.h)
find_path(LHM_GLES_INCLUDE_DIR NAMES GLES2/gl2.h)
if(LHM_EGL_INCLUDE_DIR AND LHM_GLES_INCLUDE_DIR)
    target_include_directories(linux-hw-monitor-diagnostic-gpu PRIVATE "${LHM_EGL_INCLUDE_DIR}" "${LHM_GLES_INCLUDE_DIR}")
    target_compile_definitions(linux-hw-monitor-diagnostic-gpu PRIVATE LHM_HAVE_EGL_HEADERS)
endif()
target_link_libraries(linux-hw-monitor-diagnostic-gpu PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
lhm_enable_warnings(linux-hw-monitor-diagnostic-gpu)
add_dependencies(linux-hw-monitor linux-hw-monitor-diagnostic-gpu)

add_executable(lhm-rapl-probe src/tools/RaplProbe.cpp)
target_link_libraries(lhm-rapl-probe PRIVATE lhm_rapl_io)
lhm_enable_warnings(lhm-rapl-probe)

add_executable(lhm-renoir-capture EXCLUDE_FROM_ALL src/tools/RenoirCapture.cpp)
target_link_libraries(lhm-renoir-capture PRIVATE lhm_app)
lhm_enable_warnings(lhm-renoir-capture)

set(lhm_rapl_helper_sources src/tools/RaplHelper.cpp src/tools/RaplHelper.h)
add_executable(lhm-rapl-helper src/tools/RaplHelperMain.cpp ${lhm_rapl_helper_sources})
target_link_libraries(lhm-rapl-helper PRIVATE lhm_rapl_io)
lhm_enable_warnings(lhm-rapl-helper)

add_executable(lhm-rapl-setup src/tools/RaplSetupMain.cpp src/tools/RaplSetup.cpp src/tools/RaplSetup.h)
set_target_properties(lhm-rapl-setup PROPERTIES AUTOMOC OFF)
target_include_directories(lhm-rapl-setup PRIVATE src)
lhm_enable_warnings(lhm-rapl-setup)

add_executable(lhm-ata-smart src/tools/AtaSmartHelper.cpp src/tools/AtaSmartPages.h)
set_target_properties(lhm-ata-smart PROPERTIES AUTOMOC OFF)
target_compile_definitions(lhm-ata-smart PRIVATE _FILE_OFFSET_BITS=64)
target_link_libraries(lhm-ata-smart PRIVATE lhm_ata_protocol)
lhm_enable_warnings(lhm-ata-smart)

include(GNUInstallDirs)
# Share the explicit notice inventory with both Debian packaging paths.
set(lhm_notice_manifest_path "${CMAKE_CURRENT_SOURCE_DIR}/docs/legal/runtime-notices.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${lhm_notice_manifest_path}")
file(READ "${lhm_notice_manifest_path}" lhm_notice_manifest)
string(JSON lhm_notice_count LENGTH "${lhm_notice_manifest}" files)
math(EXPR lhm_notice_last "${lhm_notice_count} - 1")
set(lhm_about_notice_files)
foreach(lhm_notice_index RANGE 0 ${lhm_notice_last})
    string(JSON lhm_notice_source GET "${lhm_notice_manifest}" files ${lhm_notice_index} source)
    string(JSON lhm_notice_destination GET "${lhm_notice_manifest}" files ${lhm_notice_index} destination)
    list(APPEND lhm_about_notice_files "${CMAKE_CURRENT_SOURCE_DIR}/${lhm_notice_source}")
    get_filename_component(lhm_notice_directory "${lhm_notice_destination}" DIRECTORY)
    get_filename_component(lhm_notice_name "${lhm_notice_destination}" NAME)
    install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/${lhm_notice_source}"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/garantdevlab-linux-hw-monitor/${lhm_notice_directory}"
        RENAME "${lhm_notice_name}" COMPONENT gui)
endforeach()
qt_add_resources(lhm_app lhm_about_notices
    PREFIX "/about"
    BASE "${CMAKE_CURRENT_SOURCE_DIR}"
    FILES ${lhm_about_notice_files})
set(lhm_profile_data_directory "${CMAKE_INSTALL_DATADIR}/garantdevlab/linux-hw-monitor/hardware-profiles")
target_compile_definitions(lhm_app PRIVATE
    LHM_INSTALLED_HARDWARE_PROFILE_DIR="${CMAKE_INSTALL_FULL_DATADIR}/garantdevlab/linux-hw-monitor/hardware-profiles")
install(DIRECTORY hardware-profiles/ DESTINATION "${lhm_profile_data_directory}" COMPONENT gui
    FILES_MATCHING PATTERN "*.json" PATTERN "*.md" PATTERN "pm-formats" EXCLUDE)
install(TARGETS linux-hw-monitor linux-hw-monitor-rdpru linux-hw-monitor-diagnostic-gpu
    RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}" COMPONENT gui)
install(PROGRAMS docs/diagnostics/pinnacle-ridge/core-vid-probe.py
    DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/linux-hw-monitor" RENAME lhm-pinnacle-power COMPONENT gui)
install(PROGRAMS docs/diagnostics/pinnacle-ridge/aperfmperf-probe.py
    DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/linux-hw-monitor" RENAME lhm-pinnacle-aperfmperf COMPONENT gui)
install(PROGRAMS docs/diagnostics/pinnacle-ridge/board-hwmon-probe.py
    DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/linux-hw-monitor" RENAME lhm-board-hwmon COMPONENT gui)
install(PROGRAMS packaging/diagnostics/lhm-hardware-diagnostic-archive packaging/diagnostics/lhm-hardware-diagnostics
    packaging/diagnostics/lhm-turbostat-reference packaging/diagnostics/lhm-nvme-smart-reference
    DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/linux-hw-monitor" COMPONENT gui)
install(FILES packaging/polkit/io.garantdevlab.LinuxHardwareMonitor.diagnostics.policy
    packaging/polkit/io.garantdevlab.LinuxHardwareMonitor.turbostat.policy
    packaging/polkit/io.garantdevlab.LinuxHardwareMonitor.nvme-smart.policy
    DESTINATION "${CMAKE_INSTALL_DATADIR}/polkit-1/actions" COMPONENT gui)
install(FILES packaging/umc/Makefile packaging/umc/lhm_umc_word_probe.c packaging/umc/snapshot.h
    DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/linux-hw-monitor/pinnacle-diagnostics/umc" COMPONENT gui)
install(FILES docs/diagnostics/pinnacle-ridge/svi2/Makefile
    docs/diagnostics/pinnacle-ridge/svi2/lhm_pinnacle_svi2_probe.c
    DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/linux-hw-monitor/pinnacle-diagnostics/svi2" COMPONENT gui)

# Systemd units use the vendor layout under /usr. DESTDIR can stage that
# layout without changing the absolute paths seen by the running service.
install(CODE [[
    if(NOT CMAKE_INSTALL_PREFIX STREQUAL "/usr")
        message(FATAL_ERROR "The rapl-helper component requires --prefix /usr. Use DESTDIR for staging.")
    endif()
    set(CMAKE_INSTALL_DEFAULT_DIRECTORY_PERMISSIONS
        OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
]] COMPONENT rapl-helper EXCLUDE_FROM_ALL)
install(TARGETS lhm-rapl-helper
    RUNTIME DESTINATION libexec/linux-hw-monitor COMPONENT rapl-helper EXCLUDE_FROM_ALL)
install(FILES
    packaging/systemd/lhm-rapl-helper.socket
    packaging/systemd/lhm-rapl-helper.service
    DESTINATION lib/systemd/system COMPONENT rapl-helper EXCLUDE_FROM_ALL)

install(TARGETS lhm-rapl-setup
    RUNTIME DESTINATION libexec/linux-hw-monitor COMPONENT rapl-setup EXCLUDE_FROM_ALL)
install(FILES packaging/polkit/io.garantdevlab.LinuxHardwareMonitor.rapl.policy
    DESTINATION share/polkit-1/actions COMPONENT rapl-setup EXCLUDE_FROM_ALL)
install(FILES packaging/debian/io.garantdevlab.LinuxHardwareMonitor.desktop
    DESTINATION share/applications COMPONENT gui)
add_custom_target(lhm-deb
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/packaging/debian/build.sh" "${CMAKE_BINARY_DIR}" "$<CONFIG>"
        "${lhm_release_version}"
    DEPENDS linux-hw-monitor linux-hw-monitor-rdpru linux-hw-monitor-diagnostic-gpu
        lhm-rapl-helper lhm-rapl-setup lhm-ata-smart
    VERBATIM)

install(CODE [[
    if(NOT CMAKE_INSTALL_PREFIX STREQUAL "/usr")
        message(FATAL_ERROR "The ata-smart-helper component requires --prefix /usr. Use DESTDIR for staging.")
    endif()
    set(CMAKE_INSTALL_DEFAULT_DIRECTORY_PERMISSIONS
        OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
]] COMPONENT ata-smart-helper EXCLUDE_FROM_ALL)
install(TARGETS lhm-ata-smart
    RUNTIME DESTINATION libexec/linux-hw-monitor COMPONENT ata-smart-helper EXCLUDE_FROM_ALL)
install(FILES
    packaging/systemd/lhm-ata-smart.socket
    packaging/systemd/lhm-ata-smart@.service
    DESTINATION lib/systemd/system COMPONENT ata-smart-helper EXCLUDE_FROM_ALL)

option(LHM_REDACT_SOURCE_PATHS "Remove local source/build paths from runtime binaries" OFF)
if(LHM_REDACT_SOURCE_PATHS AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # Runtime targets are already defined; test targets below must retain their
    # __FILE__ locations because QFINDTESTDATA uses them to locate source fixtures.
    get_property(lhm_runtime_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
    foreach(lhm_target IN LISTS lhm_runtime_targets)
        get_target_property(lhm_target_type "${lhm_target}" TYPE)
        if(lhm_target_type MATCHES "^(EXECUTABLE|STATIC_LIBRARY|OBJECT_LIBRARY)$")
            target_compile_options("${lhm_target}" PRIVATE
                "-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}=."
                "-ffile-prefix-map=${CMAKE_CURRENT_BINARY_DIR}=.")
        endif()
    endforeach()
endif()

# Internal regression targets and their dependencies are supplied separately.
option(BUILD_TESTING "Build an explicitly supplied external regression suite" OFF)
set(LHM_INTERNAL_TEST_SUITE "" CACHE PATH "External regression suite root")
if(BUILD_TESTING)
    if(NOT IS_ABSOLUTE "${LHM_INTERNAL_TEST_SUITE}" OR NOT EXISTS "${LHM_INTERNAL_TEST_SUITE}/cmake/Tests.cmake")
        message(FATAL_ERROR "BUILD_TESTING requires a separate LHM_INTERNAL_TEST_SUITE; public builds need neither the suite nor Qt Test.")
    endif()
    include(CTest)
    include("${LHM_INTERNAL_TEST_SUITE}/cmake/Tests.cmake")
endif()
