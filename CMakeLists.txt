cmake_minimum_required(VERSION 3.25)

project(EVlink VERSION 0.1.0 LANGUAGES C)

# Keep developer and build directory names out of assertions and debug paths.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options("-ffile-prefix-map=${CMAKE_SOURCE_DIR}=." "-ffile-prefix-map=${CMAKE_BINARY_DIR}=build")
endif()

set(CMAKE_C_STANDARD 23)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(EVLINK_WARNINGS_AS_ERRORS "Treat EVlink compiler warnings as errors" ON)
set(EVLINK_UI_BACKEND "AUTO" CACHE STRING "CUI backend: AUTO, X11, or WAYLAND")
set_property(CACHE EVLINK_UI_BACKEND PROPERTY STRINGS AUTO X11 WAYLAND)

include(FetchContent)
find_package(PkgConfig REQUIRED)
pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0 gio-2.0)
find_package(SQLite3 REQUIRED)

string(TOUPPER "${EVLINK_UI_BACKEND}" _evlink_backend)
if(_evlink_backend STREQUAL "AUTO")
    pkg_check_modules(SDL2 QUIET sdl2)
    if(UNIX AND NOT APPLE AND "$ENV{XDG_SESSION_TYPE}" STREQUAL "wayland" AND SDL2_FOUND)
        set(_evlink_backend "WAYLAND")
    else()
        set(_evlink_backend "X11")
    endif()
endif()

if(_evlink_backend STREQUAL "WAYLAND")
    pkg_check_modules(SDL2 REQUIRED sdl2>=2.0.22)
    set(CUI_PLATFORM wayland CACHE STRING "CUI platform" FORCE)
elseif(_evlink_backend STREQUAL "X11")
    pkg_check_modules(X11 REQUIRED x11)
    set(CUI_PLATFORM x11 CACHE STRING "CUI platform" FORCE)
else()
    message(FATAL_ERROR "EVLINK_UI_BACKEND must be AUTO, X11, or WAYLAND")
endif()

