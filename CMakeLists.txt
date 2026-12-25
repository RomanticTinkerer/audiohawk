cmake_minimum_required(VERSION 3.20)
project(AudioHawk VERSION 0.5.6 LANGUAGES C)
# CMake versions are numbers only, so letter releases like 0.3.2b live here.
set(AUDIOHAWK_RELEASE 0.5.6)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

include(CTest)
option(AUDIOHAWK_DSP_TESTS_ONLY "Build portable DSP tests without PipeWire or UIs" OFF)
if(BUILD_TESTING)
    add_executable(audiohawk_spatial_test
        tests/spatial_test.c
        src/core/dsp.c
        src/core/spatial.c
        src/core/effects.c
        src/core/pitch.c)
    add_executable(audiohawk_advanced_test
        tests/advanced_test.c
        src/core/dsp.c
        src/core/advanced.c
        src/core/spatial.c
        src/core/profiles.c
        src/core/effects.c
        src/core/pitch.c)
    target_include_directories(audiohawk_spatial_test PRIVATE include)
    if(NOT MSVC)
        target_link_libraries(audiohawk_spatial_test PRIVATE m)
        target_compile_options(audiohawk_spatial_test PRIVATE -Wall -Wextra -Werror)
    endif()
    add_test(NAME spatial COMMAND audiohawk_spatial_test)
    target_include_directories(audiohawk_advanced_test PRIVATE include)
    if(NOT MSVC)
        target_link_libraries(audiohawk_advanced_test PRIVATE m)
        target_compile_options(audiohawk_advanced_test PRIVATE -Wall -Wextra -Werror)
    endif()
    add_test(NAME advanced COMMAND audiohawk_advanced_test)
    add_executable(audiohawk_eq_test tests/eq_test.c src/core/equalizer.c)
    target_include_directories(audiohawk_eq_test PRIVATE include)
    if(NOT MSVC)
        target_link_libraries(audiohawk_eq_test PRIVATE m)
        target_compile_options(audiohawk_eq_test PRIVATE -Wall -Wextra -Werror)
    endif()
    add_test(NAME eq COMMAND audiohawk_eq_test)
    # The savers need config.c. These tests stub ah_config_dir, so rename its copy.
    add_library(audiohawk_test_save OBJECT src/core/config.c)
    target_include_directories(audiohawk_test_save PRIVATE include)
    target_compile_definitions(audiohawk_test_save PRIVATE ah_config_dir=ah_config_dir_unused)
    foreach(t spatial advanced eq)
        target_link_libraries(audiohawk_${t}_test PRIVATE audiohawk_test_save)
    endforeach()
    if(UNIX)
        add_executable(audiohawk_config_test
            tests/config_test.c
            src/core/core.c
            src/core/config.c
            src/core/app_profiles.c
            src/core/profiles.c
            src/core/equalizer.c
            src/core/effects.c
            src/core/advanced.c
            src/core/dsp.c
            src/core/spatial.c
            src/core/pitch.c)
        target_include_directories(audiohawk_config_test PRIVATE include)
        target_link_libraries(audiohawk_config_test PRIVATE m)
        target_compile_options(audiohawk_config_test PRIVATE -Wall -Wextra -Werror)
        add_test(NAME config COMMAND audiohawk_config_test)
    endif()
    if(UNIX AND NOT AUDIOHAWK_DSP_TESTS_ONLY)
        # pipewire_eq.c against a fake PipeWire: the test #includes it.
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(PIPEWIRE REQUIRED libpipewire-0.3)
        find_package(Threads REQUIRED)
        add_executable(audiohawk_pw_fake_test
            tests/pw_fake_test.c
            src/core/config.c
            src/core/app_profiles.c
            src/core/profiles.c
            src/core/equalizer.c
            src/core/effects.c
            src/core/advanced.c
            src/core/dsp.c
            src/core/spatial.c
            src/core/pitch.c)
        target_include_directories(audiohawk_pw_fake_test PRIVATE include ${PIPEWIRE_INCLUDE_DIRS})
        target_link_libraries(audiohawk_pw_fake_test PRIVATE ${PIPEWIRE_LIBRARIES} m Threads::Threads)
        target_compile_options(audiohawk_pw_fake_test PRIVATE ${PIPEWIRE_CFLAGS_OTHER} -Wall -Wextra -Werror)
        target_compile_definitions(audiohawk_pw_fake_test PRIVATE _DEFAULT_SOURCE)
        add_test(NAME pw_fake COMMAND audiohawk_pw_fake_test)
        set_tests_properties(pw_fake PROPERTIES TIMEOUT 60)
    endif()
endif()
if(AUDIOHAWK_DSP_TESTS_ONLY)
    return()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(PIPEWIRE REQUIRED libpipewire-0.3)
find_package(Threads REQUIRED)

