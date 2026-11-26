cmake_minimum_required(VERSION 3.16)
project(onekvm_virtual_target LANGUAGES C)

include(GNUInstallDirs)
find_package(PkgConfig REQUIRED)
pkg_check_modules(X264 REQUIRED IMPORTED_TARGET x264)
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
pkg_check_modules(LZ4 REQUIRED IMPORTED_TARGET liblz4)
find_package(Threads REQUIRED)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
add_compile_options(-Wall -Wextra)
add_compile_definitions(_GNU_SOURCE)

# Video backend: captures the container desktop and encodes H.264.
add_library(container-desktop SHARED
    src/video/backend.c
    src/video/fb_source.c
    src/video/sim_encoder.c
    src/video/remote_encoder.c
    src/video/x264_encoder.c)
target_include_directories(container-desktop PRIVATE include src/video src/common)
target_link_libraries(container-desktop PRIVATE PkgConfig::X264 PkgConfig::LZ4 Threads::Threads m)
target_link_options(container-desktop PRIVATE
    "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/video/onekvm_backend.map")
set_target_properties(container-desktop PROPERTIES
    PREFIX "" C_VISIBILITY_PRESET hidden)

# Power provider: forwards power and reset requests to the container unit.
add_executable(onekvm-device-container-power src/power/main.c)
target_link_libraries(onekvm-device-container-power PRIVATE PkgConfig::SYSTEMD)

# Keyboard and mouse bridge into the container desktop.
add_executable(onekvm-sim-input src/input/main.c)

include(CTest)
if(BUILD_TESTING)
    add_executable(fb-source-lifecycle tests/fb-source-lifecycle.c src/video/fb_source.c)
    target_include_directories(fb-source-lifecycle PRIVATE include src/video)
    target_link_libraries(fb-source-lifecycle PRIVATE Threads::Threads)
    add_test(NAME fb-source-lifecycle COMMAND fb-source-lifecycle)
    set_tests_properties(fb-source-lifecycle PROPERTIES TIMEOUT 10)
endif()

install(TARGETS container-desktop
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/onekvm/video-backends)
install(TARGETS onekvm-device-container-power onekvm-sim-input
    RUNTIME DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/onekvm)
install(PROGRAMS packaging/onekvm-sim-desktop
    DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/onekvm)
install(FILES packaging/onekvm/container-desktop-device-backend.json
    DESTINATION ${CMAKE_INSTALL_DATADIR}/onekvm/device-backends
    RENAME container-desktop.json)
install(FILES packaging/onekvm/container-power-device-backend.json
    DESTINATION ${CMAKE_INSTALL_DATADIR}/onekvm/device-backends
    RENAME container-power.json)
install(FILES packaging/dbus/org.onekvm.Device.SimPower1.service
    DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/system-services)
install(FILES packaging/dbus/org.onekvm.Device.SimPower1.conf
    DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/system.d)
install(FILES packaging/systemd/onekvm-sim-desktop.service
    packaging/systemd/onekvm-sim-power.service
    packaging/systemd/onekvm-sim-input.service
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/systemd/system)