set(CUI_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(CUI_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(CUI_TEXT_SHAPING ON CACHE BOOL "Enable CUI's experimental Arabic shaping" FORCE)
FetchContent_Declare(cui
    GIT_REPOSITORY https://github.com/yappologistic/CUI.git
    GIT_TAG f9597a30d3bba4f7ef3e0f918e31c28bdcd4d2a3
    GIT_SHALLOW TRUE)
FetchContent_MakeAvailable(cui)
# Only ship the linked application, not the CUI SDK.
set_property(DIRECTORY "${cui_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)

# Keep the pinned dependency untouched. Shape editable multiline text as well as labels.
find_program(PATCH_TOOL patch REQUIRED)
function(evlink_patch_cui source patch)
    set(original "${cui_SOURCE_DIR}/src/${source}.c")
    set(diff "${CMAKE_CURRENT_SOURCE_DIR}/src/ui/${patch}.patch")
    get_filename_component(stem "${source}" NAME)
    set(output "${CMAKE_CURRENT_BINARY_DIR}/${stem}_evlink.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${diff}" "${original}")
    execute_process(COMMAND "${PATCH_TOOL}" --batch -o "${output}" "${original}" -i "${diff}"
        COMMAND_ERROR_IS_FATAL ANY)
    set_source_files_properties("${original}" TARGET_DIRECTORY cui PROPERTIES HEADER_FILE_ONLY TRUE)
    target_sources(cui PRIVATE "${output}")
endfunction()
if(_evlink_backend STREQUAL "X11")
    evlink_patch_cui(platform/cui_app_x11 cui-window)
    target_include_directories(cui PRIVATE "${cui_SOURCE_DIR}/src/platform")
    target_compile_definitions(cui PUBLIC EVLINK_TITLEBAR)
endif()
evlink_patch_cui(cui_textedit cui-rtl)
evlink_patch_cui(cui_text cui-emoji)
evlink_patch_cui(cui_emoji cui-emoji-scale)
target_include_directories(cui PRIVATE "${cui_SOURCE_DIR}/src")

add_library(evlink_core STATIC
    src/core/device.c
    src/bluetooth/bluez.c
    src/mirroring/manager.c
    src/android/adb.c
    src/obex/obex.c
    src/calls/ofono.c
    src/calls/setup.c
    src/notifications/notifications.c
    src/storage/database.c)
target_include_directories(evlink_core PUBLIC include)
target_link_libraries(evlink_core PUBLIC PkgConfig::GLIB SQLite::SQLite3)

add_library(evlink_ipc STATIC src/ipc/client.c)
target_include_directories(evlink_ipc PUBLIC include)
target_link_libraries(evlink_ipc PUBLIC PkgConfig::GLIB evlink_core)

pkg_check_modules(GTK REQUIRED IMPORTED_TARGET gtk+-3.0)
add_executable(evlinkd src/daemon/alerts.c src/daemon/main.c src/daemon/service.c)
target_link_libraries(evlinkd PRIVATE PkgConfig::GTK evlink_core PkgConfig::GLIB)
target_compile_definitions(evlinkd PRIVATE EVLINK_VERSION="${PROJECT_VERSION}")

add_executable(evlinkctl src/cli/main.c)
target_link_libraries(evlinkctl PRIVATE evlink_ipc)

add_executable(evlink src/app/main.c src/ui/dashboard.c)
target_link_libraries(evlink PRIVATE evlink_ipc cui::cui)
cui_app_target(evlink)

foreach(_target evlink_core evlink_ipc evlinkd evlinkctl evlink)
    if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${_target} PRIVATE -Wall -Wextra -Wpedantic -Wconversion -Wshadow)
        if(EVLINK_WARNINGS_AS_ERRORS)
            target_compile_options(${_target} PRIVATE -Werror)
        endif()
    endif()
endforeach()

include(GNUInstallDirs)
set(CMAKE_INSTALL_DOCDIR "${CMAKE_INSTALL_DATAROOTDIR}/doc/evlink")
configure_file(src/daemon/phone-icon.py phone-icon.py COPYONLY)
install(FILES src/daemon/phone-icon.py DESTINATION ${CMAKE_INSTALL_LIBEXECDIR}/evlink)
install(TARGETS evlink evlinkd evlinkctl RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES packaging/dbus/org.evlink.Daemon1.service
    DESTINATION ${CMAKE_INSTALL_DATADIR}/dbus-1/services)
install(FILES packaging/systemd/evlinkd.service
    DESTINATION lib/systemd/user)
install(FILES assets/org.evlink.EVlink.desktop
    DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES assets/icons/EVlink.png RENAME org.evlink.EVlink.png
    DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/512x512/apps)
install(FILES assets/icons/org.evlink.EVlink.svg
    DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES README.md LICENSE NOTICE docs/architecture.md docs/third-party.md
    DESTINATION ${CMAKE_INSTALL_DOCDIR})
install(FILES "${cui_SOURCE_DIR}/LICENSE" DESTINATION ${CMAKE_INSTALL_DOCDIR}/licenses/evlink
    RENAME CUI-MIT.txt)
install(FILES "${cui_SOURCE_DIR}/THIRD_PARTY.md" DESTINATION ${CMAKE_INSTALL_DOCDIR}/licenses/evlink)
install(FILES
    "${cui_SOURCE_DIR}/assets/fonts/LICENSE-Geist.txt"
    "${cui_SOURCE_DIR}/assets/fonts/LICENSE-Inter.txt"
    "${cui_SOURCE_DIR}/assets/fonts/LICENSE-Lucide.txt"
    "${cui_SOURCE_DIR}/third_party/LICENSE-Unicode.txt"
    DESTINATION ${CMAKE_INSTALL_DOCDIR}/licenses/evlink)

include(CTest)
if(BUILD_TESTING)
    find_program(DBUS_RUN_SESSION_EXECUTABLE dbus-run-session)
    add_executable(evlink-core-test tests/unit/core_test.c)
    target_link_libraries(evlink-core-test PRIVATE evlink_core)
    add_test(NAME core COMMAND evlink-core-test)
    add_executable(evlink-sms-queue-test tests/unit/sms_queue_test.c)
    target_link_libraries(evlink-sms-queue-test PRIVATE evlink_ipc cui::cui)
    cui_app_target(evlink-sms-queue-test)
    add_test(NAME sms-queue COMMAND evlink-sms-queue-test)
    set_tests_properties(sms-queue PROPERTIES TIMEOUT 15)
    find_program(XVFB_RUN_EXECUTABLE xvfb-run)
    if(XVFB_RUN_EXECUTABLE)
        add_executable(evlink-sms-popup-test tests/unit/sms_popup_test.c)
        target_link_libraries(evlink-sms-popup-test PRIVATE PkgConfig::GTK evlink_core)
        pkg_check_modules(XTEST QUIET IMPORTED_TARGET xtst x11 gdk-x11-3.0)
        if(XTEST_FOUND)
            target_compile_definitions(evlink-sms-popup-test PRIVATE HAVE_XTEST)
            target_link_libraries(evlink-sms-popup-test PRIVATE PkgConfig::XTEST)
        endif()
        add_test(NAME sms-popup COMMAND ${XVFB_RUN_EXECUTABLE} -a
            ${CMAKE_COMMAND} -E env EVLINK_TEST_XVFB=1 $<TARGET_FILE:evlink-sms-popup-test>)
    endif()
    add_executable(evlink-calls-test tests/unit/calls_test.c)
    target_link_libraries(evlink-calls-test PRIVATE evlink_core)
    if(DBUS_RUN_SESSION_EXECUTABLE)
        add_test(NAME calls
            COMMAND ${DBUS_RUN_SESSION_EXECUTABLE} --
                ${CMAKE_COMMAND} -E env EVLINK_TEST_BUS=1 $<TARGET_FILE:evlink-calls-test>)
    else()
        add_test(NAME calls COMMAND evlink-calls-test)
    endif()
    add_executable(evlink-obex-test tests/unit/obex_parser_test.c)
    target_link_libraries(evlink-obex-test PRIVATE evlink_core)
    add_test(NAME obex-parser COMMAND evlink-obex-test)
    add_executable(evlink-obex-ack-test tests/unit/obex_ack_test.c)
    target_link_libraries(evlink-obex-ack-test PRIVATE evlink_core)
    add_test(NAME obex-ack COMMAND evlink-obex-ack-test)
    add_executable(evlink-bluez-pairing-test tests/unit/bluez_pairing_test.c)
    target_link_libraries(evlink-bluez-pairing-test PRIVATE evlink_core)
    if(DBUS_RUN_SESSION_EXECUTABLE)
        add_test(NAME bluez-pairing
            COMMAND ${DBUS_RUN_SESSION_EXECUTABLE} -- $<TARGET_FILE:evlink-bluez-pairing-test>)
    else()
        add_test(NAME bluez-pairing COMMAND evlink-bluez-pairing-test)
    endif()
    add_executable(evlink-bluez-discovery-test tests/unit/bluez_discovery_test.c)
    target_link_libraries(evlink-bluez-discovery-test PRIVATE evlink_core)
    if(DBUS_RUN_SESSION_EXECUTABLE)
        add_test(NAME bluez-discovery
            COMMAND ${DBUS_RUN_SESSION_EXECUTABLE} -- $<TARGET_FILE:evlink-bluez-discovery-test>)
    else()
        add_test(NAME bluez-discovery COMMAND evlink-bluez-discovery-test)
    endif()
    add_executable(evlink-bluez-identity-test tests/unit/bluez_identity_test.c)
    target_link_libraries(evlink-bluez-identity-test PRIVATE evlink_core)
    add_test(NAME bluez-identity COMMAND evlink-bluez-identity-test)
    add_executable(evlink-notifications-solicitation-test
        tests/unit/notifications_solicitation_test.c)
    target_link_libraries(evlink-notifications-solicitation-test PRIVATE evlink_core)
    if(DBUS_RUN_SESSION_EXECUTABLE)
        add_test(NAME notifications-solicitation
            COMMAND ${DBUS_RUN_SESSION_EXECUTABLE} --
                $<TARGET_FILE:evlink-notifications-solicitation-test>)
    else()
        add_test(NAME notifications-solicitation COMMAND evlink-notifications-solicitation-test)
    endif()
    add_executable(evlink-calls-setup-test tests/unit/calls_setup_test.c)
    target_link_libraries(evlink-calls-setup-test PRIVATE evlink_core)
    add_test(NAME calls-setup COMMAND evlink-calls-setup-test)
    add_executable(evlink-notifications-store-test tests/unit/notifications_store_test.c)
    target_link_libraries(evlink-notifications-store-test PRIVATE evlink_core)
    add_test(NAME notifications-store COMMAND evlink-notifications-store-test)
    if(DBUS_RUN_SESSION_EXECUTABLE)
        add_test(NAME daemon-ipc
            COMMAND ${DBUS_RUN_SESSION_EXECUTABLE} --
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/daemon_smoke.sh
                $<TARGET_FILE:evlinkd> $<TARGET_FILE:evlinkctl>)
        add_executable(evlink-fake-bluez tests/unit/fake_bluez_service.c)
        target_link_libraries(evlink-fake-bluez PRIVATE PkgConfig::GLIB)
        add_test(NAME daemon-autoconnect
            COMMAND ${DBUS_RUN_SESSION_EXECUTABLE} --
                ${CMAKE_CURRENT_SOURCE_DIR}/tests/integration/daemon_autoconnect.sh
                $<TARGET_FILE:evlinkd> $<TARGET_FILE:evlinkctl> $<TARGET_FILE:evlink-fake-bluez>)
        set_tests_properties(daemon-autoconnect PROPERTIES TIMEOUT 45)
    endif()
endif()

set(CPACK_PACKAGE_NAME "evlink")
set(CPACK_PACKAGE_VENDOR "EVlink contributors")
set(CPACK_PACKAGE_CONTACT "EVlink maintainers")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Native Linux phone integration for iPhone and Android")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
set(CPACK_GENERATOR "DEB")
set(CPACK_DEBIAN_FILE_NAME DEB-DEFAULT)
set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "https://github.com/block-p/EVlink")
set(CPACK_DEBIAN_PACKAGE_MAINTAINER "EVlink contributors")
set(CPACK_DEBIAN_PACKAGE_SECTION "utils")
set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
set(CPACK_DEBIAN_PACKAGE_RELEASE "3")
set(CPACK_DEBIAN_PACKAGE_DEPENDS "dbus-user-session, bluez, bluez-obexd, python3, fonts-noto-core, fonts-noto-color-emoji")
set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "ofono, libimobiledevice-utils, uxplay")
set(CPACK_DEBIAN_PACKAGE_SUGGESTS "adb, scrcpy")
include(CPack)