option(AUDIOHAWK_BUILD_GTK "Build GTK4/libadwaita UI" ON)

# Keep the build machine's path out of the binaries (__FILE__, debug info).
add_compile_options("-ffile-prefix-map=${CMAKE_SOURCE_DIR}/=")

add_library(audiohawk_core STATIC
    src/core/dsp.c
    src/core/profiles.c
    src/core/config.c
    src/core/app_profiles.c
    src/core/equalizer.c
    src/core/effects.c
    src/core/spatial.c
    src/core/pitch.c
    src/core/advanced.c
    src/core/pipewire_eq.c
    src/core/core.c
)
target_include_directories(audiohawk_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${PIPEWIRE_INCLUDE_DIRS}
)
target_link_libraries(audiohawk_core PUBLIC ${PIPEWIRE_LIBRARIES} m Threads::Threads)
target_compile_options(audiohawk_core PRIVATE ${PIPEWIRE_CFLAGS_OTHER} -Wall -Wextra)
target_compile_definitions(audiohawk_core PRIVATE _DEFAULT_SOURCE)

# --- Launcher ---
add_executable(audiohawk src/launcher/audiohawk.c)
target_compile_options(audiohawk PRIVATE -Wall -Wextra)

# --- GTK UI ---
set(HAVE_GTK_UI OFF)
if(AUDIOHAWK_BUILD_GTK)
    pkg_check_modules(GTK4 gtk4)
    pkg_check_modules(ADWAITA libadwaita-1)
    if(GTK4_FOUND AND ADWAITA_FOUND)
        set(HAVE_GTK_UI ON)
        add_executable(audiohawk-gtk
            src/gtk/main.c
            src/gtk/dashboard.c
            src/gtk/equalizer_page.c
            src/gtk/settings_page.c
            src/gtk/advanced_page.c
            src/gtk/icons.c
            src/gtk/tray.c
            src/gtk/updater.c
        )
        target_include_directories(audiohawk-gtk PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src/gtk
            ${GTK4_INCLUDE_DIRS}
            ${ADWAITA_INCLUDE_DIRS}
        )
        target_link_libraries(audiohawk-gtk PRIVATE
            audiohawk_core
            ${GTK4_LIBRARIES}
            ${ADWAITA_LIBRARIES}
        )
        target_compile_options(audiohawk-gtk PRIVATE
            ${GTK4_CFLAGS_OTHER}
            ${ADWAITA_CFLAGS_OTHER}
            -Wall -Wextra
        )
        target_compile_definitions(audiohawk-gtk PRIVATE
            "AUDIOHAWK_VERSION=\"${AUDIOHAWK_RELEASE}\""
        )
        # Convenience for running from the build/ directory.
        file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/data")
        file(CREATE_LINK
            "${CMAKE_SOURCE_DIR}/data/icons"
            "${CMAKE_BINARY_DIR}/data/icons"
            SYMBOLIC)
        file(CREATE_LINK
            "${CMAKE_SOURCE_DIR}/data/css"
            "${CMAKE_BINARY_DIR}/data/css"
            SYMBOLIC)
    else()
        message(WARNING "GTK4/libadwaita not found — skipping audiohawk-gtk. "
                        "Install gtk4-devel libadwaita-devel (Fedora) or "
                        "libgtk-4-dev libadwaita-1-dev (Debian/Ubuntu).")
    endif()
endif()

# --- Install ---
include(GNUInstallDirs)
install(TARGETS audiohawk RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES data/audiohawk.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
# App icon for GNOME Overview / KDE Application Launcher / tray theme lookup
install(DIRECTORY data/icons/hicolor/
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor
        FILES_MATCHING
        PATTERN "*.png"
        PATTERN "*.svg")
if(HAVE_GTK_UI)
    install(TARGETS audiohawk-gtk RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES data/css/audiohawk.css DESTINATION ${CMAKE_INSTALL_DATADIR}/audiohawk)
    install(DIRECTORY data/icons/ DESTINATION ${CMAKE_INSTALL_DATADIR}/audiohawk/icons
            FILES_MATCHING
            # The app icon theme is installed above, under share/icons.
            PATTERN "hicolor" EXCLUDE
            PATTERN "*.svg")
    install(DIRECTORY data/appicon/tray/
            DESTINATION ${CMAKE_INSTALL_DATADIR}/audiohawk/tray
            FILES_MATCHING PATTERN "*.png")
    # The polkit policy names this exact path, so it stays lib/, not LIBDIR.
    install(PROGRAMS scripts/install.sh DESTINATION lib/audiohawk RENAME audiohawk-update)
    install(FILES data/dev.audiohawk.update.policy DESTINATION ${CMAKE_INSTALL_DATADIR}/polkit-1/actions)
endif()
message(STATUS "AudioHawk UI: GTK=${HAVE_GTK_UI}")
