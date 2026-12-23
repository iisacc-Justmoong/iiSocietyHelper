# Native monitoring stays available without importing the Qt-based Core facade.
find_package(iiSDKCore 0.11 CONFIG REQUIRED)
find_package(iiFileProviderCoreIO 0.1.1 CONFIG REQUIRED)
find_package(iiSocietyContainer 0.16 CONFIG REQUIRED COMPONENTS FileTree)
if(NOT iiSocietyContainer_HAS_LOGICAL_DISKS)
    message(FATAL_ERROR "Install iiSocietyContainer FileTree with explicit logical-disk identity support")
endif()
set(helper_monitor_type SHARED)
add_library(iiSocietyHelperMonitoring ${helper_monitor_type}
    src/Monitoring/Monitor.cpp src/Monitoring/Monitor.h)
add_library(iiSocietyHelper::Monitoring ALIAS iiSocietyHelperMonitoring)
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set_target_properties(iiSocietyHelperMonitoring PROPERTIES FRAMEWORK TRUE
        MACOSX_FRAMEWORK_IDENTIFIER "com.iisacc.iiSocietyHelperMonitoring")
    if(BUILD_TESTING AND helper_monitor_type STREQUAL "SHARED")
        add_test(NAME iiSocietyHelperMonitoring.ios_framework_identifier COMMAND "${CMAKE_COMMAND}"
            "-DBUNDLE=$<TARGET_BUNDLE_DIR:iiSocietyHelperMonitoring>" "-DEXPECTED=com.iisacc.iiSocietyHelperMonitoring"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/ios_framework_identifier.cmake")
    endif()
elseif(EMSCRIPTEN)
    target_compile_options(iiSocietyHelperMonitoring PRIVATE -fPIC)
    target_link_options(iiSocietyHelperMonitoring PRIVATE -sSIDE_MODULE=1)
endif()
set_target_properties(iiSocietyHelperMonitoring PROPERTIES EXPORT_NAME Monitoring
    AUTOMOC OFF CXX_EXTENSIONS OFF VERSION ${PROJECT_VERSION} SOVERSION 0
    INSTALL_RPATH_USE_LINK_PATH TRUE)
target_compile_features(iiSocietyHelperMonitoring PUBLIC cxx_std_23)
target_compile_definitions(iiSocietyHelperMonitoring PRIVATE IISOCIETYHELPER_MONITORING_BUILDING_LIBRARY)
if(helper_monitor_type STREQUAL "STATIC")
    target_compile_definitions(iiSocietyHelperMonitoring PUBLIC IISOCIETYHELPER_MONITORING_STATIC)
endif()
target_include_directories(iiSocietyHelperMonitoring PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}/include>" "$<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>")
target_link_libraries(iiSocietyHelperMonitoring PRIVATE iiSDKCore::iiSDKCore
    iiFileProvider::CoreIO iiSocietyContainer::FileTree Threads::Threads)
if(APPLE)
    set_property(TARGET iiSocietyHelperMonitoring APPEND PROPERTY INSTALL_RPATH
        "$<TARGET_FILE_DIR:iiSDKCore::iiSDKCore>" "$<TARGET_FILE_DIR:iiSocietyContainer::FileTree>")
endif()
install(TARGETS iiSocietyHelperMonitoring EXPORT iiSocietyHelperMonitoringTargets
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR} LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR} FRAMEWORK DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(EXPORT iiSocietyHelperMonitoringTargets NAMESPACE iiSocietyHelper::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/iiSocietyHelper)
if(NOT IOS AND NOT ANDROID AND NOT EMSCRIPTEN)
    add_executable(SocietyContainerDaemon tools/container-daemon.cpp)
    target_link_libraries(SocietyContainerDaemon PRIVATE iiSocietyHelper::Monitoring iiSocietyContainer::FileTree)
    target_compile_definitions(SocietyContainerDaemon PRIVATE IISOCIETYHELPER_VERSION="${PROJECT_VERSION}")
    set_target_properties(SocietyContainerDaemon PROPERTIES AUTOMOC OFF MACOSX_BUNDLE FALSE INSTALL_RPATH_USE_LINK_PATH TRUE)
    if(APPLE)
        set_property(TARGET SocietyContainerDaemon APPEND PROPERTY INSTALL_RPATH "@loader_path/../${CMAKE_INSTALL_LIBDIR}")
    elseif(UNIX)
        set_property(TARGET SocietyContainerDaemon APPEND PROPERTY INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}")
    endif()
    install(TARGETS SocietyContainerDaemon RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(BUILD_TESTING)
    add_test(NAME iiSocietyHelper.Monitoring.SharedType COMMAND "${CMAKE_COMMAND}"
        "-DTARGET_TYPE=$<TARGET_PROPERTY:iiSocietyHelperMonitoring,TYPE>"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/tests/shared_target_type.cmake")
    if(WIN32)
        add_library(iiSocietyHelperWindowsHeaderMacros OBJECT tests/monitoring/windows_header_macros.cpp)
        target_link_libraries(iiSocietyHelperWindowsHeaderMacros PRIVATE iiSocietyHelper::Monitoring)
    endif()
    add_executable(iiSocietyHelperMonitoringTests tests/monitoring/monitor.cpp)
    target_link_libraries(iiSocietyHelperMonitoringTests PRIVATE iiSocietyHelper::Monitoring Threads::Threads iiFileProvider::Native iiSocietyContainer::FileTree)
    set_target_properties(iiSocietyHelperMonitoringTests PROPERTIES AUTOMOC OFF)
    iisociety_fixture_test(iiSocietyHelper.Monitoring.monitor iiSocietyHelperMonitoringTests "${_helper_test_output_root}")
    set_tests_properties(iiSocietyHelper.Monitoring.monitor PROPERTIES RESOURCE_LOCK iiSocietyHelperStorage)
    if(TARGET SocietyContainerDaemon AND NOT CMAKE_CROSSCOMPILING)
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME iiSocietyHelper.Monitoring.process COMMAND ${_helper_test_runner} "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/monitoring/process.py" "$<TARGET_FILE:SocietyContainerDaemon>" "@WORK@" "${PROJECT_VERSION}")
        set_tests_properties(iiSocietyHelper.Monitoring.process PROPERTIES TIMEOUT 90)
        set_tests_properties(iiSocietyHelper.Monitoring.process PROPERTIES RESOURCE_LOCK iiSocietyHelperStorage)
    endif()
endif()
